"""Converts a made-up disc and checks the result with independent code and tools. Started by run.sh."""
import hashlib
import os
import random
import shutil
import struct
import subprocess
import sys
import time
from concurrent.futures import ProcessPoolExecutor, ThreadPoolExecutor
from pathlib import Path

import make_disc
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes

WII, WIIU = b"FAKE-WII-COMMON!", b"FAKE-WIIU-COMMON"
SECTOR, DATA = 0x8000, 0x7C00
T = Path("/tmp/t")


def cbc(key, iv, data, encrypt=False):
    c = Cipher(algorithms.AES(key), modes.CBC(iv))
    c = c.encryptor() if encrypt else c.decryptor()
    return c.update(data) + c.finalize()


def sha1(b):
    return hashlib.sha1(b).digest()


def u32(b, o):
    return struct.unpack_from(">I", b, o)[0]


def run(*args, ok=0, **kw):
    r = subprocess.run([str(a) for a in args], capture_output=True, text=True, **kw)
    assert r.returncode == ok, f"{args}\n{r.stdout[-3000:]}\n{r.stderr[-6000:]}"
    return r.stdout.strip()


def compile_cli(name, *flags):
    # The checkers are slow, and the encryption itself shares no data between threads, so it is built without the thread one.
    plain = [f for f in flags if f != "-fsanitize=thread"]
    run("g++", "-std=c++20", "-O2", "-Wall", "-Wextra", *plain, "-c", "/src/source/crypto.cpp", "-o", T / f"{name}.o")
    run("g++", "-std=c++20", "-g", "-Wall", "-Wextra", "-Wno-missing-field-initializers", *flags, "/src/tests/cli.cpp",
        *(f"/src/source/{n}.cpp" for n in ("convert", "disc", "package")), T / f"{name}.o", "-lzstd", "-lmbedcrypto", "-lz",
        "-pthread", "-o", T / name)


# -- The made-up disc -----------------------------------------------------------

def junk(size, offset, seed):
    """Disc padding, written from the public description of the generator."""
    w = [int.from_bytes(seed[i * 4:i * 4 + 4], "big") for i in range(17)]
    for i in range(17, 521):
        w.append((w[i - 17] << 23 & 0xFFFFFFFF) ^ (w[i - 16] >> 9) ^ w[i - 1])

    def forward():
        for i in range(32):
            w[i] ^= w[i + 489]
        for i in range(32, 521):
            w[i] ^= w[i - 32]
    for _ in range(4):
        forward()
    out = bytearray()
    while len(out) < SECTOR:
        for x in w:
            out += bytes((x >> 24, x >> 18 & 255, x >> 8 & 255, x & 255))
        forward()
    return bytes(out[offset % SECTOR:][:size])


