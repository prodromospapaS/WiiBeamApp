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
    def __init__(self, data: Path, share: Path):
        self.data, self.share = data, share
        self.games = share / "games"
        self.base = data / "base"
        self.work = data / "work"
        self.packages = data / "packages"
        self._base_new = data / "base_incoming"
        for p in (self.games, self.work, self.packages):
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
        missing = [f for f in BASE_REQUIRED if not (self._base_new / f).is_file()]
        if not list((self._base_new / "code").glob("*.rpx")):
            missing.append("code/*.rpx")
        if missing:
            raise StoreError("The base title is incomplete: " + ", ".join(missing))
        if (self._base_new / "code/htk.bin").stat().st_size != 16:
            raise StoreError("code/htk.bin is not a 16 byte key.")
        (self._base_new / "content").mkdir(exist_ok=True)
        shutil.rmtree(self.base, ignore_errors=True)
        self._base_new.rename(self.base)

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
