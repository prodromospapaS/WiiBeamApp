"""Fetch Wii game dumps from Archive.org Redump collections with login & resume support."""
from __future__ import annotations

import concurrent.futures
import hashlib
import json
import logging
import re
import shutil
import threading
import time
import urllib.parse
import zipfile
from dataclasses import asdict, dataclass
from pathlib import Path
from typing import Callable

import requests

from . import convert, discs
from .store import DEFAULT_ARCHIVE_ITEMS, Store, StoreError

log = logging.getLogger(__name__)

CATALOG_CACHE_FILE = "archive_catalog.json"
CATALOG_MAX_AGE_DAYS = 7
CHUNK_SIZE = 256 * 1024
PARALLEL_CONNECTIONS = 4
PARALLEL_MIN_SIZE = 16 * 1024 * 1024
USER_AGENT = "WiiBeam/2.0 (https://archive.org)"

REGION_TAGS = (
    "USA", "Europe", "Japan", "Korea", "Australia", "World",
    "Taiwan", "Hong Kong", "China", "Brazil", "Scandinavia",
    "Russia", "Germany", "France", "Spain", "Italy", "Netherlands",
)

LANG_RE = re.compile(r"^[A-Z][a-z](?:-[A-Za-z]+)?(?:,[A-Z][a-z](?:-[A-Za-z]+)?)*$")
ARTICLE_RE = re.compile(r"^(.*?), (The|A|An|Die|Der|Das|Le|La|Les|L'|El|Los|Las|Il)( - .*)?$")

REGION_ID_PREF = {
    "USA": "EN", "Europe": "PXYZDFSIHU", "Japan": "J", "Korea": "KQT", "Australia": "UP",
    "World": "EPJ", "Germany": "DP", "France": "FP", "Spain": "SP", "Italy": "IP", "UK": "P",
    "Netherlands": "HP", "Scandinavia": "P", "Russia": "RP", "Taiwan": "W", "China": "C", "Asia": "KWJ",
}


class ArchiveError(StoreError):
    pass


class ArchiveAuthError(ArchiveError):
    pass


def _move_article(title: str) -> str:
    """'Legend of Zelda, The - Twilight Princess' -> 'The Legend of Zelda - Twilight Princess'."""
    m = ARTICLE_RE.match(title)
    if not m:
        return title
    base, art, rest = m.group(1), m.group(2), m.group(3) or ""
    sep = "" if art.endswith("'") else " "
    return f"{art}{sep}{base}{rest}"


def parse_redump_name(name: str) -> dict[str, str]:
    """Split a Redump file name into title / region / languages / version."""
    stem = re.sub(r"\.(zip|rvz|iso|wbfs|wia)$", "", name, flags=re.IGNORECASE)
    title_part = stem.split(" (", 1)[0].strip()
    groups = re.findall(r"\(([^)]+)\)", stem)
    region = ""
    for g in groups:
        parts = [p.strip().lower() for p in g.split(",")]
        for tag in REGION_TAGS:
            if tag.lower() in parts:
                region = tag
                break
        if region:
            break
    if not region and groups:
        region = groups[0].strip()

    languages = ""
    version_bits: list[str] = []
    for g in groups[1:]:
        gs = g.strip()
        if not languages and LANG_RE.match(gs):
            languages = gs
        else:
            version_bits.append(gs)
    return {
        "title": _move_article(title_part),
        "region": region or "Other",
        "languages": languages,
        "version": ", ".join(version_bits),
    }


def _norm(s: str) -> str:
    s = _move_article(s).lower().replace("&", "and")
    return re.sub(r"[^a-z0-9]", "", s)


class TitleIndex:
    """Reverse index of GameTDB titles -> game IDs, used to find IDs/covers for Archive.org entries."""

    def __init__(self, titles: dict[str, str]):
        self.by_norm: dict[str, list[str]] = {}
        for gid, t in titles.items():
            if len(gid) != 6:
                continue
            self.by_norm.setdefault(_norm(t), []).append(gid)

    def resolve(self, title: str, region: str) -> str:
        ids = self.by_norm.get(_norm(title))
        if not ids:
            short = title.split(" - ", 1)[0]
            ids = self.by_norm.get(_norm(short)) if short != title else None
        if not ids:
            return ""
        first_region = region.split(",")[0].strip()
        for ch in REGION_ID_PREF.get(first_region, ""):
            for gid in ids:
                if gid[3] == ch:
                    return gid
        return ids[0]


_title_index_lock = threading.Lock()
_title_index: TitleIndex | None = None


def _get_title_index() -> TitleIndex:
    global _title_index
    if _title_index is None:
        with _title_index_lock:
            if _title_index is None:
                _title_index = TitleIndex(discs._titles())
    return _title_index


def lookup_genre(genres: dict[str, str], game_id: str) -> str:
    """Lookup genre for a game ID with 4-char and 3-char prefix fallback."""
    if not genres or not game_id:
        return ""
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


