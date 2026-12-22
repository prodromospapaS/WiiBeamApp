"""Everything the server keeps on disk: paired consoles, keys, base title and settings."""
from __future__ import annotations

import hashlib
import hmac
import json
import os
import secrets
import shutil
import threading
import time
import zipfile
from pathlib import Path, PurePosixPath

CODE_ALPHABET = "ABCDEFGHJKMNPQRSTUVWXYZ23456789"
CODE_SECONDS = 600
CODE_ATTEMPTS = 5
BASE_FOLDERS = ("code", "content", "meta")
BASE_REQUIRED = ("code/app.xml", "code/cos.xml", "code/fw.img", "code/fw.tmd", "code/htk.bin", "meta/meta.xml")
# SHA-256 of each key, so a bad upload is refused without the server shipping the keys themselves.
KEY_HASHES = {
    "wii_common": "de38aeab4fe0c36d828a47e6fd315100e7ce234d3b00aa25e6ad6f5ff2824af8",
    "wiiu_common": "3b4011e584ae694f59f49df13aa5f471a4230ff7c2c7078361b7d624b8eeaa9b",
}
DEFAULT_ARCHIVE_ITEMS = [
    "Wii-Redump-2024-Individual-Games-Part1",
    "Wii-Redump-2024-Individual-Games-Part2",
    "Wii-Redump-2024-Individual-Games-Part3",
    "Wii-Redump-2024-Individual-Games-Part4",
    "Wii-Redump-2024-Individual-Games-Part5",
    "Wii-Redump-2024-Individual-Games-Part6",
]


class StoreError(Exception):
    pass


def write_json(path: Path, value) -> None:
    tmp = path.with_suffix(".tmp")
    with open(tmp, "w", encoding="utf-8", opener=lambda p, f: os.open(p, f, 0o600)) as f:
        json.dump(value, f, indent=1)
    tmp.replace(path)


def read_json(path: Path, default):
    try:
        return json.loads(path.read_text("utf-8"))
    except FileNotFoundError:
        return default


def _digest(token: str) -> str:
    return hashlib.sha256(token.encode()).hexdigest()


