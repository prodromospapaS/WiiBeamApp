#!/usr/bin/env python3
"""Builds content/screenshots.json from IGDB v4 for Nintendo Wii (5) and Wii U (41).

Credentials are read strictly from environment variables (never stored in the app or repo):
    IGDB_CLIENT_ID=<Twitch app Client ID>
    IGDB_CLIENT_SECRET=<Twitch app Client Secret>

Output format (compact, ~500 KB):
{
  "base": "https://images.igdb.com/igdb/image/upload/t_screenshot_med/",
  "ext": ".jpg",
  "wii":  {"mariokartwii": ["sc1a2b", ...], ...},
  "wiiu": {"mariokart8":   ["sc6f2x", ...], ...}
}

WiiBeam checks this index first (fast 50-100 KB JPEGs, 4-8 gameplay photos per game) and
falls back to Libretro Named_Snaps/Named_Titles for any game not present.
"""

import json
import os
import re
import sys
import time
import urllib.error
import urllib.parse
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "..", "content", "screenshots.json")
TWITCH_TOKEN_URL = "https://id.twitch.tv/oauth2/token"
IGDB_GAMES_URL = "https://api.igdb.com/v4/games"

PLATFORM_WII = 5
PLATFORM_WIIU = 41
PAGE_SIZE = 500
MAX_SHOTS_PER_GAME = 8
IMG_BASE = "https://images.igdb.com/igdb/image/upload/t_screenshot_med/"
IMG_EXT = ".jpg"


def norm(title: str) -> str:
    # Strip trailing parenthetical tags like "(USA)" / "(Wii)" before normalizing.
    t = re.sub(r"\s*\([^)]*\)\s*$", "", title)
    while t != title:
        title = t
        t = re.sub(r"\s*\([^)]*\)\s*$", "", title)
    # Match WiiBeam's alphanumeric key style.
    return re.sub(r"[^a-z0-9]", "", title.lower())


def get_token(client_id: str, client_secret: str) -> str:
    body = urllib.parse.urlencode({
        "client_id": client_id,
        "client_secret": client_secret,
        "grant_type": "client_credentials",
    }).encode("utf-8")
    req = urllib.request.Request(
        TWITCH_TOKEN_URL,
        data=body,
        method="POST",
        headers={
            "Content-Type": "application/x-www-form-urlencoded",
            "Accept": "application/json",
            "User-Agent": "WiiBeamScreenshotIndexer/1.0",
        },
    )
    try:
        with urllib.request.urlopen(req, timeout=30) as resp:
            data = json.loads(resp.read().decode("utf-8"))
    except urllib.error.HTTPError as e:
        detail = e.read().decode("utf-8", errors="replace")[:300]
        raise RuntimeError(f"Twitch OAuth failed (HTTP {e.code}): {detail}") from None
    token = data.get("access_token")
    if not token:
        raise RuntimeError("Twitch OAuth response did not include access_token.")
    return token


def query_igdb(client_id: str, token: str, body: str) -> list:
    req = urllib.request.Request(
        IGDB_GAMES_URL,
        data=body.encode("utf-8"),
        method="POST",
        headers={
            "Client-ID": client_id,
            "Authorization": f"Bearer {token}",
            "Content-Type": "text/plain",
            "Accept": "application/json",
            "User-Agent": "WiiBeamScreenshotIndexer/1.0",
        },
    )
    for attempt in range(1, 5):
        try:
            with urllib.request.urlopen(req, timeout=45) as resp:
                return json.loads(resp.read().decode("utf-8"))
        except urllib.error.HTTPError as e:
            if e.code in (429, 500, 502, 503, 504) and attempt < 4:
                time.sleep(1.5 * attempt)
                continue
            raise
        except (urllib.error.URLError, TimeoutError):
            if attempt < 4:
                time.sleep(1.5 * attempt)
                continue
            raise
    return []


def fetch_all_for_platform(client_id: str, token: str, platform_id: int, label: str) -> dict:
    result = {}
    offset = 0
    while True:
        body = (
            f"fields name,alternative_names.name,screenshots.image_id; "
            f"where platforms = ({platform_id}) & screenshots != null; "
            f"sort id asc; "
            f"limit {PAGE_SIZE}; offset {offset};"
        )
        rows = query_igdb(client_id, token, body)
        if not rows:
            break
        for row in rows:
            shots = [
                s["image_id"]
                for s in (row.get("screenshots") or [])
                if isinstance(s, dict) and s.get("image_id")
            ][:MAX_SHOTS_PER_GAME]
            if not shots:
                continue
            names = [row.get("name", "")]
            for alt in row.get("alternative_names") or []:
                if isinstance(alt, dict) and alt.get("name"):
                    names.append(alt["name"])
            for name in names:
                k = norm(name)
                if not k:
                    continue
                if k not in result or len(shots) > len(result[k]):
                    result[k] = shots
        print(f"[{label}] fetched {len(rows)} games (offset {offset}, keys so far: {len(result)})", file=sys.stderr)
        if len(rows) < PAGE_SIZE:
            break
        offset += PAGE_SIZE
        # Stay well under IGDB's 4 requests/sec limit.
        time.sleep(0.35)
    return result


def main() -> int:
    client_id = os.environ.get("IGDB_CLIENT_ID", "").strip()
    client_secret = os.environ.get("IGDB_CLIENT_SECRET", "").strip()
    if not client_id or not client_secret:
        print("Error: set IGDB_CLIENT_ID and IGDB_CLIENT_SECRET environment variables.", file=sys.stderr)
        print("Create a free Twitch developer app at https://dev.twitch.tv/console/apps", file=sys.stderr)
        return 1

    print("[igdb] requesting OAuth token...", file=sys.stderr)
    token = get_token(client_id, client_secret)

    wii = fetch_all_for_platform(client_id, token, PLATFORM_WII, "wii")
    wiiu = fetch_all_for_platform(client_id, token, PLATFORM_WIIU, "wiiu")

    payload = {
        "base": IMG_BASE,
        "ext": IMG_EXT,
        "wii": dict(sorted(wii.items())),
        "wiiu": dict(sorted(wiiu.items())),
    }
    os.makedirs(os.path.dirname(OUT), exist_ok=True)
    with open(OUT, "w", encoding="utf-8") as f:
        json.dump(payload, f, separators=(",", ":"), ensure_ascii=True)
    size_kb = os.path.getsize(OUT) / 1024.0
    print(f"[igdb] wrote {OUT} ({size_kb:.1f} KB): wii={len(wii)} titles, wiiu={len(wiiu)} titles", file=sys.stderr)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
