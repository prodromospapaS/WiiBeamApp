"""Disc dump -> installable Wii U package. Runs entirely with Linux tools."""
from __future__ import annotations

import hashlib
import re
import shutil
import subprocess
import threading
import zlib
from pathlib import Path
from typing import Callable
from xml.sax.saxutils import escape

from . import artwork, firmware, nfs
from .discs import Disc, read_header
from .store import Store

GIB = 1024 ** 3
NEEDED_SPACE = 20 * GIB
LANGUAGES = ("ja", "en", "fr", "de", "it", "es", "zhs", "ko", "nl", "pt", "ru", "zht")
Progress = Callable[[str, float], None]


class ConvertError(Exception):
    pass


class Cancelled(Exception):
    pass


def run(args: list[str], what: str, cancel: threading.Event, cwd: Path | None = None) -> None:
    """Run a tool, stopping it when the job is cancelled."""
    log = (cwd or Path("/tmp")) / f".{what.replace(' ', '_')}.log"
    with log.open("wb+") as out:
        try:
            proc = subprocess.Popen([str(a) for a in args], cwd=cwd, stdout=out, stderr=subprocess.STDOUT,
                                    stdin=subprocess.DEVNULL)
        except OSError as e:
            raise ConvertError(f"{what}: {args[0]} could not start ({e})") from e
        try:
            while True:
                try:
                    code = proc.wait(0.5)
                    break
                except subprocess.TimeoutExpired:
                    if cancel.is_set():
                        raise Cancelled from None
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
        if code:
            out.seek(0)
            lines = out.read().decode("utf-8", "replace").strip().splitlines()
            tail = [line for line in lines if "key" not in line.lower()][-6:]   # never show keys
            raise ConvertError(f"{what} failed: " + " / ".join(tail))
    log.unlink(missing_ok=True)


def title_id(game_id: str) -> str:
    """Same title IDs as WiiBeam for Windows, so reinstalling a game replaces it instead of duplicating it."""
    h = zlib.crc32(game_id.encode("ascii"))
    return f"00050002{max(0x1000, (h >> 16) & 0xFFFE):04X}{max(0x0100, h & 0xFF00):04X}"


def _set_tags(path: Path, values: dict[str, str]) -> None:
    raw = path.read_bytes()
    encoding = "utf-8-sig" if raw.startswith(b"\xef\xbb\xbf") else "utf-8"
    text = raw.decode(encoding)
    for tag, value in values.items():
        text, n = re.subn(rf"(<{tag}\b[^>]*>).*?(</{tag}>)", lambda m: m[1] + value + m[2], text, flags=re.S)
        if not n and tag in ("title_id", "group_id"):
            raise ConvertError(f"The base title's {path.name} has no {tag}.")
    path.write_bytes(text.encode(encoding))


def write_metadata(stage: Path, disc: Disc) -> str:
    tid = title_id(disc.game_id)
    group = f"0000{tid[8:12]}"
    name = escape(disc.title)
    short = escape(disc.title[:64])
    meta = {"product_code": f"WUP-N-{disc.game_id[:4]}", "title_id": tid, "group_id": group, "drc_use": "65537",
            "reserved_flag2": disc.game_id[:4].encode().hex().upper()}
    for lang in LANGUAGES:
        meta[f"longname_{lang}"], meta[f"shortname_{lang}"] = name, short
    _set_tags(stage / "meta/meta.xml", meta)
    _set_tags(stage / "code/app.xml", {"title_id": tid, "group_id": group})
    return tid


def _one(folder: Path, name: str) -> Path:
    found = next(folder.rglob(name), None)
    if not found:
        raise ConvertError(f"The disc's {name} could not be extracted.")
    return found


