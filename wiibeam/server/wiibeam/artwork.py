"""Home menu icon and boot screens as the uncompressed TGA files the Wii U expects, and box covers."""
from __future__ import annotations

import html as html_lib
import io
import json
import logging
import re
import textwrap
import threading
import urllib.error
import urllib.request
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

from .discs import Disc

log = logging.getLogger(__name__)
SOURCE = "https://raw.githubusercontent.com/UWUVCI-Prime/UWUVCI-Images/master/wii/{id}/{name}.png"
MAX_IMAGE = 8 * 1024 * 1024
TARGETS = {"iconTex": ((128, 128), "RGBA"), "bootTvTex": ((1280, 720), "RGB"), "bootDrcTex": ((854, 480), "RGB")}


def _download(game_id: str, name: str) -> Image.Image | None:
    for gid in dict.fromkeys([game_id, *(game_id[:3] + r + game_id[4:] for r in "EPJ")]):
        try:
            with urllib.request.urlopen(SOURCE.format(id=gid, name=name), timeout=8) as r:
                image = Image.open(io.BytesIO(r.read(MAX_IMAGE)))
                image.load()
                return image
        except urllib.error.HTTPError:
            continue
        except (OSError, ValueError) as e:
            log.info("No artwork for %s: %s", gid, e)
            return None
    return None


def _draw(title: str, size: tuple[int, int]) -> Image.Image:
    """A plain title card, used when there is no artwork."""
    w, h = size
    image = Image.new("RGB", size, (18, 52, 86))
    draw = ImageDraw.Draw(image)
    draw.rectangle((0, h - h // 12, w, h), fill=(0, 158, 206))
    font_size = h // 7 if w == h else h // 10
    font = ImageFont.load_default(font_size)
    lines = "\n".join(textwrap.wrap(title, max(8, int(w * 0.85 / (font_size * 0.55))))[:5])
    draw.multiline_text((w / 2, h * 0.46), lines, font=font, fill="white", anchor="mm", align="center")
    return image


def write(meta: Path, disc: Disc, download: bool) -> None:
    tv = None
    for name, (size, mode) in TARGETS.items():
        image = _download(disc.game_id, name) if download else None
        if name == "bootTvTex":
            tv = image
        image = image or (tv if name == "bootDrcTex" else None) or _draw(disc.title, size)
        image.convert(mode).resize(size, Image.Resampling.LANCZOS).save(meta / f"{name}.tga", "TGA")


COVER = "https://art.gametdb.com/wii/cover/{lang}/{id}.png"
COVER_LANGS = {"E": "US", "N": "US", "J": "JA", "K": "KO", "Q": "KO", "T": "KO", "D": "DE", "F": "FR", "S": "ES",
               "I": "IT", "H": "NL", "U": "AU", "R": "RU", "W": "ZH"}
PNG = b"\x89PNG\r\n\x1a\n"


def cover(game_id: str, cache: Path) -> Path | None:
    """Front cover for a game ID, downloaded once. A game without one is remembered too."""
    cache.mkdir(parents=True, exist_ok=True)
    png, missing = cache / f"{game_id}.png", cache / f"{game_id}.none"
    if png.exists():
        return png
    if missing.exists():
        return None
    for lang in dict.fromkeys((COVER_LANGS.get(game_id[3], "EN"), "EN", "US", "JA")):
        request = urllib.request.Request(COVER.format(lang=lang, id=game_id), headers={"User-Agent": "WiiBeam"})
        try:
            with urllib.request.urlopen(request, timeout=10) as r:
                data = r.read(MAX_IMAGE)
        except urllib.error.HTTPError as e:
            if e.code == 404:
                continue
            return None
        except OSError:
            return None         # offline: try again next time
        if data.startswith(PNG):
            tmp = png.with_suffix(f".{threading.get_ident()}.tmp")
            tmp.write_bytes(data)
            tmp.replace(png)
            return png
    missing.touch()
    return None


def metadata(game_id: str, cache: Path) -> dict[str, str]:
    """Fetch and cache short player count and real game synopsis from GameTDB."""
    cache.mkdir(parents=True, exist_ok=True)
    meta_file = cache / f"{game_id}.meta2.json"
    if meta_file.exists():
        try:
            return json.loads(meta_file.read_text("utf-8"))
        except (OSError, ValueError):
            pass
    url = f"https://www.gametdb.com/Wii/{game_id}"
    req = urllib.request.Request(url, headers={"User-Agent": "WiiBeam"})
    try:
        with urllib.request.urlopen(req, timeout=8) as r:
            body = r.read(256 * 1024).decode("utf-8", "replace")
    except OSError:
        return {"players": "", "synopsis": ""}

    players = ""
    pm = re.search(r"players[^<]*</td>\s*<td[^>]*>\s*([^<]+)", body, re.I)
    if pm:
        players = re.sub(r"\s+", " ", html_lib.unescape(pm.group(1))).strip()[:40]

    synopsis = ""
    # Only extract actual game synopsis from the game info table, never the generic site meta tag.
    sm = re.search(r"synopsis[^<]*</td>\s*<td[^>]*>(.*?)</td>", body, re.I | re.S)
    if sm:
        cleaned = re.sub(r"<[^>]+>", " ", html_lib.unescape(sm.group(1)))
        cleaned = re.sub(r"\s+", " ", cleaned).strip()
        if cleaned and "games database" not in cleaned.lower() and "gametdb" not in cleaned.lower():
            synopsis = cleaned[:360]

    result = {"players": players, "synopsis": synopsis}
    try:
        meta_file.write_text(json.dumps(result), "utf-8")
    except OSError:
        pass
    return result
