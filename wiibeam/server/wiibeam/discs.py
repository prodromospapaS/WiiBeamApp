"""Read Wii disc headers and list the dumps in the library folder."""
from __future__ import annotations

import hashlib
import json
import struct
from dataclasses import dataclass
from functools import lru_cache
from pathlib import Path

EXTENSIONS = {".iso", ".wbfs", ".rvz", ".wia"}
WII_MAGIC = 0x5D1C9EA3
DATA = Path(__file__).parent / "data"


class DiscError(Exception):
    pass


@dataclass(frozen=True)
class Disc:
    path: Path
    key: str        # stable id used in URLs
    game_id: str
    title: str
    genre: str
    size: int

    def to_dict(self) -> dict:
        return {"key": self.key, "game_id": self.game_id, "title": self.title, "genre": self.genre,
                "size": self.size, "format": self.path.suffix.lower().lstrip("."), "file": self.path.name}


@lru_cache(maxsize=1)
def _titles() -> dict[str, str]:
    out = {}
    for line in (DATA / "wiitdb_EN.txt").read_text("utf-8", "replace").splitlines()[1:]:
        gid, sep, name = line.partition(" = ")
        if sep:
            out[gid.strip()] = name.strip()
    return out


@lru_cache(maxsize=1)
def _genres() -> dict[str, str]:
    return json.loads((DATA / "wiitdb_genres.json").read_text("utf-8"))


def lookup_genre(game_id: str) -> str:
    """Lookup formatted genre string for a game ID with 4-char and 3-char prefix fallback."""
    if not game_id:
        return ""
    genres = _genres()
    gid = game_id.strip().upper()
    if gid in genres:
        return genres[gid]
    if len(gid) >= 4:
        pref4 = gid[:4]
        for k, v in genres.items():
            if k.startswith(pref4):
                return v
    if len(gid) >= 3:
        pref3 = gid[:3]
        for k, v in genres.items():
            if k.startswith(pref3):
                return v
    return ""


def read_header(path: Path) -> tuple[str, str]:
    """Return (game id, title stored on the disc)."""
    try:
        with path.open("rb") as f:
            magic = f.read(4)
            offset = 0
            if magic == b"WBFS":
                f.seek(8)
                offset = 1 << f.read(1)[0]
            elif magic in (b"RVZ\x01", b"WIA\x01"):
                offset = 0x58
            f.seek(offset)
            header = f.read(0x80)
    except (OSError, IndexError) as e:
        raise DiscError(f"{path.name}: cannot be read ({e})") from e
    if len(header) < 0x80 or struct.unpack_from(">I", header, 0x18)[0] != WII_MAGIC:
        raise DiscError(f"{path.name}: not a Wii disc image")
    game_id = header[:6].decode("ascii", "replace")
    if not (game_id.isascii() and game_id.isalnum()):
        raise DiscError(f"{path.name}: invalid game ID")
    return game_id, header[0x20:0x60].split(b"\0", 1)[0].decode("utf-8", "replace").strip()


def load(path: Path, root: Path) -> Disc:
    game_id, name = read_header(path)
    relative = path.relative_to(root).as_posix()
    return Disc(path, hashlib.sha256(relative.encode()).hexdigest()[:16], game_id,
                _titles().get(game_id) or name or path.stem, lookup_genre(game_id), path.stat().st_size)


def scan(root: Path) -> tuple[list[Disc], list[str]]:
    discs, problems = [], []
    if root.is_dir():
        for p in root.rglob("*"):
            if p.suffix.lower() in EXTENSIONS and p.is_file():
                try:
                    discs.append(load(p, root))
                except DiscError as e:
                    problems.append(str(e))
    return sorted(discs, key=lambda d: d.title.lower()), problems