def build_package(disc: Disc, mode: str, store: Store, out: Path, progress: Progress,
                  cancel: threading.Event, download_artwork: bool = True) -> list[dict]:
    """Build the package into `out` and return its file manifest."""
    keys = store.keys()
    if not keys or not store.base_ready():
        raise ConvertError("Finish setup on the Wii U first: the base title or console keys are missing.")
    if shutil.disk_usage(store.work).free < NEEDED_SPACE:
        raise ConvertError(f"At least {NEEDED_SPACE // GIB} GB of free space is needed to convert a game.")

    stage = store.work / "stage"
    shutil.rmtree(store.work, ignore_errors=True)
    shutil.rmtree(out, ignore_errors=True)
    store.work.mkdir(parents=True)
    tmp = store.work

    def check() -> None:
        if cancel.is_set():
            raise Cancelled

    try:
        progress("Reading the disc", 0.02)
        source = disc.path
        if disc.path.suffix.lower() in (".rvz", ".wia"):
            source = tmp / "full.iso"
            run(["nodtool", "convert", disc.path, source], "Disc decompression", cancel, tmp)
            if read_header(source)[0] != disc.game_id:
                raise ConvertError("The decompressed disc has a different game ID; the dump may be damaged.")

        progress("Removing update and padding data", 0.2)
        files, trimmed = tmp / "files", tmp / "game.iso"
        run(["wit", "extract", source, "--DEST", files, "--psel", "data", "-q"], "Disc extraction", cancel, tmp)
        if source != disc.path:
            source.unlink()
        run(["wit", "copy", files, "--DEST", trimmed, "--iso", "--links", "-o", "-q"], "Disc rebuild", cancel, tmp)
        shutil.rmtree(files)
        signing = tmp / "signing"
        run(["wit", "extract", trimmed, "--psel", "data", "--files", "+tmd.bin", "--files", "+ticket.bin",
             "--DEST", signing, "-q"], "Disc ticket extraction", cancel, tmp)

        progress("Preparing the Wii U title", 0.4)
        shutil.copytree(store.base, stage)
        for old in (*stage.glob("content/*.nfs"), *stage.glob("code/rvlt.*"), stage / "meta/bootSound.btsnd"):
            old.unlink(missing_ok=True)
        shutil.copy2(_one(signing, "tmd.bin"), stage / "code/rvlt.tmd")
        shutil.copy2(_one(signing, "ticket.bin"), stage / "code/rvlt.tik")
        fw = stage / "code/fw.img"
        fw.write_bytes(firmware.patch(fw.read_bytes(), mode))
        write_metadata(stage, disc)
        artwork.write(stage / "meta", disc, download_artwork, cover_cache=store.data / "covers")

        def on_sector(done: int, total: int) -> None:
            check()
            progress("Building the Wii U disc container", 0.45 + 0.2 * done / total)

        nfs.convert(trimmed, stage / "content", (stage / "code/htk.bin").read_bytes(),
                    bytes.fromhex(keys["wii_common"]), on_sector)
        trimmed.unlink()

        progress("Packing for installation", 0.65)
        out.mkdir(parents=True)
        # The packer falls back to a file for this key, which keeps it out of the process list.
        (tmp / "encryptKeyWith").write_text(keys["wiiu_common"])
        run(["java", "-jar", "/opt/nuspacker.jar", "-in", stage, "-out", out], "Packing", cancel, tmp)
        for suffix in (".tmd", ".tik", ".cert", ".app"):
            if not list(out.glob(f"*{suffix}")):
                raise ConvertError(f"The package is incomplete: no {suffix} file was made.")

        manifest = []
        names = sorted(p for p in out.iterdir() if p.is_file())
        for i, p in enumerate(names):
            check()
            progress("Checking the package", 0.95 + 0.05 * i / len(names))
            with p.open("rb") as f:
                digest = hashlib.file_digest(f, "sha256").hexdigest()
            manifest.append({"name": p.name, "size": p.stat().st_size, "sha256": digest})
        return manifest
    except (nfs.NfsError, firmware.FirmwareError) as e:
        raise ConvertError(str(e)) from e
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
        tmp.mkdir(parents=True, exist_ok=True)
