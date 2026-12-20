"""Write a Wii disc image as the encrypted hif_*.nfs files Wii U Virtual Console reads.

Layout: a 0x200 byte "EGGS" header listing which 0x8000 byte disc sectors are present, then those
sectors. Partition data is stored with the Wii disc encryption removed, then every sector is encrypted
with the base title's htk.bin key. The output is cut into 250 MiB files.
"""
from __future__ import annotations

import hashlib
import struct
from pathlib import Path
from typing import Callable

from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes

SECTOR = 0x8000
PART_SIZE = 0xFA00000
PARTITION_HEADER = 0x20000
ZERO_IV = bytes(16)
FIRST_IV = 0x1F00       # counter IV of the first partition sector


class NfsError(Exception):
    pass


def _cbc(key: bytes, iv: bytes, data: bytes, encrypt: bool) -> bytes:
    cipher = Cipher(algorithms.AES(key), modes.CBC(iv))
    ctx = cipher.encryptor() if encrypt else cipher.decryptor()
    return ctx.update(data) + ctx.finalize()


def _read(f, offset: int, size: int) -> bytes:
    f.seek(offset)
    data = f.read(size)
    if len(data) != size:
        raise NfsError("The disc image ends too early; the dump may be damaged.")
    return data


def find_data_partition(f) -> int:
    table = struct.unpack(">8I", _read(f, 0x40000, 0x20))
    offsets = []
    for count, offset in zip(table[::2], table[1::2]):
        if count > 64:
            raise NfsError("The disc partition table is invalid.")
        for i in range(count):
            part, kind = struct.unpack(">II", _read(f, offset * 4 + i * 8, 8))
            if kind == 0:
                offsets.append(part * 4)
    if not offsets:
        raise NfsError("The disc has no game partition.")
    return min(offsets)


class _Splitter:
    """Writes one stream into hif_000000.nfs, hif_000001.nfs, ..."""

    def __init__(self, folder: Path):
        self.folder, self.index, self.room, self.file = folder, 0, 0, None

    def write(self, data: bytes) -> None:
        view = memoryview(data)
        while view:
            if not self.room:
                self.close()
                self.file = (self.folder / f"hif_{self.index:06d}.nfs").open("wb")
                self.index += 1
                self.room = PART_SIZE
            n = min(self.room, len(view))
            self.file.write(view[:n])
            view, self.room = view[n:], self.room - n

    def close(self) -> None:
        if self.file:
            self.file.close()
            self.file = None


def convert(iso: Path, out_dir: Path, htk_key: bytes, wii_common_key: bytes,
            progress: Callable[[int, int], None] = lambda done, total: None) -> None:
    if len(htk_key) != 16 or len(wii_common_key) != 16:
        raise NfsError("Encryption keys must be 16 bytes.")
    with iso.open("rb") as f:
        start = find_data_partition(f)
        head = _read(f, start, PARTITION_HEADER)
        data_offset, data_size = (v * 4 for v in struct.unpack_from(">II", head, 0x2B8))
        if start % SECTOR or data_offset != PARTITION_HEADER or data_size % SECTOR or not data_size:
            raise NfsError("The game partition has an unsupported layout.")
        title_key = _cbc(wii_common_key, head[0x1DC:0x1E4] + bytes(8), head[0x1BF:0x1CF], False)

        ranges = ((0, 1), (8, 2), (start // SECTOR, (PARTITION_HEADER + data_size) // SECTOR))
        header = struct.pack(">4s4I", b"EGGS", 0x00011011, 0, 0, len(ranges))
        header += b"".join(struct.pack(">II", *r) for r in ranges)
        out = _Splitter(out_dir)
        try:
            out.write(header.ljust(0x1FC, b"\xff") + b"SGGE")
            for first, count in ranges[:2]:
                for s in range(first, first + count):
                    out.write(_cbc(htk_key, ZERO_IV, _read(f, s * SECTOR, SECTOR), True))

            counter = FIRST_IV
            for i in range(0, PARTITION_HEADER, SECTOR):
                out.write(_cbc(htk_key, counter.to_bytes(16, "big"), head[i:i + SECTOR], True))
                counter += 1
            f.seek(start + PARTITION_HEADER)
            total = data_size // SECTOR
            for n in range(total):
                raw = f.read(SECTOR)
                if len(raw) != SECTOR:
                    raise NfsError("The disc image ends too early; the dump may be damaged.")
                plain = (_cbc(title_key, ZERO_IV, raw[:0x400], False)
                         + _cbc(title_key, raw[0x3D0:0x3E0], raw[0x400:], False))
                # Sectors carry SHA-1 hashes of their own data, so a wrong key shows up here. Only the first one
                # is checked because rebuilt discs leave unused sectors blank.
                if n == 0 and hashlib.sha1(plain[0x400:0x800]).digest() != plain[:20]:
                    raise NfsError("The disc could not be decrypted; the dump may be damaged.")
                out.write(_cbc(htk_key, counter.to_bytes(16, "big"), plain, True))
                counter += 1
                if n % 512 == 0:
                    progress(n, total)
            progress(total, total)
        finally:
            out.close()
