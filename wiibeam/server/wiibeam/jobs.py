"""One-at-a-time conversion queue. Finished packages stay until a console has installed them."""
from __future__ import annotations

import json
import logging
import os
import queue
import secrets
import shutil
import threading
import time
import urllib.request
from dataclasses import asdict, dataclass, field

from . import archive, convert, discs, firmware, remote
from .firmware import MODES
from .store import Store, StoreError, read_json, write_json

log = logging.getLogger(__name__)


def _notify_ha(title: str, message: str, status: str, game_id: str) -> None:
    """Fire a Home Assistant notification and event when running inside Supervisor."""
    token = os.environ.get("SUPERVISOR_TOKEN")
    if not token:
        return
    headers = {"Authorization": f"Bearer {token}", "Content-Type": "application/json"}
    try:
        ev_body = json.dumps({"title": title, "status": status, "game_id": game_id, "message": message}).encode()
        req = urllib.request.Request("http://supervisor/core/api/events/wiibeam_job", data=ev_body, headers=headers)
        urllib.request.urlopen(req, timeout=5).close()
    except OSError:
        pass
    try:
        n_body = json.dumps({"title": f"WiiBeam: {title}", "message": message}).encode()
        req = urllib.request.Request(
            "http://supervisor/core/api/services/persistent_notification/create",
            data=n_body,
            headers=headers,
        )
        urllib.request.urlopen(req, timeout=5).close()
    except OSError:
        pass


@dataclass
class Job:
    id: str
    disc: str
    title: str
    game_id: str
    mode: str
    status: str = "queued"      # queued | running | paused | ready | failed
    detail: str = "Waiting"
    progress: float = 0.0
    created: int = field(default_factory=lambda: int(time.time()))
    manifest: list[dict] = field(default_factory=list)

    def public(self) -> dict:
        d = asdict(self)
        d["size"] = sum(f["size"] for f in d.pop("manifest"))
        return d