@dataclass(frozen=True)
class ArchiveDisc:
    item_id: str
    name: str
    size: int
    md5: str
    key: str
    game_id: str
    title: str          # display title (clean title + region/version disambiguator when present)
    clean_title: str
    region: str
    languages: str
    version: str
    genre: str
    fmt: str = "zip"

    @property
    def download_url(self) -> str:
        quoted = urllib.parse.quote(self.name, safe="")
        return f"https://archive.org/download/{self.item_id}/{quoted}"

    def to_dict(self) -> dict:
        return {
            "key": self.key,
            "game_id": self.game_id,
            "title": self.clean_title,
            "display_title": self.title,
            "region": self.region,
            "languages": self.languages,
            "version": self.version,
            "genre": self.genre,
            "size": self.size,
            "format": self.fmt,
            "file": self.name,
            "item_id": self.item_id,
            "source": "archive",
            "remote": True,
        }


def _make_disc(item_id: str, name: str, size: int, md5: str,
               index: TitleIndex, genres: dict[str, str]) -> ArchiveDisc:
    parsed = parse_redump_name(name)
    clean = parsed["title"]
    region = parsed["region"]
    languages = parsed["languages"]
    version = parsed["version"]
    gid = index.resolve(clean, region)
    genre = lookup_genre(genres, gid) if gid else ""
    key = "a_" + hashlib.sha256(f"{item_id}/{name}".encode("utf-8")).hexdigest()[:14]
    suffix_bits = [b for b in (region if region and region != "Other" else "", version) if b]
    display = f"{clean} ({', '.join(suffix_bits)})" if suffix_bits else clean
    return ArchiveDisc(
        item_id=item_id,
        name=name,
        size=size,
        md5=md5,
        key=key,
        game_id=gid,
        title=display,
        clean_title=clean,
        region=region,
        languages=languages,
        version=version,
        genre=genre,
    )


# -- Authentication ------------------------------------------------------------

def build_session(cfg: dict) -> requests.Session:
    """Create a requests.Session configured with Archive.org cookies and/or S3 keys."""
    sess = requests.Session()
    sess.headers["User-Agent"] = USER_AGENT
    user = cfg.get("logged_in_user", "")
    sig = cfg.get("logged_in_sig", "")
    if user and sig:
        sess.cookies.set("logged-in-user", user, domain=".archive.org")
        sess.cookies.set("logged-in-sig", sig, domain=".archive.org")
    access = cfg.get("s3_access", "")
    secret = cfg.get("s3_secret", "")
    if access and secret:
        sess.headers["Authorization"] = f"LOW {access}:{secret}"
    return sess


def login(store: Store, email: str, password: str,
          endpoint: str = "https://archive.org/services/xauthn/") -> str:
    """Authenticate with Archive.org via xauthn and save session credentials."""
    email = email.strip()
    if not email or not password:
        raise ArchiveAuthError("Enter both your Archive.org email and password.")

    try:
        r = requests.post(
            endpoint,
            params={"op": "login"},
            data={"email": email, "password": password},
            headers={"User-Agent": USER_AGENT},
            timeout=15,
        )
        data = r.json()
    except requests.RequestException as e:
        raise ArchiveAuthError(f"Could not reach Archive.org login service: {e}") from e
    except ValueError as e:
        raise ArchiveAuthError(f"Unexpected response from Archive.org (HTTP {r.status_code}).") from e

    if not data.get("success"):
        reason = (data.get("values") or {}).get("reason") or data.get("error") or "unknown_error"
        if reason == "account_not_found":
            raise ArchiveAuthError("Account not found. Check your email address and try again.")
        if reason == "account_bad_password":
            raise ArchiveAuthError("Incorrect password. Check your password and try again.")
        raise ArchiveAuthError(f"Archive.org login failed ({reason}).")

    vals = data.get("values") or {}
    cookies = vals.get("cookies") or {}
    s3 = vals.get("s3") or {}
    screenname = vals.get("screenname") or email
    store.set_archive_credentials(
        email=email,
        screenname=screenname,
        logged_in_user=cookies.get("logged-in-user", ""),
        logged_in_sig=cookies.get("logged-in-sig", ""),
        s3_access=s3.get("access", ""),
        s3_secret=s3.get("secret", ""),
    )
    return screenname


def apply_cookie_string(store: Store, cookie_str: str) -> str:
    """Parse a raw Cookie header or key=value pairs for logged-in-user and logged-in-sig."""
    user_m = re.search(r"logged-in-user=([^;\s]+)", cookie_str)
    sig_m = re.search(r"logged-in-sig=([^;\s]+)", cookie_str)
    if not user_m or not sig_m:
        raise ArchiveAuthError(
            "Could not find both 'logged-in-user' and 'logged-in-sig' in the provided cookie string."
        )
    user = user_m.group(1).strip()
    sig = sig_m.group(1).strip()
    screenname = urllib.parse.unquote(user)
    store.set_archive_credentials(
        email=store.archive_config().get("email", ""),
        screenname=screenname,
        logged_in_user=user,
        logged_in_sig=sig,
        s3_access="",
        s3_secret="",
    )
    return screenname


