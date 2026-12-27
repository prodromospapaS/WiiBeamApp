#!/usr/bin/env python3
"""Builds content/wii-controllers.txt from GameTDB's wiitdb.xml.

Maps each 6-character Wii Game ID to the recommended WiiBeam controller mode key:
    gamepad_cc                  - supports Classic Controller
    gamepad_wiimote_horizontal  - Wii Remote only (no required Nunchuk/MotionPlus)
    wiimotes_only               - requires Nunchuk or MotionPlus / motion accessories

Output format: GAMEID<TAB>mode_key (one per line).
"""

import os
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET
import zipfile

WIITDB_URL = "https://www.gametdb.com/wiitdb.zip?LANG=EN"
HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "..", "content", "wii-controllers.txt")


def download(url: str, dest: str) -> bool:
    for attempt in range(1, 5):
        try:
            subprocess.run(
                ["curl", "-4", "--http1.1", "--retry", "3", "--retry-delay", "2",
                 "--max-time", "90", "-fsSL", "-A", "WiiBeamBuilder/1.0", "-o", dest, url],
                check=True, capture_output=True,
            )
            if os.path.getsize(dest) > 10000:
                return True
        except Exception:
            pass
    return False


def recommend(game_el: ET.Element) -> str:
    inp = game_el.find("input")
    if inp is None:
        return ""
    controls = {}
    for ctrl in inp.findall("control"):
        ctype = (ctrl.attrib.get("type") or "").strip().lower()
        req = (ctrl.attrib.get("required") or "").strip().lower() == "true"
        if ctype:
            controls[ctype] = controls.get(ctype, False) or req

    if "classiccontroller" in controls:
        return "gamepad_cc"
    if controls.get("nunchuk") or controls.get("motionplus") or controls.get("balanceboard") or controls.get("wheel"):
        return "wiimotes_only"
    if "wiimote" in controls:
        return "gamepad_wiimote_horizontal"
    return ""


def main() -> int:
    with tempfile.TemporaryDirectory() as tmp:
        zpath = os.path.join(tmp, "wiitdb.zip")
        src = os.environ.get("WIITDB_SRC")
        if src:
            with open(src, "rb") as f:
                xml_bytes = f.read()
        else:
            print("[controllers] downloading wiitdb.zip...", file=sys.stderr)
            if not download(WIITDB_URL, zpath):
                print("[controllers] GameTDB unavailable; keeping existing file", file=sys.stderr)
                return 0
            with zipfile.ZipFile(zpath) as zf:
                names = [n for n in zf.namelist() if n.lower().endswith(".xml")]
                if not names:
                    print("[controllers] no XML in wiitdb.zip", file=sys.stderr)
                    return 0
                xml_bytes = zf.read(names[0])

    root = ET.fromstring(xml_bytes)
    entries = {}
    counts = {}
    for game in root.findall("game"):
        gid_el = game.find("id")
        if gid_el is None or not gid_el.text:
            continue
        gid = gid_el.text.strip().upper()
        if len(gid) != 6:
            continue
        mode = recommend(game)
        if not mode:
            continue
        entries[gid] = mode
        counts[mode] = counts.get(mode, 0) + 1

    os.makedirs(os.path.dirname(OUT), exist_ok=True)
    with open(OUT, "w", encoding="utf-8", newline="\n") as f:
        f.write("# Recommended Wii controller mode per GameTDB ID (from wiitdb.xml)\n")
        for gid in sorted(entries):
            f.write(f"{gid}\t{entries[gid]}\n")

    size_kb = os.path.getsize(OUT) / 1024.0
    print(f"[controllers] wrote {len(entries)} entries to {OUT} ({size_kb:.1f} KB): {counts}", file=sys.stderr)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
