#!/usr/bin/env python3
# Builds content/wiiu-catalog.txt, the browse list shown on the Wii U tab, at build time.
#
# Two public sources, joined by name + region:
#   - napi.v10lator.de  : the Wii U title list NUSspli uses (name, Title ID, region).
#   - gametdb.com       : box-art code, synopsis and genre per game.
# No title keys are fetched or stored. WiiBeam regenerates each title's key from its Title ID at install time
# (source/crypto.cpp, wiiuTitleKey), so the catalog needs only metadata.
#
# On any failure it leaves the existing catalog untouched and exits 0, so a build never breaks and the committed
# file is the offline fallback. GameTDB enrichment is best-effort: if it fails, names and IDs are still written.
#
# Overrides for the parser test: TITLES_SRC=<napi C file>, GAMETDB_SRC=<wiiutdb.xml file>.

import os
import re
import subprocess
import sys
import tempfile
import zipfile

NAPI_URL = "https://napi.v10lator.de/db?t=c"
GAMETDB_URL = "https://www.gametdb.com/wiiutdb.zip?LANG=EN"
HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "..", "content", "wiiu-catalog.txt")

# Title ID high 32 bits that are browsable: retail/eShop games (00050000) and demos (00050002).
GAME_HIGH = ("00050000", "00050002")
DESC_MAX = 700

# napi's feed is C with designated initialisers, leading zeros of the Title ID dropped, region an MCPRegion bitmask:
#   {.name="Mario Kart 8",.tid=0x50000010101D00,.region=2,.key=0}
ENTRY = re.compile(r'\.name="((?:\\.|[^"\\])*)"\s*,\s*\.tid=(0x[0-9A-Fa-f]+)\s*,\s*\.region=(\d+)')
GAME_BLOCK = re.compile(r"<game\b.*?</game>", re.S)


def region_of(mask):
    m = int(mask)
    if m & 2:
        return "USA"
    if m & 4:
        return "EUR"
    if m & 1:
        return "JPN"
    return ""


def region_letter(region):
    return {"USA": "E", "EUR": "P", "JPN": "J"}.get(region, "")


def norm(s):
    return re.sub(r"[^a-z0-9]", "", s.lower())


def unescape(name):
    return name.replace('\\"', '"').replace("\\\\", "\\").strip()


def clean_field(s):
    # Catalog fields are pipe-delimited and one line each.
    return re.sub(r"\s+", " ", s.replace("|", " ")).strip()


def curl(url, out, min_bytes, marker=None):
    # napi and GameTDB both intermittently drop connections, so force HTTP/1.1 and retry, as NUSspli's and
    # WiiUDownloader's own build scripts do.
    for attempt in range(1, 6):
        try:
            subprocess.run(
                ["curl", "-4", "--http1.1", "--compressed", "--retry", "3", "--retry-delay", "3",
                 "--retry-all-errors", "--max-time", "90", "-fsSL", "-A", "NUSspliBuilder/2.2", "-o", out, url],
                check=True, capture_output=True)
            if os.path.getsize(out) < min_bytes:
                continue
            if marker is not None:
                with open(out, encoding="utf-8", errors="replace") as f:
                    if marker not in f.read():
                        continue
            return True
        except Exception:  # noqa: BLE001 - retry on any curl failure
            pass
    return False


def load_napi():
    src = os.environ.get("TITLES_SRC")
    if src:
        with open(src, encoding="utf-8", errors="replace") as f:
            return f.read()
    tmp = tempfile.mkstemp(suffix=".c")[1]
    try:
        if curl(NAPI_URL, tmp, 200000, marker="titleEntry"):
            with open(tmp, encoding="utf-8", errors="replace") as f:
                return f.read()
    finally:
        _rm(tmp)
    raise RuntimeError("napi.v10lator.de did not return a usable database")


def load_gametdb():
    src = os.environ.get("GAMETDB_SRC")
    if src:
        with open(src, encoding="utf-8", errors="replace") as f:
            return f.read()
    tmp = tempfile.mkstemp(suffix=".zip")[1]
    try:
        if curl(GAMETDB_URL, tmp, 100000):
            with zipfile.ZipFile(tmp) as z:
                name = next((n for n in z.namelist() if n.endswith(".xml")), z.namelist()[0])
                return z.read(name).decode("utf-8", "replace")
    except Exception:  # noqa: BLE001 - enrichment is best-effort
        pass
    finally:
        _rm(tmp)
    return ""


def _rm(path):
    if path and os.path.exists(path):
        os.remove(path)


REGION_PAREN = re.compile(
    r"\s*\((USA|EUR|JPN|EN|FR|DE|ES|IT|JA|NL|PT|RU|KO|ZH|AUS|KOR|TWN)[^)]*\)\s*")


def game_code(art):
    # The game ignoring its region letter (id[3]), so regional variants compare equal.
    return art[:3] + art[4:] if len(art) >= 4 else art