def verify_access(cfg: dict, sample: ArchiveDisc | None = None,
                  base_url: str = "https://archive.org/download") -> tuple[bool, str]:
    """Test whether Archive.org allows downloading from the Redump collection with current credentials."""
    sess = build_session(cfg)
    if sample is not None:
        test_url = f"{base_url.rstrip('/')}/{sample.item_id}/{urllib.parse.quote(sample.name, safe='')}"
    else:
        items = cfg.get("items") or DEFAULT_ARCHIVE_ITEMS
        item = items[0]
        test_url = f"{base_url.rstrip('/')}/{item}/" + urllib.parse.quote(
            "007 - Quantum of Solace (USA) (En,Fr).zip", safe=""
        )
    try:
        r = sess.get(test_url, headers={"Range": "bytes=0-63"}, stream=True, timeout=15, allow_redirects=True)
        ct = (r.headers.get("Content-Type") or "").lower()
        r.close()
        authed = bool(
            (cfg.get("logged_in_user") and cfg.get("logged_in_sig"))
            or (cfg.get("s3_access") and cfg.get("s3_secret"))
        )
        if r.status_code in (200, 206) and "text/html" not in ct:
            who = f" as {cfg.get('screenname') or cfg.get('email')}" if authed else " (public/anonymous)"
            return True, f"Download access verified{who}"
        if r.status_code in (401, 403) or "text/html" in ct:
            return False, "Login required by Archive.org (received login/permission page)"
        return False, f"Unexpected HTTP {r.status_code} ({ct})"
    except requests.RequestException as e:
        return False, f"Connection error: {e}"


# -- Catalog -------------------------------------------------------------------

def _fetch_item_files(item_id: str, sess: requests.Session,
                      metadata_base: str = "https://archive.org/metadata") -> list[dict]:
    url = f"{metadata_base.rstrip('/')}/{urllib.parse.quote(item_id, safe='')}"
    r = sess.get(url, timeout=30)
    r.raise_for_status()
    data = r.json()
    entries: list[dict] = []
    for f in data.get("files", []):
        name = f.get("name", "")
        if not name.lower().endswith(".zip"):
            continue
        try:
            size = int(f.get("size") or 0)
        except (ValueError, TypeError):
            size = 0
        entries.append({
            "item_id": item_id,
            "name": name,
            "size": size,
            "md5": f.get("md5", ""),
        })
    return entries


NON_RETAIL_RE = re.compile(
    r"\((?:[^)]*\b)?(?:demo|kiosk|beta|proto|prototype|sample|promo|preview|"
    r"trade\s+demo|not\s+for\s+resale|test\s+program|debug|alpha|prerelease|pre-release)\b[^)]*\)",
    re.IGNORECASE,
)
REISSUE_RE = re.compile(
    r"\b(?:selects|essentials|player'?s?\s+choice|bundle|re-?release|special\s+edition|limited\s+edition)\b",
    re.IGNORECASE,
)
REV_RE = re.compile(r"\brev\s*(\d+)\b", re.IGNORECASE)


def is_non_retail(name: str) -> bool:
    """True for demos, betas, prototypes, kiosks, samples, promos, and other non-retail dumps."""
    return bool(NON_RETAIL_RE.search(name))


def _version_rank(d: ArchiveDisc) -> tuple:
    """Higher tuple = better default release (latest revision, English, clean retail, more languages)."""
    rm = REV_RE.search(d.version or d.name)
    rev = int(rm.group(1)) if rm else 0
    langs = [p.strip().lower() for p in d.languages.split(",") if p.strip()]
    has_en = 1 if ("en" in langs or d.region.lower() in ("usa", "australia", "uk")) else 0
    clean_retail = 0 if REISSUE_RE.search(d.version or d.name) else 1
    return (rev, has_en, clean_retail, len(langs), d.size)


def variant_label(d: ArchiveDisc, is_default: bool = False) -> str:
    bits = []
    if d.version:
        bits.append(d.version)
    if d.languages:
        bits.append(d.languages)
    base = " · ".join(bits) if bits else "Standard release"
    if is_default:
        return f"{base} (Recommended)"
    return base