class JobQueue:
    def __init__(
        self,
        store: Store,
        download_artwork: bool = True,
        builder=convert.build_package,
        archive_catalog: archive.ArchiveCatalog | None = None,
    ):
        self.store, self.download_artwork, self.builder = store, download_artwork, builder
        self.archive = archive_catalog or archive.ArchiveCatalog(store)
        self.file = store.data / "jobs.json"
        self.lock = threading.Lock()
        self.pending: queue.Queue[str] = queue.Queue()
        self.cancels: dict[str, threading.Event] = {}
        self.paused_ids: set[str] = set()
        self.jobs: dict[str, Job] = {}
        for raw in read_json(self.file, []):
            job = Job(**raw)
            if job.status == "ready" and not (store.packages / job.id).is_dir():
                continue
            if job.status in ("queued", "running"):
                job.status, job.detail, job.progress = "queued", "Waiting", 0.0
                self.pending.put(job.id)
            self.jobs[job.id] = job
        for folder in store.packages.iterdir():
            if folder.name not in self.jobs:
                shutil.rmtree(folder, ignore_errors=True)
        self.cleanup_expired()
        threading.Thread(target=self._work, name="converter", daemon=True).start()

    def local_and_remote_discs(self) -> tuple[list, list[str]]:
        local, local_err = discs.scan(self.store.games)
        rem, rem_err = remote.scan(self.store.remote_library(), self.store.data / "remote_cache.json")
        return sorted([*local, *rem], key=lambda d: d.title.lower()), [*local_err, *rem_err]

    def all_discs(self, wait_archive: bool = False) -> tuple[list, list[str]]:
        base, base_err = self.local_and_remote_discs()
        arch, arch_err = self.archive.discs(wait_if_empty=wait_archive)
        return sorted([*base, *arch], key=lambda d: d.title.lower()), [*base_err, *arch_err]

    def _find_disc(self, key: str, wait_archive: bool = False):
        if key.startswith("a_"):
            found = self.archive.get(key)
            if not found and wait_archive:
                self.archive.discs(wait_if_empty=True)
                found = self.archive.get(key)
            return found
        return next((d for d in self.local_and_remote_discs()[0] if d.key == key), None)

    def add(self, key: str, mode: str) -> Job:
        if mode not in MODES:
            raise StoreError("Unknown controller mode.")
        disc = self._find_disc(key)
        if not disc:
            raise StoreError("That game is no longer in the library.")
        with self.lock:
            for job in self.jobs.values():
                if (job.disc, job.mode) == (key, mode) and job.status != "failed":
                    return job
            job = Job(secrets.token_hex(8), key, disc.title, disc.game_id, mode)
            self.jobs[job.id] = job
            self._save()
        self.pending.put(job.id)
        return job

    def get(self, job_id: str) -> Job:
        with self.lock:
            if job_id not in self.jobs:
                raise StoreError("That job no longer exists.")
            return self.jobs[job_id]

    def list(self) -> list[Job]:
        with self.lock:
            return sorted(self.jobs.values(), key=lambda j: -j.created)

    def pause(self, job_id: str) -> Job:
        with self.lock:
            job = self.jobs.get(job_id)
            if not job:
                raise StoreError("That job no longer exists.")
            if job.status == "queued":
                job.status, job.detail = "paused", "Paused"
                self._save()
                return job
            if job.status == "running" and job_id in self.cancels:
                self.paused_ids.add(job_id)
                job.detail = "Pausing..."
                self.cancels[job_id].set()
            return job

    def resume(self, job_id: str) -> Job:
        with self.lock:
            job = self.jobs.get(job_id)
            if not job:
                raise StoreError("That job no longer exists.")
            if job.status not in ("paused", "failed"):
                return job
            self.paused_ids.discard(job_id)
            job.status, job.detail = "queued", "Waiting"
            self._save()
        self.pending.put(job.id)
        return job

    def cleanup_expired(self) -> int:
        """Delete finished packages older than auto_delete_days (0 = disabled)."""
        days = int(self.store.archive_config().get("auto_delete_days") or 0)
        if days <= 0:
            return 0
        cutoff = time.time() - days * 86400
        removed = 0
        with self.lock:
            for jid in [k for k, j in self.jobs.items() if j.status == "ready" and j.created < cutoff]:
                self.jobs.pop(jid, None)
                if jid.isalnum():
                    shutil.rmtree(self.store.packages / jid, ignore_errors=True)
                removed += 1
            if removed:
                self._save()
        return removed

    def stats(self) -> dict:
        with self.lock:
            jobs = list(self.jobs.values())
        running = next((j for j in jobs if j.status == "running"), None)
        queued = sum(1 for j in jobs if j.status == "queued")
        ready = sum(1 for j in jobs if j.status == "ready")
        free_gb = round(shutil.disk_usage(self.store.packages).free / (1024 ** 3), 1)
        return {
            "active_game": running.title if running else "Idle",
            "status": running.status if running else ("queued" if queued else "idle"),
            "progress": int(round(running.progress * 100)) if running else 0,
            "detail": running.detail if running else "",
            "queue_count": queued,
            "ready_count": ready,
            "free_gb": free_gb,
        }

    def remove(self, job_id: str) -> None:
        """Cancel a job, or delete its finished package."""
        with self.lock:
            self.paused_ids.discard(job_id)
            self.jobs.pop(job_id, None)
            if job_id in self.cancels:
                self.cancels[job_id].set()      # the worker deletes the files
            else:
                shutil.rmtree(self.store.packages / job_id, ignore_errors=True) if job_id.isalnum() else None
            self._save()

    def _save(self) -> None:
        write_json(self.file, [asdict(j) for j in self.jobs.values()])

    def _work(self) -> None:
        while True:
            self.cleanup_expired()
            job_id = self.pending.get()
            with self.lock:
                job = self.jobs.get(job_id)
                if not job or job.status != "queued":
                    continue
                cancel = self.cancels[job_id] = threading.Event()
                job.status = "running"
            out = self.store.packages / job_id

            def progress(detail: str, value: float, job=job) -> None:
                job.detail, job.progress = detail, round(value, 3)

            src_temp = None
            try:
                disc = self._find_disc(job.disc, wait_archive=True)
                if not disc:
                    raise convert.ConvertError("The disc dump is no longer in the library.")
                if self.builder is convert.build_package and isinstance(disc, (archive.ArchiveDisc, remote.RemoteDisc)):
                    if not self.store.keys() or not self.store.base_ready():
                        raise convert.ConvertError(
                            "Finish setup first: the base title or console keys are missing."
                        )
                    fw_path = self.store.base / "code/fw.img"
                    if not firmware.is_compatible(fw_path.read_bytes()):
                        raise convert.ConvertError(
                            "This base title's fw.img is not compatible. "
                            "Go to Settings → Base title on the Wii U and pick a different Wii VC title "
                            "(or upload a compatible base .zip in Home Assistant)."
                        )
                build_progress = progress
                if isinstance(disc, archive.ArchiveDisc):
                    src_temp = archive.download_and_extract(
                        disc,
                        self.store.archive_config(),
                        self.store.downloads,
                        f"{job.id}_src",
                        progress,
                        cancel,
                        download_base=self.archive.download_base,
                    )
                    real_gid, real_header = discs.read_header(src_temp)
                    real_title = discs._titles().get(real_gid) or real_header or disc.clean_title
                    real_genre = archive.lookup_genre(discs._genres(), real_gid) or disc.genre
                    with self.lock:
                        job.game_id = real_gid
                        job.title = real_title
                        self._save()
                    disc = discs.Disc(src_temp, disc.key, real_gid, real_title, real_genre, src_temp.stat().st_size)
                    build_progress = lambda detail, value: progress(detail, 0.25 + 0.75 * value)
                elif isinstance(disc, remote.RemoteDisc):
                    src_temp = self.store.downloads / f"{job.id}_src.{disc.fmt}"
                    remote.download(disc.url, src_temp, progress, cancel)
                    disc = discs.Disc(src_temp, disc.key, disc.game_id, disc.title, disc.genre, src_temp.stat().st_size)
                    build_progress = lambda detail, value: progress(detail, 0.20 + 0.80 * value)
                manifest = self.builder(disc, job.mode, self.store, out, build_progress, cancel, self.download_artwork)
                result = ("ready", "Ready to install", 1.0, manifest)
            except convert.Cancelled:
                result = ("failed", "Cancelled", 0.0, [])
            except (convert.ConvertError, discs.DiscError, StoreError) as e:
                result = ("failed", str(e), 0.0, [])
            except Exception as e:      # keep the queue alive whatever one game does
                log.exception("Conversion of %s failed", job.title)
                result = ("failed", f"Unexpected error: {e}", 0.0, [])
            finally:
                if src_temp:
                    src_temp.unlink(missing_ok=True)
            with self.lock:
                del self.cancels[job_id]
                was_paused = job_id in self.paused_ids
                self.paused_ids.discard(job_id)
                if was_paused and job_id in self.jobs:
                    job.status, job.detail = "paused", "Paused"
                    shutil.rmtree(out, ignore_errors=True)
                    self._save()
                    continue
                job.status, job.detail, job.progress, job.manifest = result
                if result[0] == "failed" or job_id not in self.jobs:
                    shutil.rmtree(out, ignore_errors=True)
                self._save()
                notify = (
                    result[0] in ("ready", "failed")
                    and job_id in self.jobs
                    and result[1] != "Cancelled"
                    and self.store.archive_config().get("notify_enabled", True)
                )
            if notify:
                msg = (
                    f"{job.title} is ready to install on your Wii U."
                    if result[0] == "ready"
                    else f"{job.title} failed: {result[1]}"
                )
                threading.Thread(target=_notify_ha, args=(job.title, msg, result[0], job.game_id), daemon=True).start()
