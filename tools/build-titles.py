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
import sys

URL = "https://napi.v10lator.de/db?t=c"
HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "..", "content", "wiiu-catalog.txt")

# Title ID high 32 bits that are browsable games: retail (00050000) and demos (00050002).
GAME_HIGH = ("00050000", "00050002")

# A TitleEntry in the fetched C is { "Name", 0x<TID>, <region>, <key> } (see NUSspli include/gtitles.h). We read
# the name and Title ID, and the region token when present; the key field is a password index we ignore.
ENTRY = re.compile(r'\{\s*"((?:\\.|[^"\\])*)"\s*,\s*(0x[0-9A-Fa-f]{16})\s*(?:,\s*([A-Za-z0-9_]+))?')


def region_of(token):
    if not token:
        return ""
    t = token.upper()
    if "JAP" in t or "JPN" in t or t.endswith("_1") or t == "1":
        return "JPN"
    if "USA" in t or t == "2":
        return "USA"
    if "EUR" in t or t == "4":
        return "EUR"
    return ""


def unescape(name):
    return name.replace('\\"', '"').replace("\\\\", "\\").replace("|", " ").strip()


def load():
    src = os.environ.get("TITLES_SRC")
    if src:
        with open(src, encoding="utf-8", errors="replace") as f:
            return f.read()
    import ssl
    import urllib.request
    req = urllib.request.Request(URL, headers={"User-Agent": "WiiBeam build"})
    with urllib.request.urlopen(req, timeout=60, context=ssl.create_default_context()) as r:
        return r.read().decode("utf-8", "replace")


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