class ArchiveCatalog:
    """Thread-safe, disk-cached Archive.org Redump catalog with background refresh."""

    def __init__(
        self,
        store: Store,
        metadata_base: str = "https://archive.org/metadata",
        download_base: str = "https://archive.org/download",
    ):
        self.store = store
        self.metadata_base = metadata_base
        self.download_base = download_base
        self.cache_path = store.data / CATALOG_CACHE_FILE
        self._lock = threading.Lock()
        self._discs: list[ArchiveDisc] = []
        self._by_key: dict[str, ArchiveDisc] = {}
        self._groups: dict[str, list[ArchiveDisc]] = {}
        self._cached_items: list[str] = []
        self._updated: int = 0
        self._loading: bool = False
        self._error: str = ""
        self._refresh_done = threading.Event()
        self._refresh_done.set()
        self._load_disk_cache()

    def _build_discs(
        self, raw_entries: list[dict], hide_non_retail: bool = True
    ) -> tuple[list[ArchiveDisc], dict[str, ArchiveDisc], dict[str, list[ArchiveDisc]]]:
        index = _get_title_index()
        genres = discs._genres()
        all_retail: list[ArchiveDisc] = []
        for e in raw_entries:
            item_id, name = e.get("item_id"), e.get("name")
            if not item_id or not name:
                continue
            if hide_non_retail and is_non_retail(name):
                continue
            all_retail.append(
                _make_disc(item_id, name, int(e.get("size") or 0), e.get("md5", ""), index, genres)
            )
        # Group under the same GameTDB game ID (latest revision first); fall back to (region, title) when unknown.
        buckets: dict[str, list[ArchiveDisc]] = {}
        for d in all_retail:
            gkey = d.game_id.upper() if d.game_id else f"{d.region.lower()}:{_norm(d.clean_title)}"
            buckets.setdefault(gkey, []).append(d)

        by_key = {d.key: d for d in all_retail}
        groups: dict[str, list[ArchiveDisc]] = {}
        primary: list[ArchiveDisc] = []
        for bucket in buckets.values():
            bucket.sort(key=_version_rank, reverse=True)
            primary.append(bucket[0])
            for d in bucket:
                groups[d.key] = bucket

        primary.sort(key=lambda d: (d.clean_title.lower(), d.region.lower(), d.name.lower()))
        return primary, by_key, groups

    def _load_disk_cache(self) -> bool:
        if not self.cache_path.exists():
            return False
        try:
            raw = json.loads(self.cache_path.read_text(encoding="utf-8"))
            items = raw.get("items") or []
            entries = raw.get("entries") or []
            if not entries:
                return False
            hide_nr = bool(self.store.archive_config().get("hide_non_retail", True))
            primary, by_key, groups = self._build_discs(entries, hide_non_retail=hide_nr)
            with self._lock:
                self._discs = primary
                self._by_key = by_key
                self._groups = groups
                self._cached_items = list(items)
                self._updated = int(self.cache_path.stat().st_mtime)
            return True
        except (OSError, json.JSONDecodeError, TypeError, KeyError) as e:
            log.warning("Could not read Archive.org catalog cache: %s", e)
            return False

    def rebuild_from_cache(self) -> None:
        """Re-apply grouping / non-retail filtering immediately from the on-disk catalog cache."""
        self._load_disk_cache()

    def _is_stale(self, configured_items: list[str]) -> bool:
        if not self._discs or self._cached_items != configured_items:
            return True
        age_days = (time.time() - self._updated) / 86400
        return age_days > CATALOG_MAX_AGE_DAYS

    def refresh(self, force: bool = False) -> list[ArchiveDisc]:
        """Synchronously refresh the catalog from Archive.org and update cache."""
        cfg = self.store.archive_config()
        items = list(cfg.get("items") or DEFAULT_ARCHIVE_ITEMS)
        if not items:
            with self._lock:
                self._discs = []
                self._by_key = {}
                self._cached_items = []
                self._error = ""
            return []

        with self._lock:
            if not force and not self._is_stale(items):
                return list(self._discs)
            if self._loading:
                done_event = self._refresh_done
            else:
                self._loading = True
                self._error = ""
                self._refresh_done = threading.Event()
                done_event = None

        if done_event is not None:
            done_event.wait(timeout=60)
            with self._lock:
                return list(self._discs)

        try:
            sess = build_session(cfg)
            all_raw: list[dict] = []
            errors: list[str] = []
            with concurrent.futures.ThreadPoolExecutor(max_workers=min(6, len(items))) as pool:
                future_map = {
                    pool.submit(_fetch_item_files, item_id, sess, self.metadata_base): item_id
                    for item_id in items
                }
                for fut in concurrent.futures.as_completed(future_map):
                    item_id = future_map[fut]
                    try:
                        all_raw.extend(fut.result())
                    except Exception as e:
                        log.warning("Failed to fetch Archive.org metadata for %s: %s", item_id, e)
                        errors.append(f"{item_id}: {e}")

            if not all_raw and errors:
                err_msg = "Could not load Archive.org catalog: " + "; ".join(errors[:2])
                with self._lock:
                    self._error = err_msg
                raise ArchiveError(err_msg)

            hide_nr = bool(cfg.get("hide_non_retail", True))
            primary, by_key, groups = self._build_discs(all_raw, hide_non_retail=hide_nr)
            try:
                tmp = self.cache_path.with_suffix(".tmp")
                tmp.write_text(json.dumps({"items": items, "entries": all_raw}), encoding="utf-8")
                tmp.replace(self.cache_path)
            except OSError as e:
                log.warning("Could not write Archive.org catalog cache: %s", e)

            with self._lock:
                self._discs = primary
                self._by_key = by_key
                self._groups = groups
                self._cached_items = items
                self._updated = int(time.time())
                self._error = ("Some collections failed: " + "; ".join(errors[:2])) if errors else ""
            return primary
        finally:
            with self._lock:
                self._loading = False
                self._refresh_done.set()

    def trigger_refresh(self, force: bool = False) -> None:
        """Start a non-blocking background refresh if needed."""
        cfg = self.store.archive_config()
        if not cfg.get("enabled"):
            return
        items = list(cfg.get("items") or DEFAULT_ARCHIVE_ITEMS)
        with self._lock:
            if self._loading:
                return
            if not force and not self._is_stale(items):
                return

        def _bg() -> None:
            try:
                self.refresh(force=force)
            except ArchiveError:
                pass

        threading.Thread(target=_bg, name="archive-refresh", daemon=True).start()

    def discs(self, wait_if_empty: bool = False) -> tuple[list[ArchiveDisc], list[str]]:
        """Return enabled Archive.org discs filtered by configured regions."""
        cfg = self.store.archive_config()
        if not cfg.get("enabled"):
            return [], []

        items = list(cfg.get("items") or DEFAULT_ARCHIVE_ITEMS)
        need_refresh = False
        with self._lock:
            need_refresh = self._is_stale(items)
            empty = not self._discs or self._cached_items != items

        if need_refresh:
            if wait_if_empty and empty:
                try:
                    self.refresh(force=False)
                except ArchiveError as e:
                    return [], [str(e)]
            else:
                self.trigger_refresh(force=False)

        with self._lock:
            all_items = list(self._discs) if self._cached_items == items else []
            err = self._error

        regions = [r.lower() for r in (cfg.get("regions") or []) if r]
        if regions:
            all_items = [d for d in all_items if d.region.lower() in regions]
        return all_items, ([err] if err else [])

    def get(self, key: str) -> ArchiveDisc | None:
        with self._lock:
            return self._by_key.get(key)

    def variants(self, key: str) -> list[dict]:
        with self._lock:
            group = self._groups.get(key)
            if not group:
                d = self._by_key.get(key)
                group = [d] if d else []
        return [
            {
                **d.to_dict(),
                "label": variant_label(d, is_default=(i == 0)),
                "is_default": i == 0,
            }
            for i, d in enumerate(group)
        ]

    def available_regions(self) -> list[str]:
        with self._lock:
            seen = {d.region for d in self._discs if d.region}
        ordered = [r for r in REGION_TAGS if r in seen]
        ordered.extend(sorted(seen - set(ordered)))
        return ordered

    def available_genres(self) -> list[str]:
        seen: set[str] = set()
        with self._lock:
            for d in self._discs:
                for part in d.genre.split(","):
                    g = part.strip()
                    if g:
                        seen.add(g)
        return sorted(seen, key=str.lower)

    def search(self, query: str = "", region: str = "", genre: str = "",
               limit: int = 50, offset: int = 0) -> dict:
        all_items, _ = self.discs(wait_if_empty=False)
        words = query.lower().split()
        reg = region.strip().lower()
        gen = genre.strip().lower()
        filtered: list[ArchiveDisc] = []
        for d in all_items:
            if reg and reg != "all" and d.region.lower() != reg:
                continue
            if gen and gen != "all":
                parts = [p.strip().lower() for p in d.genre.split(",")]
                if gen not in parts and gen not in d.genre.lower():
                    continue
            if words:
                hay = f"{d.clean_title} {d.name} {d.game_id} {d.genre} {d.region} {d.languages}".lower()
                if not all(w in hay for w in words):
                    continue
            filtered.append(d)
        page = filtered[offset:offset + limit]
        with self._lock:
            items_out = [
                {**d.to_dict(), "variants": len(self._groups.get(d.key) or [d])}
                for d in page
            ]
        return {
            "total": len(filtered),
            "regions": self.available_regions(),
            "genres": self.available_genres(),
            "items": items_out,
        }

    def status(self) -> dict:
        pub = self.store.archive_public()
        with self._lock:
            count = len(self._discs)
            updated = self._updated
            loading = self._loading
            error = self._error
        pub.update({
            "count": count,
            "updated": updated,
            "loading": loading,
            "error": error,
            "available_regions": self.available_regions(),
        })
        return pub


