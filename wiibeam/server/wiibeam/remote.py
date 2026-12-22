"""Optional self-hosted HTTP/HTTPS library source (directory listing or JSON index)."""
from __future__ import annotations

import hashlib
import html.parser
import json
import logging
import re
import struct
import threading
import urllib.error
import urllib.parse
import urllib.request
from dataclasses import dataclass
from pathlib import Path
from typing import Callable

from . import convert, discs
from .store import StoreError, read_json, write_json

log = logging.getLogger(__name__)
USER_AGENT = "WiiBeam"
ID_IN_NAME = re.compile(r"\[([A-Z0-9]{6})\]")


class _Links(html.parser.HTMLParser):
    def __init__(self) -> None:
        super().__init__()
        self.hrefs: list[str] = []

    def handle_starttag(self, tag: str, attrs: list[tuple[str, str | None]]) -> None:
        if tag.lower() == "a":
            for k, v in attrs:
                if k.lower() == "href" and v:
                    self.hrefs.append(v)


@dataclass(frozen=True)
class RemoteDisc:
    url: str
    key: str
    game_id: str
    title: str
    genre: str
    size: int
    fmt: str

    def to_dict(self) -> dict:
        return {"key": self.key, "game_id": self.game_id, "title": self.title, "genre": self.genre,
                "size": self.size, "format": self.fmt, "file": Path(urllib.parse.urlparse(self.url).path).name,
                "remote": True}


def _parse_header_bytes(raw: bytes, filename: str) -> tuple[str, str] | None:
    if len(raw) < 0x80:
        return None
    magic = raw[:4]
    offset = 0
    if magic == b"WBFS" and len(raw) >= 9:
        offset = 1 << raw[8]
    elif magic in (b"RVZ\x01", b"WIA\x01"):
        offset = 0x58
    if len(raw) < offset + 0x80:
        return None
    header = raw[offset:offset + 0x80]
    if struct.unpack_from(">I", header, 0x18)[0] != discs.WII_MAGIC:
        return None
    gid = header[:6].decode("ascii", "replace")
    if not (gid.isascii() and gid.isalnum()):
        return None
    title = header[0x20:0x60].split(b"\0", 1)[0].decode("utf-8", "replace").strip()
    return gid, title or Path(filename).stem


def _probe(url: str) -> tuple[str, str, int] | None:
    """Read disc header via HTTP Range (first 256 bytes) and total Content-Length."""
    req = urllib.request.Request(url, headers={"User-Agent": USER_AGENT, "Range": "bytes=0-255"})
    try:
        with urllib.request.urlopen(req, timeout=10) as r:
            raw = r.read(256)
            cr = r.headers.get("Content-Range", "")
            if "/" in cr and cr.rsplit("/", 1)[1].isdigit():
                size = int(cr.rsplit("/", 1)[1])
            else:
                size = int(r.headers.get("Content-Length") or 0)
    except (OSError, ValueError):
        return None
    parsed = _parse_header_bytes(raw, urllib.parse.urlparse(url).path)
    if parsed:
        return parsed[0], parsed[1], size
    name = urllib.parse.unquote(Path(urllib.parse.urlparse(url).path).name)
    m = ID_IN_NAME.search(name)
    if m:
        return m.group(1), Path(name).stem, size
    return None


def scan(library_url: str, cache_file: Path) -> tuple[list[RemoteDisc], list[str]]:
    url = library_url.strip()
    if not url:
        return [], []
    if not (url.startswith("http://") or url.startswith("https://")):
        return [], ["Remote library URL must start with http:// or https://"]
    try:
        req = urllib.request.Request(url, headers={"User-Agent": USER_AGENT})
        with urllib.request.urlopen(req, timeout=15) as r:
            ctype = (r.headers.get("Content-Type") or "").lower()
            body = r.read(2 * 1024 * 1024).decode("utf-8", "replace")
    except OSError as e:
        return [], [f"Remote library could not be reached ({e})"]

    cache: dict[str, dict] = read_json(cache_file, {})
    items: list[RemoteDisc] = []
    dirty = False

    if "json" in ctype or body.lstrip().startswith("["):
        try:
            entries = json.loads(body)
        except json.JSONDecodeError:
            return [], ["Remote library JSON could not be parsed."]
        candidates = [(urllib.parse.urljoin(url, str(e["url"])), e) for e in entries if isinstance(e, dict) and e.get("url")]
    else:
        parser = _Links()
        parser.feed(body)
        candidates = []
        seen_urls = set()
        for href in parser.hrefs:
            full = urllib.parse.urljoin(url, href)
            if full in seen_urls:
                continue
            ext = Path(urllib.parse.urlparse(full).path).suffix.lower()
            if ext in discs.EXTENSIONS:
                seen_urls.add(full)
                candidates.append((full, {}))

    titles = discs._titles()
    genres = discs._genres()
    for full, meta in candidates:
        ext = Path(urllib.parse.urlparse(full).path).suffix.lower().lstrip(".")
        if ext not in {e.lstrip(".") for e in discs.EXTENSIONS}:
            continue
        key = "r_" + hashlib.sha256(full.encode()).hexdigest()[:14]
        gid = str(meta.get("game_id", "")).strip()
        title = str(meta.get("title", "")).strip()
        size = int(meta.get("size") or 0)
        if not gid:
            cached = cache.get(full)
            if cached:
                gid, title, size = cached["game_id"], cached["title"], cached["size"]
            else:
                probed = _probe(full)
                if not probed:
                    continue
                gid, title, size = probed
                cache[full] = {"game_id": gid, "title": title, "size": size}
                dirty = True
        items.append(RemoteDisc(
            url=full,
            key=key,
            game_id=gid,
            title=titles.get(gid) or title or gid,
            genre=str(meta.get("genre") or genres.get(gid, "")),
            size=size,
            fmt=ext,
        ))
    if dirty:
        write_json(cache_file, cache)
    return sorted(items, key=lambda d: d.title.lower()), []


def download(url: str, dest: Path, progress: Callable[[str, float], None], cancel: threading.Event) -> None:
    req = urllib.request.Request(url, headers={"User-Agent": USER_AGENT})
    try:
        with urllib.request.urlopen(req, timeout=30) as r, dest.open("wb") as out:
            total = int(r.headers.get("Content-Length") or 0)
            done = 0
            while True:
                if cancel.is_set():
                    raise convert.Cancelled
                chunk = r.read(256 * 1024)
                if not chunk:
                    break
                out.write(chunk)
                done += len(chunk)
                if total:
                    progress(f"Downloading ({done * 100 // total}%)", 0.2 * done / total)
                else:
                    progress(f"Downloading ({done // (1024 * 1024)} MB)", 0.05)
    except urllib.error.HTTPError as e:
        raise StoreError(f"Remote download failed (HTTP {e.code}).") from e
    except OSError as e:
        raise StoreError(f"Remote download failed ({e}).") from e