class Store:
    def __init__(self, data: Path, share: Path, archive_default_enabled: bool = False):
        self.data, self.share = data, share
        self.games = share / "games"
        self.base = data / "base"
        self.work = data / "work"
        self.downloads = data / "downloads"
        self.packages = data / "packages"
        self._base_new = data / "base_incoming"
        self._archive_default_enabled = archive_default_enabled
        for p in (self.games, self.work, self.downloads, self.packages):
            p.mkdir(parents=True, exist_ok=True)
        self._lock = threading.Lock()
        self._consoles: dict[str, dict] = read_json(data / "consoles.json", {})
        self._code: tuple[str, float] | None = None
        self._attempts = 0

    # -- pairing ---------------------------------------------------------------
    def new_code(self) -> dict:
        with self._lock:
            code = "".join(secrets.choice(CODE_ALPHABET) for _ in range(8))
            self._code, self._attempts = (code, time.time() + CODE_SECONDS), 0
            return {"code": code, "seconds": CODE_SECONDS}

    def pair(self, code: str, name: str) -> str:
        with self._lock:
            if not self._code or time.time() > self._code[1]:
                self._code = None
                raise StoreError("No pairing code is active. Create a new one in Home Assistant.")
            if not hmac.compare_digest(self._code[0].encode(), code.strip().upper().encode()):
                self._attempts += 1
                if self._attempts >= CODE_ATTEMPTS:
                    self._code = None
                raise StoreError("That pairing code is not correct.")
            self._code = None
            token = secrets.token_urlsafe(32)
            self._consoles[secrets.token_hex(4)] = {
                "name": name.strip()[:40] or "Wii U", "token": _digest(token), "paired": int(time.time()), "seen": 0}
            self._save_consoles()
            return token

    def authenticate(self, token: str) -> str | None:
        digest = _digest(token)
        with self._lock:
            for cid, c in self._consoles.items():
                if hmac.compare_digest(c["token"], digest):
                    if time.time() - c["seen"] > 60:
                        c["seen"] = int(time.time())
                        self._save_consoles()
                    return cid
        return None

    def consoles(self) -> list[dict]:
        with self._lock:
            return [{"id": k, "name": v["name"], "paired": v["paired"], "seen": v["seen"]}
                    for k, v in self._consoles.items()]

    def remove_console(self, cid: str) -> None:
        with self._lock:
            if self._consoles.pop(cid, None):
                self._save_consoles()

    def _save_consoles(self) -> None:
        write_json(self.data / "consoles.json", self._consoles)

    # -- keys ------------------------------------------------------------------
    def set_keys(self, keys: dict[str, str]) -> None:
        for name, digest in KEY_HASHES.items():
            try:
                raw = bytes.fromhex(keys.get(name, ""))
            except (ValueError, TypeError):
                raw = b""
            if hashlib.sha256(raw).hexdigest() != digest:
                raise StoreError(f"The {name.replace('_', ' ')} key is missing or wrong.")
        write_json(self.data / "keys.json", {k: keys[k].lower() for k in KEY_HASHES})

    def keys(self) -> dict[str, str] | None:
        return read_json(self.data / "keys.json", None)

    # -- base title ------------------------------------------------------------
    def base_begin(self) -> None:
        shutil.rmtree(self._base_new, ignore_errors=True)
        self._base_new.mkdir()

    def base_target(self, name: str) -> Path:
        """Map 'code/app.xml' to its upload path, refusing anything outside the three title folders."""
        parts = PurePosixPath(name).parts
        if (len(parts) < 2 or parts[0] not in BASE_FOLDERS or any(p in ("..", "/") for p in parts)
                or "\\" in name or "\0" in name or name.lower().endswith(".nfs")):
            raise StoreError("This file does not belong in a base title.")
        if not self._base_new.is_dir():
            raise StoreError("Start the base title upload first.")
        target = self._base_new.joinpath(*parts)
        target.parent.mkdir(parents=True, exist_ok=True)
        return target

    def base_finish(self) -> None:
        from . import firmware
        missing = [f for f in BASE_REQUIRED if not (self._base_new / f).is_file()]
        if not list((self._base_new / "code").glob("*.rpx")):
            missing.append("code/*.rpx")
        if missing:
            raise StoreError("The base title is incomplete: " + ", ".join(missing))
        if (self._base_new / "code/htk.bin").stat().st_size != 16:
            raise StoreError("code/htk.bin is not a 16 byte key.")
        fw_bytes = (self._base_new / "code/fw.img").read_bytes()
        if not firmware.is_compatible(fw_bytes):
            raise StoreError(
                "This base title's fw.img is not compatible with WiiBeam. "
                "Pick a different Wii Virtual Console title (or upload a compatible base .zip)."
            )
        (self._base_new / "content").mkdir(exist_ok=True)
        shutil.rmtree(self.base, ignore_errors=True)
        self._base_new.rename(self.base)

    def base_import_zip(self, zip_path: Path) -> None:
        """Extract code/content/meta from a user-supplied base title .zip safely."""
        self.base_begin()
        try:
            with zipfile.ZipFile(zip_path, "r") as zf:
                for info in zf.infolist():
                    if info.is_dir():
                        continue
                    parts = PurePosixPath(info.filename.replace("\\", "/")).parts
                    # Allow an optional single wrapper folder (e.g. BaseTitle/code/fw.img).
                    idx = next((i for i, p in enumerate(parts) if p in BASE_FOLDERS), -1)
                    if idx < 0:
                        continue
                    rel = "/".join(parts[idx:])
                    if rel.lower().endswith(".nfs"):
                        continue
                    target = self.base_target(rel)
                    with zf.open(info, "r") as src, target.open("wb") as dst:
                        shutil.copyfileobj(src, dst)
        except zipfile.BadZipFile as e:
            raise StoreError(f"The base title archive is not a valid ZIP file ({e}).") from e
        self.base_finish()

    def base_import(self) -> None:
        """Use a base title the user copied to share/wiibeam/base instead of sending it from the console."""
        source = self.share / "base"
        if not source.is_dir():
            raise StoreError("Copy the base title's code, content and meta folders to share/wiibeam/base first.")
        self.base_begin()
        for folder in BASE_FOLDERS:
            if (source / folder).is_dir():
                shutil.copytree(source / folder, self._base_new / folder, ignore=shutil.ignore_patterns("*.nfs"))
        self.base_finish()

    def base_ready(self) -> bool:
        return all((self.base / f).is_file() for f in BASE_REQUIRED)

    # -- remote library --------------------------------------------------------
    def remote_library(self) -> str:
        return str(read_json(self.data / "sources.json", {}).get("remote_library", ""))

    def set_remote_library(self, url: str) -> None:
        cleaned = url.strip()
        if cleaned and not (cleaned.startswith("http://") or cleaned.startswith("https://")):
            raise StoreError("Remote library URL must start with http:// or https://")
        write_json(self.data / "sources.json", {"remote_library": cleaned})
        (self.data / "remote_cache.json").unlink(missing_ok=True)

    # -- archive.org Redump source ---------------------------------------------
    def archive_config(self) -> dict:
        raw = read_json(self.data / "archive.json", None)
        defaults = {
            "enabled": self._archive_default_enabled,
            "items": list(DEFAULT_ARCHIVE_ITEMS),
            "regions": [],
            "auto_delete_days": 0,
            "speed_limit_kbps": 0,
            "notify_enabled": True,
            "hide_non_retail": True,
            "email": "",
            "screenname": "",
            "logged_in_user": "",
            "logged_in_sig": "",
            "s3_access": "",
            "s3_secret": "",
        }
        if not isinstance(raw, dict):
            return defaults
        out = {**defaults, **raw}
        if not isinstance(out["items"], list) or not out["items"]:
            out["items"] = list(DEFAULT_ARCHIVE_ITEMS)
        if not isinstance(out["regions"], list):
            out["regions"] = []
        return out

    def _save_archive_config(self, cfg: dict) -> None:
        write_json(self.data / "archive.json", cfg)

    def set_archive_settings(
        self,
        enabled: bool | None = None,
        items: list[str] | None = None,
        regions: list[str] | None = None,
        auto_delete_days: int | None = None,
        speed_limit_kbps: int | None = None,
        notify_enabled: bool | None = None,
        hide_non_retail: bool | None = None,
    ) -> dict:
        with self._lock:
            cfg = self.archive_config()
            if enabled is not None:
                cfg["enabled"] = bool(enabled)
            if items is not None:
                cleaned = [s.strip() for s in items if isinstance(s, str) and s.strip()]
                if not cleaned:
                    cleaned = list(DEFAULT_ARCHIVE_ITEMS)
                for item in cleaned:
                    if "/" in item or "\\" in item or ".." in item or any(c.isspace() for c in item):
                        raise StoreError(f"Invalid Archive.org item ID: {item}")
                cfg["items"] = cleaned
            if regions is not None:
                cfg["regions"] = [r.strip() for r in regions if isinstance(r, str) and r.strip()]
            if auto_delete_days is not None:
                cfg["auto_delete_days"] = max(0, min(365, int(auto_delete_days)))
            if speed_limit_kbps is not None:
                cfg["speed_limit_kbps"] = max(0, min(100_000, int(speed_limit_kbps)))
            if notify_enabled is not None:
                cfg["notify_enabled"] = bool(notify_enabled)
            if hide_non_retail is not None:
                cfg["hide_non_retail"] = bool(hide_non_retail)
            self._save_archive_config(cfg)
            return cfg

    def set_archive_credentials(
        self,
        email: str,
        screenname: str,
        logged_in_user: str,
        logged_in_sig: str,
        s3_access: str = "",
        s3_secret: str = "",
    ) -> None:
        with self._lock:
            cfg = self.archive_config()
            cfg["email"] = email.strip()
            cfg["screenname"] = screenname.strip()
            cfg["logged_in_user"] = logged_in_user.strip()
            cfg["logged_in_sig"] = logged_in_sig.strip()
            cfg["s3_access"] = s3_access.strip()
            cfg["s3_secret"] = s3_secret.strip()
            self._save_archive_config(cfg)

    def clear_archive_credentials(self) -> None:
        self.set_archive_credentials("", "", "", "", "", "")

    def archive_public(self) -> dict:
        cfg = self.archive_config()
        authed = bool(
            (cfg.get("logged_in_user") and cfg.get("logged_in_sig"))
            or (cfg.get("s3_access") and cfg.get("s3_secret"))
        )
        return {
            "enabled": bool(cfg.get("enabled")),
            "items": list(cfg.get("items") or DEFAULT_ARCHIVE_ITEMS),
            "regions": list(cfg.get("regions") or []),
            "auto_delete_days": int(cfg.get("auto_delete_days") or 0),
            "speed_limit_kbps": int(cfg.get("speed_limit_kbps") or 0),
            "notify_enabled": bool(cfg.get("notify_enabled", True)),
            "hide_non_retail": bool(cfg.get("hide_non_retail", True)),
            "authenticated": authed,
            "account": (cfg.get("screenname") or cfg.get("email") or "") if authed else "",
        }
