"""One-at-a-time conversion queue. Finished packages stay until a console has installed them."""
from __future__ import annotations

import logging
import queue
import secrets
import shutil
import threading
import time
from dataclasses import asdict, dataclass, field

from . import archive, convert, discs, remote
from .firmware import MODES
from .store import Store, StoreError, read_json, write_json

log = logging.getLogger(__name__)


@dataclass
class Job:
    id: str
    disc: str
    title: str
    game_id: str
    mode: str
    status: str = "queued"      # queued | running | ready | failed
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

    def remove(self, job_id: str) -> None:
        """Cancel a job, or delete its finished package."""
        with self.lock:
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
            job_id = self.pending.get()
            with self.lock:
                job = self.jobs.get(job_id)
                if not job:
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
                job.status, job.detail, job.progress, job.manifest = result
                if result[0] == "failed" or job_id not in self.jobs:
                    shutil.rmtree(out, ignore_errors=True)
                self._save()
