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

from PIL import Image, ImageDraw, ImageEnhance, ImageFilter, ImageFont

from .discs import Disc

log = logging.getLogger(__name__)
SOURCE = "https://raw.githubusercontent.com/UWUVCI-Prime/UWUVCI-Images/master/wii/{id}/{name}.png"
MAX_IMAGE = 8 * 1024 * 1024
TARGETS = {"iconTex": ((128, 128), "RGBA"), "bootTvTex": ((1280, 720), "RGB"), "bootDrcTex": ((854, 480), "RGB")}
ALT_REGIONS = "EPJKDFSIXUY"


def _download(game_id: str, name: str) -> Image.Image | None:
    if not game_id or len(game_id) != 6:
        return None
    candidates = dict.fromkeys([game_id, *(game_id[:3] + r + game_id[4:] for r in ALT_REGIONS)])
    for gid in candidates:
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


def _load_cover_image(game_id: str, cache_dir: Path | None) -> Image.Image | None:
    if not cache_dir or not game_id or len(game_id) != 6:
        return None
    path = cover(game_id, cache_dir)
    if not path:
        return None
    try:
        img = Image.open(path)
        img.load()
        return img.convert("RGB")
    except (OSError, ValueError):
        return None


def _compose_icon_from_cover(cov: Image.Image, size: tuple[int, int]) -> Image.Image:
    w, h = size
    bg = cov.resize((w, h), Image.Resampling.LANCZOS).filter(ImageFilter.GaussianBlur(radius=6))
    bg = ImageEnhance.Brightness(bg).enhance(0.45).convert("RGBA")
    pad = max(6, w // 14)
    inner_h = h - pad * 2
    inner_w = max(1, int(inner_h * cov.width / max(1, cov.height)))
    if inner_w > w - pad * 2:
        inner_w = w - pad * 2
        inner_h = max(1, int(inner_w * cov.height / max(1, cov.width)))
    fg = cov.resize((inner_w, inner_h), Image.Resampling.LANCZOS).convert("RGBA")
    bg.paste(fg, ((w - inner_w) // 2, (h - inner_h) // 2), fg)
    return bg


def _compose_banner_from_cover(cov: Image.Image, title: str, size: tuple[int, int]) -> Image.Image:
    w, h = size
    # Full-bleed blurred darkened cover background
    bg_scale = max(w / max(1, cov.width), h / max(1, cov.height))
    bw, bh = int(cov.width * bg_scale) + 1, int(cov.height * bg_scale) + 1
    bg = cov.resize((bw, bh), Image.Resampling.LANCZOS)
    left, top = (bw - w) // 2, (bh - h) // 2
    bg = bg.crop((left, top, left + w, top + h))
    bg = bg.filter(ImageFilter.GaussianBlur(radius=max(10, h // 32)))
    bg = ImageEnhance.Brightness(bg).enhance(0.32).convert("RGB")

    # Crisp framed box cover on the left
    cov_h = int(h * 0.72)
    cov_w = max(1, int(cov_h * cov.width / max(1, cov.height)))
    cx = int(w * 0.08)
    cy = (h - cov_h) // 2
    draw = ImageDraw.Draw(bg)
    draw.rectangle((cx - 4, cy - 4, cx + cov_w + 4, cy + cov_h + 4), fill=(0, 180, 240))
    fg = cov.resize((cov_w, cov_h), Image.Resampling.LANCZOS)
    bg.paste(fg, (cx, cy))

    # Clean title on the right
    tx = cx + cov_w + int(w * 0.06)
    max_tw = max(120, w - tx - int(w * 0.06))
    font_size = max(24, h // 11)
    font = ImageFont.load_default(font_size)
    wrap_chars = max(10, int(max_tw / (font_size * 0.56)))
    lines = "\n".join(textwrap.wrap(title, wrap_chars)[:4])
    draw.multiline_text((tx, h // 2 - int(h * 0.04)), lines, font=font, fill="white", anchor="lm", align="left")
    draw.rectangle((0, h - max(6, h // 72), w, h), fill=(0, 180, 240))
    return bg


def _draw(title: str, size: tuple[int, int]) -> Image.Image:
    """A plain title card, used when neither UWUVCI-Images nor GameTDB artwork exists."""
    w, h = size
    image = Image.new("RGB", size, (18, 52, 86))
    draw = ImageDraw.Draw(image)
    draw.rectangle((0, h - h // 12, w, h), fill=(0, 158, 206))
    font_size = h // 7 if w == h else h // 10
    font = ImageFont.load_default(font_size)
    lines = "\n".join(textwrap.wrap(title, max(8, int(w * 0.85 / (font_size * 0.55))))[:5])
    draw.multiline_text((w / 2, h * 0.46), lines, font=font, fill="white", anchor="mm", align="center")
    return image


def write(meta: Path, disc: Disc, download: bool, cover_cache: Path | None = None) -> None:
    tv = None
    cov = None
    cov_loaded = False

    def get_cov() -> Image.Image | None:
        nonlocal cov, cov_loaded
        if not cov_loaded:
            cov_loaded = True
            cov = _load_cover_image(disc.game_id, cover_cache) if download else None
        return cov

    for name, (size, mode) in TARGETS.items():
        image = _download(disc.game_id, name) if download else None
        if name == "bootTvTex":
            tv = image
        if image is None and name == "bootDrcTex" and tv is not None:
            image = tv
        if image is None:
            c = get_cov()
            if c is not None:
                image = _compose_icon_from_cover(c, size) if name == "iconTex" else _compose_banner_from_cover(c, disc.title, size)
        image = image or _draw(disc.title, size)
        image.convert(mode).resize(size, Image.Resampling.LANCZOS).save(meta / f"{name}.tga", "TGA", compression=None)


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