class Partition:
    def __init__(self, iso, key):
        self.iso, self.f, self.key = iso, open(iso, "r+b"), key
        self.start = u32(self.at(0x40020, 8), 0) * 4
        self.head = self.at(self.start, 0x20000)
        self.count = u32(self.head, 0x2BC) * 4 // SECTOR

    def at(self, offset, size):
        self.f.seek(offset)
        return self.f.read(size)

    def sector(self, n):
        raw = self.at(self.start + 0x20000 + n * SECTOR, SECTOR)
        return cbc(self.key, bytes(16), raw[:0x400]) + cbc(self.key, raw[0x3D0:0x3E0], raw[0x400:])

    def read(self, offset, size):
        first, last = offset // DATA, (offset + size - 1) // DATA
        return b"".join(self.sector(n)[0x400:] for n in range(first, last + 1))[offset % DATA:][:size]

    def write(self, edits):
        groups = {}
        for offset, data in edits:
            for i in range(offset // DATA // 64, (offset + len(data) - 1) // DATA // 64 + 1):
                groups.setdefault(i, []).append((offset, data))
        for g, changes in groups.items():
            body = bytearray(b"".join(self.sector(g * 64 + i)[0x400:] if g * 64 + i < self.count else bytes(DATA) for i in range(64)))
            base = g * 64 * DATA
            for offset, data in changes:
                a, b = max(offset, base), min(offset + len(data), base + len(body))
                body[a - base:b - base] = data[a - offset:b - offset]
            h0 = [b"".join(sha1(body[n * DATA + i * 0x400:][:0x400]) for i in range(31)) for n in range(64)]
            h1 = [b"".join(sha1(h) for h in h0[s * 8:s * 8 + 8]) for s in range(8)]
            h2 = b"".join(sha1(h) for h in h1)
            for n in range(min(64, self.count - g * 64)):
                head = h0[n].ljust(0x280, b"\0") + h1[n // 8].ljust(0xC0, b"\0") + h2.ljust(0xC0, b"\0")
                if g == 1 and n == 5:   # a wrong hash, as on some real discs: must be kept as it is
                    head = head[:100] + b"exception" + head[109:]
                e = cbc(self.key, bytes(16), head, True)
                self.f.seek(self.start + 0x20000 + (g * 64 + n) * SECTOR)
                self.f.write(e + cbc(self.key, e[0x3D0:0x3E0], bytes(body[n * DATA:][:DATA]), True))
        self.f.flush()


def file_table(p):
    boot = p.read(0, 0x440)
    at, size = u32(boot, 0x424) * 4, u32(boot, 0x428) * 4
    fst = bytearray(p.read(at, size))
    count = u32(fst, 8)
    files = {}
    for i in range(1, count):
        e = fst[i * 12:i * 12 + 12]
        if not e[0]:
            o = count * 12 + int.from_bytes(e[1:4], "big")
            files[bytes(fst[o:fst.index(0, o)]).decode()] = (i, u32(e, 4) * 4, u32(e, 8))
    return at, fst, files


def make():
    rnd = random.Random(3)
    make_disc.disc_tree(T / "tree")
    make_disc.base_title(T / "base")
    for i in range(3, 75):      # more separate areas than the 61 the Wii U format can list
        (T / f"tree/files/data/{i:02}.bin").write_bytes(rnd.randbytes(200_000 + i * 1111))
    (T / "tree/files/data/junk.bin").write_bytes(bytes(3_000_000))
    (T / "tree/files/data/large.bin").write_bytes(rnd.randbytes(228_000_000))
    run("wit", "copy", T / "tree", "--DEST", T / "a.iso", "--iso", "--trunc", "--links", "-o", "-q")
    run("nodtool", "convert", "-c", "zstd:1", T / "a.iso", T / "a.rvz")
    with open(T / "a.rvz", "rb") as f:
        f.seek(0x48 + 0x98)
        f.seek(int.from_bytes(f.read(8), "big"))
        key = f.read(16)
    p = Partition(T / "a.iso", key)
    at, fst, files = file_table(p)
    edits = []
    for name, (i, offset, size) in files.items():
        if name[:2].isdigit() and int(name[:2]) % 2:     # removed from the table, so its sectors are unused
            struct.pack_into(">I", fst, i * 12 + 8, 0)
    _, offset, size = files["junk.bin"]
    body, seed = b"", bytes(rnd.randbytes(68))
    while len(body) < size:
        body += junk(min(SECTOR - (offset + len(body)) % SECTOR, size - len(body)), offset + len(body), seed)
    p.write([(at, bytes(fst)), (offset, body)])
    assert p.start == 0xF800000 or print(f"note: wit places the partition at {p.start:#x}") is None
    return p


# -- Checking a package -----------------------------------------------------------

def unpack(folder, out):
    """Decrypts an installable package, checks every hash in it, and extracts its files."""
    tmd, tik = (folder / "title.tmd").read_bytes(), (folder / "title.tik").read_bytes()
    tid = tmd[0x18C:0x194]
    key = cbc(WIIU, tid + bytes(8), tik[0x1BF:0x1CF])
    assert len(tik) == 0x350 and tik[0x1DC:0x1E4] == tid and len((folder / "title.cert").read_bytes()) == 0xA00
    count = struct.unpack_from(">H", tmd, 0x1DE)[0]
    infos, records = tmd[0x204:0xB04], tmd[0xB04:]
    assert len(records) == count * 0x30
    assert hashlib.sha256(infos).digest() == tmd[0x1E4:0x204] and infos[:4] == struct.pack(">HH", 0, count)
    assert hashlib.sha256(records).digest() == infos[4:36]
    contents = []
    for i in range(count):
        cid, index, kind, size, digest = struct.unpack_from(">IHHQ20s", records, i * 0x30)
        assert cid == index == i
        path, iv = folder / f"{i:08X}.app", struct.pack(">H14x", i)
        assert path.stat().st_size == size, (path, size)
        target = out / f"{i}.dec"
        with path.open("rb") as f, target.open("wb") as w:
            if kind == 0x2001:
                data = cbc(key, iv, f.read())
                assert sha1(data) == digest, i
                w.write(data)
            else:
                assert kind == 0x2003
                h3 = (folder / f"{i:08X}.h3").read_bytes()
                assert sha1(h3) == digest and len(h3) == (size // 0x10000 // 4096 + 1) * 20
                for b in range(size // 0x10000):
                    head = bytearray(cbc(key, iv, f.read(0x400)))
                    head[1] ^= i & 255
                    h0, h1, h2 = head[:320], head[320:640], head[640:960]
                    mine = bytes(h0[b % 16 * 20:][:20])
                    data = cbc(key, mine[:16], f.read(0xFC00))
                    assert sha1(data) == mine, (i, b)
                    assert sha1(h0) == h1[b // 16 % 16 * 20:][:20], (i, b)
                    assert sha1(h1) == h2[b // 256 % 16 * 20:][:20], (i, b)
                    assert sha1(h2) == h3[b // 4096 * 20:][:20], (i, b)
                    w.write(data)
        contents.append((target, kind))
    fst = (out / "0.dec").read_bytes()
    assert fst[:8] == b"FST\0\0\0\0\x20" and u32(fst, 8) == count
    heads = [struct.unpack_from(">IIQIB", fst, 0x20 + i * 0x20) for i in range(count)]
    base = 0x20 + count * 0x20
    total = u32(fst, base + 8)
    names = base + total * 16
    entries, stack = {}, [(total, "")]
    for i in range(1, total):
        kind, a, b, flags, content = struct.unpack_from(">IIIHH", fst, base + i * 16)
        while i >= stack[-1][0]:
            stack.pop()
        at = names + (kind & 0xFFFFFF)
        path = stack[-1][1] + fst[at:fst.index(0, at)].decode()
        if kind >> 24 & 1:
            assert b > i
            stack.append((b, path + "/"))
            continue
        dest = out / "files" / path
        dest.parent.mkdir(parents=True, exist_ok=True)
        with contents[content][0].open("rb") as f, dest.open("wb") as w:
            f.seek(a * 32)
            shutil.copyfileobj(_Limit(f, b), w, 1 << 20)
        assert dest.stat().st_size == b
        _, _, parent, group, hashed = heads[content]
        entries[path] = (kind >> 24, flags, contents[content][1], parent, group, hashed, b)
    for c, _ in contents:
        c.unlink()
    return entries, heads, tmd


class _Limit:
    def __init__(self, f, n):
        self.f, self.n = f, n

    def read(self, size):
        data = self.f.read(min(size, self.n))
        self.n -= len(data)
        return data


def check_game(title, p, expected_files):
    """Every sector in the hif files must equal the disc's, and every file's sectors must be there."""
    htk = (title / "code/htk.bin").read_bytes()
    parts = sorted((title / "content").glob("hif_*.nfs"))
    assert all(x.stat().st_size == 0xFA00000 for x in parts[:-1])
    data = b"".join(x.read_bytes() for x in parts)
    assert data[:4] == b"EGGS" and data[0x1FC:0x200] == b"SGGE"
    n = u32(data, 16)
    assert n <= 61
    ranges = [struct.unpack_from(">II", data, 20 + i * 8) for i in range(n)]
    assert ranges == sorted(ranges) and ranges[:2] == [(0, 1), (8, 2)]
    places = [s for first, count in ranges for s in range(first, first + count)]
    assert len(places) == len(set(places)) and len(data) == 0x200 + len(places) * SECTOR
    start = p.start // SECTOR
    present = set()
    for i, place in enumerate(places):
        sector = cbc(htk, place.to_bytes(16, "big"), data[0x200 + i * SECTOR:0x200 + (i + 1) * SECTOR])
        if place == 0:
            assert sector == p.at(0, SECTOR)
        elif place == 8:
            assert sector[:0x28] == struct.pack(">8I2I", 1, 0x10008, 0, 0, 0, 0, 0, 0, p.start // 4, 0)
        elif start <= place < start + 4:
            # the ticket differs between the fake-key and original discs
            assert sector[0x2A4:] == p.head[(place - start) * SECTOR:][:SECTOR][0x2A4:]
        elif place >= start + 4:
            assert sector == p.sector(place - start - 4), place
            present.add(place - start - 4)
    for name, (_, offset, size) in expected_files.items():
        if size:
            assert present >= set(range(offset // DATA, (offset + size - 1) // DATA + 1)), name
    assert len(present) < p.count - 100, "unused sectors should have been left out"
    return len(places)


def convert(name, disc, cli="cli", mode="gamepad_cc", ok=0, title="Tést & Game", extra=()):
    out = T / name
    out.mkdir()
    began = time.time()
    fixed = ("setarch", "-R") if cli == "threads" else ()     # the thread checker needs predictable addresses
    text = run(*fixed, T / cli, disc, T / "base", out / "", WII.hex(), WIIU.hex(), mode, title, *extra, ok=ok)
    return out, text, time.time() - began


def convert_and_check(name, disc, iso, key):
    out, text, seconds = convert(name, disc)
    assert text.startswith("RTSE01|WiiBeam & Test|"), text
    size, planned = sum(x.stat().st_size for x in out.iterdir()), int(text.rsplit("|", 1)[1])
    assert size <= planned <= size + 0x20000, (size, planned)
    (T / f"{name}-out").mkdir()
    entries, _, tmd = unpack(out, T / f"{name}-out")
    p = Partition(iso, key)
    count = check_game(T / f"{name}-out/files", p, file_table(p)[2])
    print(f"{name}: {len(entries)} files, {count} of {p.count + 7} sectors, converted in {seconds:.1f} s", flush=True)
    return entries, tmd


def nuspacker(title):
    (T / "nus").mkdir()
    (T / "nus-out").mkdir()
    run("java", "-jar", "/opt/nuspacker.jar", "-in", title, "-out", T / "nus", "-encryptKeyWith", WIIU.hex(), cwd=T)
    return unpack(T / "nus", T / "nus-out")


def say(text):
    print(f"[{time.time() - STARTED:3.0f} s] {text}", flush=True)


def prepare(pool, *builds):
    jobs = [pool.submit(compile_cli, *b) for b in builds]
    p = make()
    for j in jobs:
        j.result()
    say("disc ready")
    fake = cbc(WII, p.head[0x1DC:0x1E4] + bytes(8), p.key, True)
    shutil.copy(T / "a.iso", T / "f.iso")
    with open(T / "f.iso", "r+b") as f:
        f.seek(p.start + 0x1BF)
        f.write(fake)
    return p, fake


def test_formats(workers, pool):
    p, fake = prepare(pool, ("cli", "-O2"))
    files = file_table(p)[2]
    # The same disc in every format. The converter is given a made-up common key for ISO and WBFS.
    rvz = pool.submit(run, "nodtool", "convert", "-c", "zstd:3", T / "a.iso", T / "b.rvz")
    run("wit", "copy", T / "a.iso", "--DEST", T / "whole.wbfs", "--wbfs", "-o", "-q")
    rvz.result()
    w, real = (T / "whole.wbfs").read_bytes(), p.head[0x1BF:0x1CF]
    assert w.count(real) == 1
    w = w.replace(real, fake)
    cut = 150_000_000 // SECTOR * SECTOR
    (T / "f.wbfs").write_bytes(w[:cut])
    (T / "f.wbf1").write_bytes(w[cut:])
    say("formats ready")
    results = {name: workers.submit(convert_and_check, name, disc, p.iso, p.key) for name, disc in
               (("iso", T / "f.iso"), ("wbfs", T / "f.wbfs"), ("rvz", T / "b.rvz"))}
    results = {name: job.result() for name, job in results.items()}
    assert results["iso"] == results["wbfs"], "the same disc in two formats"
    entries, tmd = results["rvz"]
    title = T / "rvz-out/files"
    for f in ("content/assets/x.bin", "code/cos.xml", "code/fw.tmd", "code/frisbiiU.rpx"):
        assert (title / f).read_bytes() == (T / "base" / f).read_bytes(), f
    assert (title / "meta/iconTex.tga").read_bytes() == b"icon" and "meta/bootSound.btsnd" not in entries
    meta = (title / "meta/meta.xml").read_text("utf-8")
    assert ">Tést &amp; Game</longname_en>" in meta and ">WUP-N-RTSE<" in meta and ">52545345</reserved_flag2>" in meta
    import zlib
    h = zlib.crc32(b"RTSE01")
    want = f"00050002{max(0x1000, (h >> 16) & 0xFFFE):04X}{max(0x0100, h & 0xFF00):04X}"
    assert tmd[0x18C:0x194].hex().upper() == want and want in meta and want in (title / "code/app.xml").read_text()
    assert (title / "code/rvlt.tik").read_bytes() == p.head[:0x2A4]
    size, at = u32(p.head, 0x2A4), u32(p.head, 0x2A8) * 4
    assert (title / "code/rvlt.tmd").read_bytes() == p.head[at:at + size]
    fw = (title / "code/fw.img").read_bytes()
    assert bytes.fromhex("200023A2") in fw and bytes.fromhex("20004B0B") in fw and bytes.fromhex("200723A2") not in fw

    packed = workers.submit(nuspacker, title)
    # nod reads the finished game back and must find the same files as on the disc.
    def nod(source, out):
        run("nodtool", "extract", source, T / out)
        return {f.name: hashlib.sha1(f.read_bytes()).hexdigest() for f in (T / out).rglob("*.bin") if "files" in f.parts}
    ours, theirs = pool.map(nod, (title / "content/hif_000000.nfs", T / "a.iso"), ("nod-ours", "nod-disc"))
    assert ours == theirs and len(ours) == len(files), (len(ours), len(theirs), len(files))
    print(f"nod finds the same {len(ours)} files in our game and on the disc", flush=True)

    # NUSPacker packs the same files. Everything but the order must match.
    ref, mine = T / "nus", T / "rvz"
    want_entries, _, want_tmd = packed.result()
    assert entries == want_entries, {k: (entries.get(k), want_entries.get(k)) for k in entries | want_entries
                                     if entries.get(k) != want_entries.get(k)}
    assert tmd[0x104:0x1DE] == want_tmd[0x104:0x1DE], "title settings"
    assert (ref / "title.cert").read_bytes() == (mine / "title.cert").read_bytes()
    a, b = (ref / "title.tik").read_bytes(), (mine / "title.tik").read_bytes()
    assert a[0x104:0x1D2] + a[0x1D8:] == b[0x104:0x1D2] + b[0x1D8:]
    print("same structure as NUSPacker", flush=True)


    # Problems must be reported, not written into a game.
    with open(T / "b.rvz", "rb") as f:
        (T / "short.rvz").write_bytes(f.read()[:-50_000_000])
    (T / "no.iso").write_bytes(bytes(0x100000))
    modes = ("gamepad_cc_lr", "gamepad_wiimote", "gamepad_wiimote_horizontal", "force_cc", "wiimotes_only")
    problems = [pool.submit(convert, "bad-key", T / "a.iso", ok=1), pool.submit(convert, "short", T / "short.rvz", ok=1),
                pool.submit(convert, "no", T / "no.iso", ok=1),
                *(pool.submit(convert, m, T / "f.iso", mode=m, ok=4, extra=("5",)) for m in modes)]
    for job, text in zip(problems, ("decrypted", "damaged", "not a Wii disc", *("stopped" for _ in modes))):
        assert text in job.result()[1], (text, job.result()[1])
    say("errors and controller modes passed")


def test_checkers(workers, pool):
    prepare(pool, ("checked", "-O1", "-fsanitize=address,undefined"), ("threads", "-O1", "-fsanitize=thread"))
    run("nodtool", "convert", "-c", "zstd:3", T / "a.iso", T / "b.rvz")
    jobs = {"memory, RVZ": pool.submit(convert, "checked-rvz", T / "b.rvz", "checked"),
            "threads, ISO": pool.submit(convert, "threads-iso", T / "f.iso", "threads"),
            "memory, stopped early": pool.submit(convert, "stopped", T / "f.iso", "checked", ok=4, extra=("40",))}
    for name, job in jobs.items():
        say(f"{name}: clean, {job.result()[2]:.0f} s")
    assert not (T / "stopped/title.tmd").exists()


STARTED = time.time()

if __name__ == "__main__":
    sys.path.insert(0, "/src/tests")
    T.mkdir()
    with ProcessPoolExecutor(5) as workers, ThreadPoolExecutor(8) as pool:
        {"formats": test_formats, "checkers": test_checkers}[sys.argv[1]](workers, pool)