# -- Download & Extract --------------------------------------------------------

def _check_cancel(cancel: threading.Event) -> None:
    if cancel.is_set():
        raise convert.Cancelled


def _fmt_speed(bps: float) -> str:
    if bps >= 1024 * 1024:
        return f"{bps / (1024 * 1024):.1f} MB/s"
    if bps >= 1024:
        return f"{bps / 1024:.0f} KB/s"
    return ""


def download_and_extract(
    disc: ArchiveDisc,
    cfg: dict,
    downloads_dir: Path,
    dest_prefix: str,
    progress: Callable[[str, float], None],
    cancel: threading.Event,
    download_base: str = "https://archive.org/download",
    cleanup_zip: bool = True,
) -> Path:
    """Download an ArchiveDisc .zip (resumable) and extract its disc image."""
    downloads_dir.mkdir(parents=True, exist_ok=True)
    safe_name = Path(disc.name).name
    zip_path = downloads_dir / safe_name
    part_path = downloads_dir / f"{safe_name}.part"

    free = shutil.disk_usage(downloads_dir).free
    if disc.size and free < int(disc.size * 1.2):
        raise ArchiveError(
            f"Not enough free space to download {disc.clean_title}: need at least "
            f"{disc.size * 1.2 / 1024**3:.1f} GB, only {free / 1024**3:.1f} GB available."
        )

    url = f"{download_base.rstrip('/')}/{disc.item_id}/{urllib.parse.quote(disc.name, safe='')}"
    speed_limit_bps = max(0, int(cfg.get("speed_limit_kbps") or 0)) * 1024
    if not zip_path.exists() or (disc.size and zip_path.stat().st_size != disc.size):
        ranges_path = part_path.with_name(part_path.name + ".ranges")
        use_parallel = (
            disc.size >= PARALLEL_MIN_SIZE
            and (ranges_path.exists() or not part_path.exists())
        )
        if use_parallel:
            used = _download_zip_parallel(
                url, disc.size, part_path, ranges_path, zip_path, cfg, progress, cancel,
                speed_limit_bps=speed_limit_bps,
            )
            if not used:
                _download_zip(url, disc.size, part_path, zip_path, cfg, progress, cancel,
                              speed_limit_bps=speed_limit_bps)
        else:
            _download_zip(url, disc.size, part_path, zip_path, cfg, progress, cancel,
                          speed_limit_bps=speed_limit_bps)

    try:
        extracted = _extract_disc_from_zip(zip_path, downloads_dir, dest_prefix, progress, cancel)
    except zipfile.BadZipFile as e:
        zip_path.unlink(missing_ok=True)
        raise ArchiveError(
            f"Downloaded archive {safe_name} is corrupted ({e}). Try again."
        ) from e

    if cleanup_zip:
        zip_path.unlink(missing_ok=True)

    return extracted