def index_gametdb(xml):
    # norm(any known name for the game) -> list of {letter, art, syn, genre, title}.
    # Indexing every locale title and the name attribute (not just the EN title) lets many
    # more napi titles match, Japanese ones included.
    index = {}
    for block in GAME_BLOCK.finditer(xml):
        b = block.group(0)
        mid = re.search(r"<id>([^<]+)</id>", b)
        if not mid:
            continue
        art = mid.group(1).strip()
        letter = art[3] if len(art) >= 4 else ""
        genre = ""
        mg = re.search(r"<genre>([^<]*)</genre>", b)
        if mg:
            genre = mg.group(1).split(",")[0].strip().title()
        locales = re.findall(r'<locale lang="([^"]+)">(.*?)</locale>', b, re.S)
        inner = next((v for lang, v in locales if lang.upper() == "EN"), locales[0][1] if locales else "")
        names = []  # every name this game is known by, English title preferred for display
        mt = re.search(r"<title>([^<]*)</title>", inner)
        if mt and mt.group(1).strip():
            names.append(mt.group(1).strip())
        for _lang, loc in locales:
            lt = re.search(r"<title>([^<]*)</title>", loc)
            if lt and lt.group(1).strip():
                names.append(lt.group(1).strip())
        ma = re.search(r'<game name="([^"]*)"', b)
        if ma:
            names.append(REGION_PAREN.sub(" ", ma.group(1)).strip())
        names = [n for n in dict.fromkeys(names) if n]
        if not names:
            continue
        ms = re.search(r"<synopsis>(.*?)</synopsis>", inner, re.S)
        syn = clean_field(ms.group(1)) if ms else ""
        cand = {"letter": letter, "art": art, "syn": syn, "genre": genre, "title": names[0]}
        for nm in names:
            k = norm(nm)
            if k:
                index.setdefault(k, []).append(cand)
    return index


def match(index, name, region):
    want = region_letter(region)
    cands = index.get(norm(name))
    if cands:
        return next((c for c in cands if c["letter"] == want), cands[0])
    # Fall back to an unambiguous prefix match (a dropped subtitle, e.g. napi "Disney Epic
    # Mickey 2" vs GameTDB "Disney Epic Mickey 2: The Power of Two"). Only when every hit is
    # the same game (one game code, region aside), so we never pick a wrong sequel or title.
    n = norm(name)
    if len(n) >= 9:
        hits = [c for k, cl in index.items()
                if len(k) >= 9 and (k.startswith(n) or n.startswith(k)) for c in cl]
        if hits and len({game_code(c["art"]) for c in hits}) == 1:
            return next((c for c in hits if c["letter"] == want), hits[0])
    return None


def main():
    try:
        napi = load_napi()
    except Exception as e:  # noqa: BLE001
        print(f"[titles] could not fetch napi: {e}; keeping existing catalog", file=sys.stderr)
        return 0

    gametdb = load_gametdb()
    index = index_gametdb(gametdb) if gametdb else {}
    if not index:
        # Don't overwrite a good committed catalog with an art-less one just because GameTDB was flaky this run.
        if os.path.exists(OUT):
            print("[titles] GameTDB unavailable; keeping the existing enriched catalog", file=sys.stderr)
            return 0
        print("[titles] GameTDB unavailable; writing names and IDs without art/synopsis", file=sys.stderr)

    seen = set()
    rows = []
    matched = 0
    for m in ENTRY.finditer(napi):
        tid = int(m.group(2), 16)
        if f"{tid >> 32:08x}" not in GAME_HIGH:
            continue
        tid_hex = f"{tid:016X}"
        if tid_hex in seen:
            continue
        name = unescape(m.group(1))
        if not name:
            continue
        # Drop entries that are not games: the system update discs, companion "... App" titles
        # (e.g. "Rayman Legends Challenges App"), and one-character junk names.
        low = name.lower().strip()
        if "system update" in low or low.endswith(" app") or len(norm(name)) <= 1:
            continue
        seen.add(tid_hex)
        region = region_of(m.group(3))
        c = match(index, name, region)
        if c:
            matched += 1
            display, genre, art, desc = c["title"], c["genre"], c["art"], c["syn"][:DESC_MAX]
        else:
            display, genre, art, desc = name, "", "", ""
        rows.append((clean_field(display) or tid_hex, tid_hex, region, genre, art, desc))

    if not rows:
        print("[titles] parsed 0 titles; keeping existing catalog", file=sys.stderr)
        return 0

    rows.sort(key=lambda r: r[0].lower())
    with open(OUT, "w", encoding="utf-8", newline="\n") as f:
        f.write("# Wii U browse catalog, generated at build time by tools/build-titles.py.\n")
        f.write("# Sources: napi.v10lator.de (names, IDs) and gametdb.com (art, synopsis, genre). No title keys:\n")
        f.write("# WiiBeam regenerates each key from the Title ID at install time.\n")
        f.write("# Format: TITLEID|TITLEKEY|Name|Region|Genre|ArtID|Description\n")
        for display, tid_hex, region, genre, art, desc in rows:
            f.write(f"{tid_hex}||{display}|{region}|{genre}|{art}|{desc}\n")
    print(f"[titles] wrote {len(rows)} titles ({matched} enriched from GameTDB) to content/wiiu-catalog.txt")
    return 0


if __name__ == "__main__":
    sys.exit(main())
