"""Patches for the base title's fw.img: accept rebuilt discs and choose how the GamePad behaves."""
from __future__ import annotations

# id -> label. Real Wii Remotes keep working in every mode.
MODES = {
    "gamepad_cc": "GamePad as Classic Controller",
    "gamepad_cc_lr": "GamePad as Classic Controller, L/R on ZL/ZR",
    "gamepad_wiimote": "GamePad as Wii Remote (upright)",
    "gamepad_wiimote_horizontal": "GamePad as Wii Remote (sideways)",
    "force_cc": "Force Classic Controller",
    "wiimotes_only": "Real Wii Remotes only",
}
DEFAULT_MODE = "gamepad_cc"

_H = bytes.fromhex
_LR = (("400546A9", "26804006"), ("1C054035", "25404005"), ("237F1C02", "46B123204003"),
       ("46534218", "23104003"), ("1C058022", "254080224005"))
_CC_CHECK = _H("789321102B02D1B7")


class FirmwareError(Exception):
    pass


def _replace(fw: bytearray, pattern: bytes, edits: dict[int, bytes]) -> int:
    count, at = 0, fw.find(pattern)
    while at >= 0:
        for offset, value in edits.items():
            fw[at + offset:at + offset + len(value)] = value
        count += 1
        at = fw.find(pattern, at + 1)
    return count


def _require(count: int, what: str) -> None:
    if not count:
        raise FirmwareError(f"This base title's fw.img does not support '{what}'. Use a different base title.")


def is_compatible(data: bytes) -> bool:
    """True if fw.img contains either unpatched or already-patched 'rebuilt discs' signatures."""
    return any(
        _H(pat) in data
        for pat in ("200723A2", "20074B0B", "200023A2", "20004B0B")
    )


def patch(data: bytes, mode: str) -> bytes:
    if mode not in MODES:
        raise FirmwareError(f"Unknown controller mode: {mode}")
    fw = bytearray(data)
    size = len(fw)
    unpatched = _replace(fw, _H("200723A2"), {1: b"\0"}) + _replace(fw, _H("20074B0B"), {1: b"\0"})
    already_patched = (fw.find(_H("200023A2")) >= 0) or (fw.find(_H("20004B0B")) >= 0)
    _require(unpatched + (1 if already_patched else 0), "rebuilt discs")
    if mode == "gamepad_cc_lr":
        hits = sum(_replace(fw, _H(a), {0: _H(b)}) for a, b in _LR)
        if not hits and not already_patched:
            _require(0, MODES[mode])
    elif mode.startswith("gamepad_wiimote"):
        hits = _replace(fw, _H("16131C02409A1C13"), {0: _H("2300")})
        if not hits and not already_patched:
            _require(0, MODES[mode])
        if mode == "gamepad_wiimote_horizontal":
            _replace(fw, _H("4A714213D0D29B00"), {
                0x07: b"\x02", 0x0F: b"\x03", 0x1D: b"\x01", 0x2B: b"\x00",
                0x65: b"\x07", 0x75: b"\x06", 0x85: b"\x04", 0x95: b"\x05"})
    elif mode in ("force_cc", "wiimotes_only"):
        hits = _replace(fw, _CC_CHECK, {6: _H("46C0" if mode == "force_cc" else "E0B7")})
        if not hits and not already_patched:
            _require(0, MODES[mode])
    assert len(fw) == size
    return bytes(fw)
