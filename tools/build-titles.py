#!/usr/bin/env python3
# Fetches the Wii U title list from napi.v10lator.de (the database NUSspli uses) and writes it to
# content/wiiu-catalog.txt, the browse list shown on the Wii U tab. Run at build time by the Makefile.
#
# No title keys are fetched or stored. WiiBeam regenerates each title's key from its Title ID at install
# time (source/crypto.cpp, wiiuTitleKey), so the catalog needs only names and IDs.
#
# On any failure (no network, service down, unexpected format) it leaves the existing catalog untouched and
# exits 0, so a build never breaks and the committed file acts as an offline fallback.
#
# Set TITLES_SRC=<path> to parse a local file instead of fetching (used by the parser's test).

import os
import re
import subprocess
import sys
import tempfile
import time

URL = "https://napi.v10lator.de/db?t=c"
HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "..", "content", "wiiu-catalog.txt")

# Title ID high 32 bits that are browsable games: retail (00050000) and demos (00050002).
GAME_HIGH = ("00050000", "00050002")

# The feed is C with designated initialisers, e.g.
#   {.name="Mario Kart 8",.tid=0x50000010101D00,.region=2,.key=0}
# (leading zeros of the Title ID are dropped; region is an MCPRegion bitmask). We read the name, Title ID and
# region; the key field is a password index WiiBeam does not need (it regenerates the key from the Title ID).
ENTRY = re.compile(r'\.name="((?:\\.|[^"\\])*)"\s*,\s*\.tid=(0x[0-9A-Fa-f]+)\s*,\s*\.region=(\d+)')


def region_of(mask):
    # MCPRegion bitmask: 1=Japan, 2=USA, 4=Europe. Pick one for the region filter, preferring USA, then Europe.
    m = int(mask)
    if m & 2:
        return "USA"
    if m & 4:
        return "EUR"
    if m & 1:
        return "JPN"
    return ""


def unescape(name):
    return name.replace('\\"', '"').replace("\\\\", "\\").replace("|", " ").strip()


def load():
    src = os.environ.get("TITLES_SRC")
    if src:
        with open(src, encoding="utf-8", errors="replace") as f:
            return f.read()
    # napi.v10lator.de intermittently sends empty replies or broken HTTP/2, so force HTTP/1.1 and retry a few
    # times, as NUSspli's and WiiUDownloader's own build scripts do.
    tmp = tempfile.mkstemp(suffix=".c")[1]
    try:
        for attempt in range(1, 6):
            try:
                subprocess.run(
                    ["curl", "-4", "--http1.1", "--compressed", "--retry", "3", "--retry-delay", "3",
                     "--retry-all-errors", "--max-time", "60", "-fsS", "-A", "NUSspliBuilder/2.2", "-o", tmp, URL],
                    check=True, capture_output=True)
                with open(tmp, encoding="utf-8", errors="replace") as f:
                    data = f.read()
                if "titleEntry" in data and len(data) > 200000:
                    return data
            except Exception:  # noqa: BLE001 - retry on any curl failure
                pass
            if attempt < 5:
                time.sleep(5)
    finally:
        if os.path.exists(tmp):
            os.remove(tmp)
    raise RuntimeError("napi.v10lator.de did not return a usable database after 5 attempts")


def main():
    try:
        data = load()
    except Exception as e:  # noqa: BLE001 - any failure must be non-fatal
        print(f"[titles] could not fetch {URL}: {e}; keeping existing catalog", file=sys.stderr)
        return 0

    seen = set()
    rows = []
    for m in ENTRY.finditer(data):
        tid = int(m.group(2), 16)
        if f"{tid >> 32:08x}" not in GAME_HIGH:
            continue
        tid_hex = f"{tid:016X}"
        if tid_hex in seen:
            continue
        name = unescape(m.group(1))
        if not name:
            continue
        seen.add(tid_hex)
        rows.append((name, tid_hex, region_of(m.group(3))))

    if not rows:
        print("[titles] parsed 0 titles; keeping existing catalog", file=sys.stderr)
        return 0

    rows.sort(key=lambda r: r[0].lower())
    with open(OUT, "w", encoding="utf-8", newline="\n") as f:
        f.write("# Wii U browse catalog, generated at build time by tools/build-titles.py from napi.v10lator.de.\n")
        f.write("# No title keys: WiiBeam regenerates each key from the Title ID at install time.\n")
        f.write("# Format: TITLEID|TITLEKEY|Name|Region|Genre|ArtID|Description\n")
        for name, tid_hex, region in rows:
            f.write(f"{tid_hex}||{name}|{region}||\n")
    print(f"[titles] wrote {len(rows)} titles to content/wiiu-catalog.txt")
    return 0


if __name__ == "__main__":
    sys.exit(main())
