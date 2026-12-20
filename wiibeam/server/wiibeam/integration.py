"""Installs the bundled Home Assistant integration that carries the console API over HA's own address."""
from __future__ import annotations

import json
import shutil
from pathlib import Path

from .store import StoreError


class Integration:
    def __init__(self, bundled: Path, ha_config: Path):
        self.bundled, self.config = bundled, ha_config
        self.target = ha_config / "custom_components/wiibeam"

    @staticmethod
    def _version(folder: Path) -> str | None:
        try:
            return json.loads((folder / "manifest.json").read_text("utf-8"))["version"]
        except (OSError, ValueError, KeyError):
            return None

    def installed(self) -> bool:
        return self._version(self.target) is not None

    def current(self) -> bool:
        return self.installed() and self._version(self.target) == self._version(self.bundled)

    def install(self) -> None:
        if not self.config.is_dir():
            raise StoreError("The Home Assistant configuration folder is not available.")
        self.target.parent.mkdir(exist_ok=True)
        shutil.copytree(self.bundled, self.target, dirs_exist_ok=True,
                        ignore=shutil.ignore_patterns("__pycache__"))