def _download_zip_parallel(
    url: str,
    expected_size: int,
    part_path: Path,
    ranges_path: Path,
    zip_path: Path,
    cfg: dict,
    progress: Callable[[str, float], None],
    cancel: threading.Event,
    connections: int = PARALLEL_CONNECTIONS,
    speed_limit_bps: int = 0,
) -> bool:
    """Download a large zip using multiple concurrent HTTP Range streams with resume support.

    Returns False if the server does not support byte ranges (caller falls back to single stream).
    """
    sess = build_session(cfg)
    try:
        probe = sess.get(url, headers={"Range": "bytes=0-0"}, stream=True, timeout=30, allow_redirects=True)
    except requests.RequestException as e:
        raise ArchiveError(f"Failed to connect to Archive.org: {e}") from e

    with probe:
        ct = (probe.headers.get("Content-Type") or "").lower()
        if probe.status_code in (401, 403) or "text/html" in ct:
            raise ArchiveAuthError(
                "Archive.org requires sign-in to download this game. "
                "Sign in with your Archive.org account on the WiiBeam page in Home Assistant."
            )
        if probe.status_code != 206:
            return False
        cr = probe.headers.get("Content-Range", "")
        if "/" in cr and cr.rsplit("/", 1)[1].isdigit():
            total = int(cr.rsplit("/", 1)[1])
        else:
            total = expected_size
        if total <= 0:
            return False

    # Load or initialize per-connection [cur, end] ranges.
    segments: list[list[int]] = []
    if ranges_path.exists() and part_path.exists():
        try:
            saved = json.loads(ranges_path.read_text(encoding="utf-8"))
            if saved.get("total") == total and isinstance(saved.get("segments"), list):
                segments = [[int(s[0]), int(s[1])] for s in saved["segments"]]
        except (OSError, json.JSONDecodeError, ValueError, TypeError, KeyError):
            segments = []

    if not segments:
        n = max(1, min(connections, total))
        step = total // n
        for i in range(n):
            start = i * step
            end = (total - 1) if i == n - 1 else (start + step - 1)
            segments.append([start, end])
        with part_path.open("wb") as f:
            f.truncate(total)
        ranges_path.write_text(json.dumps({"total": total, "segments": segments}), encoding="utf-8")

    # Track exact bytes already downloaded per segment relative to full span.
    rem_initial = sum(max(0, s[1] - s[0] + 1) for s in segments)
    done_bytes = total - rem_initial

    file_lock = threading.Lock()
    state_lock = threading.Lock()
    stop_event = threading.Event()
    errors: list[Exception] = []
    range_unsupported = threading.Event()
    last_save = [time.monotonic()]
    t0 = [time.monotonic()]
    bytes_since_t0 = [0]
    speed = [0.0]
    rate_start = [time.monotonic()]
    rate_bytes = [0]

    def _save_ranges() -> None:
        try:
            tmp = ranges_path.with_suffix(".tmp")
            tmp.write_text(json.dumps({"total": total, "segments": segments}), encoding="utf-8")
            tmp.replace(ranges_path)
        except OSError:
            pass

    def _worker(idx: int, fh) -> None:
        nonlocal done_bytes
        w_sess = build_session(cfg)
        try:
            with state_lock:
                cur, end = segments[idx]
            if cur > end:
                return
            for attempt in range(4):
                if cancel.is_set() or stop_event.is_set():
                    return
                try:
                    r = w_sess.get(
                        url,
                        headers={"Range": f"bytes={cur}-{end}"},
                        stream=True,
                        timeout=30,
                        allow_redirects=True,
                    )
                except requests.RequestException as e:
                    if attempt == 3:
                        raise ArchiveError(f"Failed to connect to Archive.org: {e}") from e
                    time.sleep(1.5 * (attempt + 1))
                    continue

                with r:
                    ct = (r.headers.get("Content-Type") or "").lower()
                    if r.status_code in (401, 403) or "text/html" in ct:
                        raise ArchiveAuthError(
                            "Archive.org requires sign-in to download this game. "
                            "Sign in with your Archive.org account on the WiiBeam page in Home Assistant."
                        )
                    if r.status_code == 200:
                        range_unsupported.set()
                        stop_event.set()
                        return
                    if r.status_code != 206:
                        if attempt == 3:
                            raise ArchiveError(f"Archive.org download failed (HTTP {r.status_code}).")
                        time.sleep(1.5 * (attempt + 1))
                        continue

                    try:
                        for chunk in r.iter_content(chunk_size=CHUNK_SIZE):
                            if cancel.is_set() or stop_event.is_set():
                                return
                            if not chunk:
                                continue
                            remaining = end - cur + 1
                            if remaining <= 0:
                                break
                            if len(chunk) > remaining:
                                chunk = chunk[:remaining]
                            with file_lock:
                                fh.seek(cur)
                                fh.write(chunk)
                            cur += len(chunk)
                            with state_lock:
                                segments[idx][0] = cur
                                done_bytes += len(chunk)
                                bytes_since_t0[0] += len(chunk)
                                rate_bytes[0] += len(chunk)
                                now = time.monotonic()
                                if speed_limit_bps > 0:
                                    expected_t = rate_bytes[0] / speed_limit_bps
                                    elapsed = now - rate_start[0]
                                    if expected_t > elapsed:
                                        sleep_s = min(1.0, expected_t - elapsed)
                                    else:
                                        sleep_s = 0.0
                                else:
                                    sleep_s = 0.0
                                dt = now - t0[0]
                                if dt >= 0.4:
                                    speed[0] = bytes_since_t0[0] / dt
                                    t0[0] = now
                                    bytes_since_t0[0] = 0
                                    sp = _fmt_speed(speed[0])
                                    pct = min(100, done_bytes * 100 // total)
                                    label = (
                                        f"Downloading ({pct}%"
                                        + (f" · {sp}" if sp else "")
                                        + ")"
                                    )
                                    progress(label, 0.20 * min(done_bytes, total) / total)
                                if now - last_save[0] >= 2.0:
                                    _save_ranges()
                                    last_save[0] = now
                            if sleep_s > 0:
                                time.sleep(sleep_s)
                            if cur > end:
                                return
                    except requests.RequestException:
                        if attempt == 3:
                            raise
                        time.sleep(1.5 * (attempt + 1))
                        continue
            if cur <= end and not cancel.is_set() and not stop_event.is_set():
                raise ArchiveError(f"Download ended early ({done_bytes:,} / {total:,} bytes). Try again to resume.")
        except Exception as e:
            with state_lock:
                errors.append(e)
            stop_event.set()
        finally:
            w_sess.close()

    with part_path.open("r+b") as fh:
        with concurrent.futures.ThreadPoolExecutor(max_workers=len(segments)) as pool:
            futs = [pool.submit(_worker, i, fh) for i in range(len(segments))]
            concurrent.futures.wait(futs)

    with state_lock:
        _save_ranges()

    if range_unsupported.is_set():
        ranges_path.unlink(missing_ok=True)
        part_path.unlink(missing_ok=True)
        return False

    if cancel.is_set():
        raise convert.Cancelled

    if errors:
        raise errors[0]

    rem = sum(max(0, s[1] - s[0] + 1) for s in segments)
    if rem > 0 or part_path.stat().st_size < total:
        raise ArchiveError(
            f"Download ended early ({total - rem:,} / {total:,} bytes). Try again to resume where it left off."
        )

    ranges_path.unlink(missing_ok=True)
    part_path.replace(zip_path)
    return True


def _download_zip(
    url: str,
    expected_size: int,
    part_path: Path,
    zip_path: Path,
    cfg: dict,
    progress: Callable[[str, float], None],
    cancel: threading.Event,
    speed_limit_bps: int = 0,
) -> None:
    sess = build_session(cfg)
    resume_pos = part_path.stat().st_size if part_path.exists() else 0
    if expected_size and resume_pos > expected_size:
        part_path.unlink(missing_ok=True)
        resume_pos = 0

    headers = {"Range": f"bytes={resume_pos}-"} if resume_pos > 0 else {}
    try:
        r = sess.get(url, headers=headers, stream=True, timeout=30, allow_redirects=True)
    except requests.RequestException as e:
        raise ArchiveError(f"Failed to connect to Archive.org: {e}") from e

    if r.status_code == 416:
        r.close()
        part_path.unlink(missing_ok=True)
        resume_pos = 0
        try:
            r = sess.get(url, stream=True, timeout=30, allow_redirects=True)
        except requests.RequestException as e:
            raise ArchiveError(f"Failed to connect to Archive.org: {e}") from e

    with r:
        ct = (r.headers.get("Content-Type") or "").lower()
        if r.status_code in (401, 403) or "text/html" in ct:
            raise ArchiveAuthError(
                "Archive.org requires sign-in to download this game. "
                "Sign in with your Archive.org account on the WiiBeam page in Home Assistant."
            )
        if r.status_code not in (200, 206):
            raise ArchiveError(f"Archive.org download failed (HTTP {r.status_code}).")

        if r.status_code == 200 and resume_pos > 0:
            resume_pos = 0

        content_len = int(r.headers.get("Content-Length") or 0)
        total = (resume_pos + content_len) if content_len else expected_size
        done = resume_pos
        mode = "ab" if resume_pos > 0 else "wb"

        t0 = time.monotonic()
        rate_start = t0
        rate_bytes = 0
        bytes_since_t0 = 0
        speed = 0.0

        with part_path.open(mode) as f:
            for chunk in r.iter_content(chunk_size=CHUNK_SIZE):
                _check_cancel(cancel)
                if not chunk:
                    continue
                f.write(chunk)
                done += len(chunk)
                bytes_since_t0 += len(chunk)
                rate_bytes += len(chunk)
                now = time.monotonic()
                if speed_limit_bps > 0:
                    expected_t = rate_bytes / speed_limit_bps
                    elapsed = now - rate_start
                    if expected_t > elapsed:
                        time.sleep(min(1.0, expected_t - elapsed))
                        now = time.monotonic()
                dt = now - t0
                if dt >= 0.4:
                    speed = bytes_since_t0 / dt
                    t0 = now
                    bytes_since_t0 = 0
                sp = _fmt_speed(speed)
                if total:
                    pct = min(100, done * 100 // total)
                    label = f"Downloading ({pct}%" + (f" · {sp}" if sp else "") + ")"
                    progress(label, 0.20 * min(done, total) / total)
                else:
                    label = f"Downloading ({done // (1024 * 1024)} MB" + (f" · {sp}" if sp else "") + ")"
                    progress(label, 0.05)

    if total and part_path.stat().st_size < total:
        raise ArchiveError(
            f"Download ended early ({part_path.stat().st_size:,} / {total:,} bytes). "
            "Try again to resume where it left off."
        )
    part_path.replace(zip_path)


def _extract_disc_from_zip(
    zip_path: Path,
    dest_dir: Path,
    dest_prefix: str,
    progress: Callable[[str, float], None],
    cancel: threading.Event,
) -> Path:
    with zipfile.ZipFile(zip_path, "r") as zf:
        members = [
            info for info in zf.infolist()
            if not info.is_dir() and Path(info.filename).suffix.lower() in discs.EXTENSIONS
        ]
        if not members:
            all_names = [i.filename for i in zf.infolist() if not i.is_dir()]
            raise ArchiveError(
                f"No supported disc image ({', '.join(sorted(discs.EXTENSIONS))}) found inside {zip_path.name} "
                f"(found: {', '.join(all_names[:5])})"
            )
        target_info = members[0]
        ext = Path(target_info.filename).suffix.lower()
        out_path = dest_dir / f"{dest_prefix}{ext}"
        part_out = dest_dir / f"{dest_prefix}{ext}.part"
        part_out.unlink(missing_ok=True)

        total = target_info.file_size
        done = 0
        try:
            with zf.open(target_info, "r") as src, part_out.open("wb") as dst:
                while True:
                    _check_cancel(cancel)
                    buf = src.read(CHUNK_SIZE)
                    if not buf:
                        break
                    dst.write(buf)
                    done += len(buf)
                    if total:
                        pct = min(100, done * 100 // total)
                        progress(f"Extracting disc image ({pct}%)", 0.20 + 0.05 * min(done, total) / total)
                    else:
                        progress("Extracting disc image", 0.22)
        except BaseException:
            part_out.unlink(missing_ok=True)
            raise

    part_out.replace(out_path)
    return out_path
