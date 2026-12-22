"""Run with ./test.sh. Uses only synthetic data."""
import asyncio
import hashlib
import io
import struct
import threading
import time
import urllib.error

import make_disc
import pytest
from aiohttp.test_utils import TestClient, TestServer
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
from wiibeam import archive, artwork, convert, discs, firmware, nfs, store as store_module, web
from wiibeam.integration import Integration
from wiibeam.jobs import JobQueue
from wiibeam.store import Store, StoreError


def cbc(key, iv, data, encrypt):
    c = Cipher(algorithms.AES(key), modes.CBC(iv))
    c = c.encryptor() if encrypt else c.decryptor()
    return c.update(data) + c.finalize()


def header(game_id=b"RTSE01", name=b"Test Game"):
    h = bytearray(0x80)
    h[:6] = game_id
    struct.pack_into(">I", h, 0x18, 0x5D1C9EA3)
    h[0x20:0x20 + len(name)] = name
    return bytes(h)


@pytest.fixture
def store(tmp_path):
    (tmp_path / "data").mkdir()
    return Store(tmp_path / "data", tmp_path / "share")


def test_nfs_round_trip(tmp_path):
    common, title_key, htk = b"C" * 16, b"T" * 16, b"H" * 16
    start, sectors = 0x50000, 4
    plain = []
    for n in range(sectors):
        body = bytes([n + 1]) * 0x7C00
        plain.append(hashlib.sha1(body[:0x400]).digest().ljust(0x400, b"\0") + body)
    part = bytearray(0x20000)
    part[0x1DC:0x1E4] = b"TITLEID!"
    part[0x1BF:0x1CF] = cbc(common, b"TITLEID!" + bytes(8), title_key, True)
    struct.pack_into(">II", part, 0x2B8, 0x20000 // 4, sectors * 0x8000 // 4)
    iso = bytearray(start) + part
    iso[:0x80] = header()
    struct.pack_into(">II", iso, 0x40000, 1, 0x40020 // 4)
    struct.pack_into(">II", iso, 0x40020, start // 4, 0)
    for p in plain:
        h = cbc(title_key, bytes(16), p[:0x400], True)
        iso += h + cbc(title_key, h[0x3D0:0x3E0], p[0x400:], True)
    (tmp_path / "g.iso").write_bytes(iso)
    nfs.convert(tmp_path / "g.iso", tmp_path, htk, common)

    out = (tmp_path / "hif_000000.nfs").read_bytes()
    assert out[:4] == b"EGGS" and out[0x1FC:0x200] == b"SGGE"
    assert struct.unpack_from(">7I", out, 0x10) == (3, 0, 1, 8, 2, start // 0x8000, 4 + sectors)
    body = out[0x200:]
    assert len(body) == (3 + 4 + sectors) * 0x8000
    for n, p in enumerate(plain):
        at = (7 + n) * 0x8000
        assert cbc(htk, (0x1F04 + n).to_bytes(16, "big"), body[at:at + 0x8000], False) == p

    with pytest.raises(nfs.NfsError, match="decrypted"):
        nfs.convert(tmp_path / "g.iso", tmp_path, htk, b"X" * 16)
    (tmp_path / "g.iso").write_bytes(iso[:-100])
    with pytest.raises(nfs.NfsError, match="too early"):
        nfs.convert(tmp_path / "g.iso", tmp_path, htk, common)


def test_firmware(tmp_path):
    make_disc.base_title(tmp_path)
    fw = (tmp_path / "code/fw.img").read_bytes()
    outputs = {m: firmware.patch(fw, m) for m in firmware.MODES}
    assert len(set(outputs.values())) == len(firmware.MODES)
    with pytest.raises(firmware.FirmwareError):
        firmware.patch(bytes(100), "gamepad_cc")


def test_metadata(tmp_path):
    make_disc.base_title(tmp_path)
    disc = discs.Disc(tmp_path, "k", "RTSE01", 'Tom & "Jerry" <1>', "", 0)
    tid = convert.write_metadata(tmp_path, disc)
    import xml.etree.ElementTree as ET
    meta = ET.parse(tmp_path / "meta/meta.xml").getroot()
    assert meta.findtext("longname_en") == disc.title
    assert meta.findtext("title_id") == tid == ET.parse(tmp_path / "code/app.xml").getroot().findtext("title_id")
    assert tid.startswith("00050002") and len(tid) == 16


def test_scan_reports_bad_files(store):
    (store.games / "good.iso").write_bytes(header())
    (store.games / "bad.iso").write_bytes(b"nope")
    (store.games / "note.txt").write_text("x")
    found, problems = discs.scan(store.games)
    assert [d.game_id for d in found] == ["RTSE01"] and len(problems) == 1


def test_pairing(store):
    with pytest.raises(StoreError):
        store.pair("ANYTHING", "x")
    code = store.new_code()["code"]
    token = store.pair(code.lower(), "Living room")
    assert store.authenticate(token) and not store.authenticate("wrong")
    with pytest.raises(StoreError):     # a code works once
        store.pair(code, "x")
    assert token not in (store.data / "consoles.json").read_text()
    assert Store(store.data, store.share).authenticate(token)
    store.remove_console(store.consoles()[0]["id"])
    assert not store.authenticate(token)


def test_pairing_locks_after_wrong_codes(store):
    code = store.new_code()["code"]
    for _ in range(store_module.CODE_ATTEMPTS):
        with pytest.raises(StoreError):
            store.pair("00000000", "x")
    with pytest.raises(StoreError):
        store.pair(code, "x")


def test_pairing_code_expires(store, monkeypatch):
    code = store.new_code()["code"]
    later = time.time() + store_module.CODE_SECONDS + 1
    monkeypatch.setattr(store_module.time, "time", lambda: later)
    with pytest.raises(StoreError):
        store.pair(code, "x")


@pytest.mark.parametrize("name", ["../x", "code/../../x", "other/x", "code", "/etc/passwd", "code/a\\b", "content/hif.nfs"])
def test_base_refuses_paths(store, name):
    store.base_begin()
    with pytest.raises(StoreError):
        store.base_target(name)


def test_base_import(store):
    with pytest.raises(StoreError):
        store.base_import()
    make_disc.base_title(store.share / "base")
    store.base_import()
    assert store.base_ready()
    (store.share / "base/code/fw.img").unlink()
    with pytest.raises(StoreError, match="fw.img"):
        store.base_import()
    assert store.base_ready()   # a bad import leaves the working one in place


def fake_builder(disc, mode, store, out, progress, cancel, artwork):
    out.mkdir(parents=True)
    data = bytes(range(256)) * 40
    (out / "00000000.app").write_bytes(data)
    while disc.path.name == "slow.iso":
        if cancel.wait(0.02):
            raise convert.Cancelled
    return [{"name": "00000000.app", "size": len(data), "sha256": hashlib.sha256(data).hexdigest()}]


def wait_for(check):
    for _ in range(200):
        if check():
            return
        time.sleep(0.02)
    raise AssertionError("timed out")


def test_jobs(store):
    for n in ("a.iso", "slow.iso"):
        (store.games / n).write_bytes(header())
    keys = {d.path.name: d.key for d in discs.scan(store.games)[0]}
    q = JobQueue(store, builder=fake_builder)
    job = q.add(keys["a.iso"], "gamepad_cc")
    wait_for(lambda: job.status == "ready")
    assert q.add(keys["a.iso"], "gamepad_cc") is job        # no duplicate work
    slow = q.add(keys["slow.iso"], "gamepad_cc")
    wait_for(lambda: slow.status == "running")
    q.remove(slow.id)
    wait_for(lambda: slow.id not in q.cancels)
    assert not (store.packages / slow.id).exists()
    again = JobQueue(store, builder=fake_builder)           # a restart keeps finished packages
    assert again.get(job.id).manifest
    again.remove(job.id)
    assert not (store.packages / job.id).exists()


def test_console_api(store):
    asyncio.run(_console_api(store))


async def _console_api(store):
    (store.games / "a.iso").write_bytes(header())
    jobs = JobQueue(store, builder=fake_builder)
    async with TestClient(TestServer(web.console_app(store, jobs))) as c:
        assert (await (await c.get("/v1/hello")).text()).startswith("wiibeam\t")
        for path in ("/v1/status", "/v1/games", "/v1/jobs", "/api/overview", "/"):
            assert (await c.get(path)).status == 401, path
        assert (await c.post("/v1/pair", data="garbage")).status == 400
        r = await c.post("/v1/pair", json={"code": store.new_code()["code"], "name": "x"})
        auth = {"Authorization": "Bearer " + (await r.text()).strip().split("\t")[1]}
        jobs.download_artwork = False
        assert (await c.get("/v1/covers/RTSE01")).status == 401
        assert (await c.get("/v1/covers/RTSE01", headers=auth)).status == 404
        key = (await (await c.get("/v1/games", headers=auth)).text()).split("\t")[0]
        assert (await c.post("/v1/keys", headers=auth, json={"wii_common": "00" * 16, "wiiu_common": "00" * 16})).status == 400
        assert (await c.post("/v1/jobs", headers=auth, json={"game": key, "mode": "nope"})).status == 400
        job = (await (await c.post("/v1/jobs", headers=auth, json={"game": key, "mode": "gamepad_cc"})).text()).split("\t")[0]
        for _ in range(100):
            if "\tready\t" in await (await c.get(f"/v1/jobs/{job}", headers=auth)).text():
                break
            await asyncio.sleep(0.02)
        name, size, sha = (await (await c.get(f"/v1/jobs/{job}/files", headers=auth)).text()).strip().split("\t")
        url = f"/v1/jobs/{job}/files/{name}"
        first = await (await c.get(url, headers=auth)).read()
        r = await c.get(url, headers={**auth, "Range": "bytes=5000-"})
        assert r.status == 206
        assert hashlib.sha256(first[:5000] + await r.read()).hexdigest() == sha and len(first) == int(size)
        assert (await c.get(f"/v1/jobs/{job}/files/..%2F..%2Fconsoles.json", headers=auth)).status == 404

        await c.post("/v1/base", headers=auth)
        assert (await c.put("/v1/base/code/app.xml", headers=auth, data=b"x")).status == 200
        assert (await c.post("/v1/base-finish", headers=auth)).status == 400


def test_admin_api(store, tmp_path):
    asyncio.run(_admin_api(store, tmp_path))


async def _admin_api(store, tmp_path):
    bundled, config = tmp_path / "bundled", tmp_path / "ha"
    bundled.mkdir(), config.mkdir()
    (bundled / "manifest.json").write_text('{"version": "1"}')
    jobs = JobQueue(store, builder=fake_builder)
    ours = {"X-WiiBeam": "1"}
    integration = Integration(bundled, config)
    async with TestClient(TestServer(web.admin_app(store, jobs, integration, None))) as c:
        assert (await c.get("/")).status == 200
        assert (await c.post("/api/code")).status == 403        # cross-site requests lack the header
        data = header() + bytes(5000)
        for at in range(0, len(data), 2000):
            r = await c.put(f"/api/upload/My%20Game.iso?offset={at}&total={len(data)}", data=data[at:at + 2000], headers=ours)
            assert r.status == 200
        assert (store.games / "My Game.iso").read_bytes() == data
        for name in ("..%2Fx.iso", "x.exe", ".hidden.iso"):
            assert (await c.put(f"/api/upload/{name}?offset=0&total=1", data=b"x", headers=ours)).status in (400, 404)
        assert (await c.put("/api/upload/bad.iso?offset=0&total=3", data=b"abc", headers=ours)).status == 400
        assert (await c.post("/api/integration", headers=ours)).status == 200
        qr_res = await c.get("/api/qr?text=wiibeam%7Chttp%3A%2F%2F192.168.1.10%3A8123%7CABCDEFGH")
        assert qr_res.status == 200 and qr_res.content_type == "image/png"
        assert (await qr_res.read()).startswith(b"\x89PNG\r\n\x1a\n")
        assert (await c.get("/api/qr")).status == 400
        o = await (await c.get("/api/overview")).json()
        assert o["remote_ready"] and [g["file"] for g in o["games"]] == ["My Game.iso"]
    async with TestClient(TestServer(web.admin_app(store, jobs, integration))) as c:
        assert (await c.get("/")).status == 403     # only Home Assistant's ingress proxy gets in


def test_covers(tmp_path, monkeypatch):
    asked = []

    def fake_open(request, timeout):
        asked.append(request.full_url)
        if "/EN/" in request.full_url and "RTSP01" in request.full_url:
            return io.BytesIO(artwork.PNG + b"x")
        raise urllib.error.HTTPError(request.full_url, 404, "", {}, None)

    monkeypatch.setattr(artwork.urllib.request, "urlopen", fake_open)
    assert artwork.cover("RTSP01", tmp_path).read_bytes() == artwork.PNG + b"x"
    assert artwork.cover("RXXE01", tmp_path) is None
    before = len(asked)
    assert artwork.cover("RTSP01", tmp_path) and artwork.cover("RXXE01", tmp_path) is None
    assert len(asked) == before     # both answers are remembered


def test_cancel_stops_a_running_tool(tmp_path):
    cancel = threading.Event()
    threading.Timer(0.2, cancel.set).start()
    began = time.time()
    with pytest.raises(convert.Cancelled):
        convert.run(["sleep", "30"], "Sleep", cancel, tmp_path)
    assert time.time() - began < 5


def test_remote_library(store):
    import http.server
    import socketserver

    disc_bytes = header(b"RMGE01", b"Super Mario Galaxy") + bytes(2048)

    class Handler(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            if self.path == "/":
                body = b'<html><body><a href="galaxy.iso">galaxy.iso</a><a href="readme.txt">readme.txt</a></body></html>'
                self.send_response(200)
                self.send_header("Content-Type", "text/html")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
            elif self.path == "/galaxy.iso":
                rng = self.headers.get("Range")
                if rng == "bytes=0-255":
                    chunk = disc_bytes[:256]
                    self.send_response(206)
                    self.send_header("Content-Range", f"bytes 0-255/{len(disc_bytes)}")
                    self.send_header("Content-Length", str(len(chunk)))
                    self.end_headers()
                    self.wfile.write(chunk)
                else:
                    self.send_response(200)
                    self.send_header("Content-Length", str(len(disc_bytes)))
                    self.end_headers()
                    self.wfile.write(disc_bytes)
            else:
                self.send_response(404)
                self.end_headers()

        def log_message(self, *args):
            pass

    with socketserver.TCPServer(("127.0.0.1", 0), Handler) as srv:
        t = threading.Thread(target=srv.serve_forever, daemon=True)
        t.start()
        try:
            url = f"http://127.0.0.1:{srv.server_address[1]}/"
            store.set_remote_library(url)
            q = JobQueue(store, builder=fake_builder)
            found, problems = q.all_discs()
            assert not problems and len(found) == 1
            assert found[0].game_id == "RMGE01" and found[0].size == len(disc_bytes)
            job = q.add(found[0].key, "gamepad_cc")
            wait_for(lambda: job.status == "ready")
            assert not list(store.downloads.glob("*_src.*"))    # temp download cleaned up
        finally:
            srv.shutdown()


def test_archive_redump_parsing_and_auth(store):
    parsed = archive.parse_redump_name("Legend of Zelda, The - Twilight Princess (USA) (En,Fr,Es) (Rev 2).zip")
    assert parsed["title"] == "The Legend of Zelda - Twilight Princess"
    assert parsed["region"] == "USA"
    assert parsed["languages"] == "En,Fr,Es"
    assert parsed["version"] == "Rev 2"

    idx = archive.TitleIndex({"RZDE01": "The Legend of Zelda: Twilight Princess", "RZDP01": "The Legend of Zelda: Twilight Princess"})
    assert idx.resolve(parsed["title"], "USA") == "RZDE01"
    assert idx.resolve(parsed["title"], "Europe") == "RZDP01"

    who = archive.apply_cookie_string(store, "logged-in-user=alice%40example.com; logged-in-sig=secret_sig_123")
    assert who == "alice@example.com"
    pub = store.archive_public()
    assert pub["authenticated"] and pub["account"] == "alice@example.com"
    assert "secret_sig_123" not in str(pub)
    store.clear_archive_credentials()
    assert not store.archive_public()["authenticated"]


def test_archive_catalog_resume_and_conversion(store):
    import http.server
    import json
    import socketserver
    import urllib.parse
    import zipfile

    disc_bytes = header(b"RMCE01", b"Mario Kart Wii") + bytes(4096)
    zip_buf = io.BytesIO()
    with zipfile.ZipFile(zip_buf, "w", compression=zipfile.ZIP_STORED) as zf:
        zf.writestr("Mario Kart Wii (USA) (En,Fr,Es).iso", disc_bytes)
    zip_bytes = zip_buf.getvalue()

    zip_name = "Mario Kart Wii (USA) (En,Fr,Es).zip"
    eu_name = "Wii Sports (Europe) (En,Fr,De,Es,It).zip"
    seen_ranges = []
    seen_cookies = []

    class Handler(http.server.BaseHTTPRequestHandler):
        def do_POST(self):
            if self.path.startswith("/xauthn/"):
                length = int(self.headers.get("Content-Length") or 0)
                body = urllib.parse.parse_qs(self.rfile.read(length).decode())
                ok = body.get("email") == ["user@example.com"] and body.get("password") == ["pw123"]
                payload = (
                    {
                        "success": True,
                        "values": {
                            "screenname": "RetroFan",
                            "cookies": {"logged-in-user": "user%40example.com", "logged-in-sig": "sig999"},
                            "s3": {"access": "acc1", "secret": "sec2"},
                        },
                    }
                    if ok
                    else {"success": False, "values": {"reason": "account_bad_password"}}
                )
                raw = json.dumps(payload).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(raw)))
                self.end_headers()
                self.wfile.write(raw)
            else:
                self.send_response(404)
                self.end_headers()

        def do_GET(self):
            if self.path == "/metadata/Test-Part1":
                raw = json.dumps({
                    "files": [
                        {"name": zip_name, "size": str(len(zip_bytes)), "md5": "abc"},
                        {"name": eu_name, "size": "1234", "md5": "def"},
                        {"name": "meta.xml", "size": "100"},
                    ]
                }).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(raw)))
                self.end_headers()
                self.wfile.write(raw)
            elif self.path == f"/download/Test-Part1/{urllib.parse.quote(zip_name, safe='')}":
                seen_cookies.append(self.headers.get("Cookie", ""))
                auth = self.headers.get("Authorization", "")
                if "LOW acc1:sec2" not in auth and "logged-in-sig=sig999" not in self.headers.get("Cookie", ""):
                    html = b"<html>login required</html>"
                    self.send_response(403)
                    self.send_header("Content-Type", "text/html")
                    self.send_header("Content-Length", str(len(html)))
                    self.end_headers()
                    self.wfile.write(html)
                    return
                rng = self.headers.get("Range", "")
                seen_ranges.append(rng)
                if rng.startswith("bytes="):
                    spec = rng.split("=", 1)[1]
                    start_s, end_s = spec.split("-", 1)
                    start = int(start_s)
                    end = int(end_s) if end_s else len(zip_bytes) - 1
                    chunk = zip_bytes[start:end + 1]
                    self.send_response(206)
                    self.send_header("Content-Type", "application/zip")
                    self.send_header("Content-Range", f"bytes {start}-{end}/{len(zip_bytes)}")
                    self.send_header("Content-Length", str(len(chunk)))
                    self.end_headers()
                    self.wfile.write(chunk)
                else:
                    self.send_response(200)
                    self.send_header("Content-Type", "application/zip")
                    self.send_header("Content-Length", str(len(zip_bytes)))
                    self.end_headers()
                    self.wfile.write(zip_bytes)
            else:
                self.send_response(404)
                self.end_headers()

        def log_message(self, *args):
            pass

    def wiping_builder(disc, mode, st, out, progress, cancel, dl_art):
        # Simulate real convert.build_package wiping store.work before reading disc.path.
        import shutil
        shutil.rmtree(st.work, ignore_errors=True)
        st.work.mkdir(parents=True)
        assert disc.path.is_file() and disc.game_id == "RMCE01"
        return fake_builder(disc, mode, st, out, progress, cancel, dl_art)

    with socketserver.TCPServer(("127.0.0.1", 0), Handler) as srv:
        t = threading.Thread(target=srv.serve_forever, daemon=True)
        t.start()
        base = f"http://127.0.0.1:{srv.server_address[1]}"
        try:
            store.set_archive_settings(enabled=True, items=["Test-Part1"], regions=[])
            catalog = archive.ArchiveCatalog(store, metadata_base=f"{base}/metadata", download_base=f"{base}/download")
            q = JobQueue(store, builder=wiping_builder, archive_catalog=catalog)

            # Verify access fails before login
            found, problems = q.all_discs(wait_archive=True)
            assert not problems and len(found) == 2
            mk = next(d for d in found if d.clean_title == "Mario Kart Wii")
            assert mk.game_id == "RMCE01" and mk.region == "USA"
            ok, msg = archive.verify_access(store.archive_config(), mk, base_url=f"{base}/download")
            assert not ok and "Login required" in msg

            # Bad password fails; valid login succeeds & verifies access
            with pytest.raises(archive.ArchiveAuthError, match="Incorrect password"):
                archive.login(store, "user@example.com", "wrong", endpoint=f"{base}/xauthn/")
            assert archive.login(store, "user@example.com", "pw123", endpoint=f"{base}/xauthn/") == "RetroFan"
            ok, msg = archive.verify_access(store.archive_config(), mk, base_url=f"{base}/download")
            assert ok and "RetroFan" in msg

            # Region filtering works
            store.set_archive_settings(regions=["USA"])
            usa_only, _ = q.all_discs()
            assert [d.clean_title for d in usa_only] == ["Mario Kart Wii"]

            # Seed partial download to verify HTTP Range resume support
            (store.downloads / f"{zip_name}.part").write_bytes(zip_bytes[:128])
            job = q.add(mk.key, "gamepad_cc")
            wait_for(lambda: job.status == "ready")
            assert any(r == "bytes=128-" for r in seen_ranges)
            assert job.game_id == "RMCE01"
            assert not (store.downloads / zip_name).exists()
            assert not list(store.downloads.glob("*_src.*"))

            # Verify admin & console APIs expose Archive.org search/games
            asyncio.run(_archive_api_check(store, q, mk))
        finally:
            srv.shutdown()


async def _archive_api_check(store, jobs, mk):
    ours = {"X-WiiBeam": "1"}
    integration = Integration(store.data / "none", store.data / "ha")
    async with TestClient(TestServer(web.admin_app(store, jobs, integration, None))) as c:
        o = await (await c.get("/api/overview")).json()
        assert o["archive"]["enabled"] and o["archive"]["authenticated"] and o["archive"]["count"] == 2
        res = await (await c.get("/api/archive/games?q=mario")).json()
        assert res["total"] == 1 and res["items"][0]["key"] == mk.key
        gres = await (await c.get("/api/archive/games?genre=Racing")).json()
        assert "Racing" in gres["genres"] and any(i["key"] == mk.key for i in gres["items"])
        v = await (await c.post("/api/archive/verify", headers=ours)).json()
        assert v["ok"]
    async with TestClient(TestServer(web.console_app(store, jobs))) as c:
        r = await c.post("/v1/pair", json={"code": store.new_code()["code"], "name": "WiiU"})
        auth = {"Authorization": "Bearer " + (await r.text()).strip().split("\t")[1]}
        lines = (await (await c.get("/v1/games", headers=auth)).text()).strip().splitlines()
        assert len(lines) == 1 and lines[0].startswith(mk.key + "\tRMCE01\t")


def test_archive_parallel_download_and_resume(tmp_path):
    import http.server
    import json
    import socketserver

    payload = bytes(i % 251 for i in range(64 * 1024))
    seen_ranges = []
    lock = threading.Lock()

    class Handler(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            rng = self.headers.get("Range", "")
            with lock:
                seen_ranges.append(rng)
            if rng.startswith("bytes="):
                start_s, end_s = rng.split("=", 1)[1].split("-", 1)
                start = int(start_s)
                end = int(end_s) if end_s else len(payload) - 1
                chunk = payload[start:end + 1]
                self.send_response(206)
                self.send_header("Content-Type", "application/zip")
                self.send_header("Content-Range", f"bytes {start}-{end}/{len(payload)}")
                self.send_header("Content-Length", str(len(chunk)))
                self.end_headers()
                self.wfile.write(chunk)
            else:
                self.send_response(200)
                self.send_header("Content-Length", str(len(payload)))
                self.end_headers()
                self.wfile.write(payload)

        def log_message(self, *args):
            pass

    class ThreadedServer(socketserver.ThreadingMixIn, socketserver.TCPServer):
        daemon_threads = True

    with ThreadedServer(("127.0.0.1", 0), Handler) as srv:
        t = threading.Thread(target=srv.serve_forever, daemon=True)
        t.start()
        try:
            url = f"http://127.0.0.1:{srv.server_address[1]}/game.zip"
            part = tmp_path / "game.zip.part"
            ranges = tmp_path / "game.zip.part.ranges"
            out = tmp_path / "game.zip"
            # Pre-seed first segment already half-downloaded to test resume.
            part.write_bytes(payload[:8192] + bytes(len(payload) - 8192))
            ranges.write_text(json.dumps({
                "total": len(payload),
                "segments": [[8192, 16383], [16384, 32767], [32768, 49151], [49152, 65535]],
            }))
            ok = archive._download_zip_parallel(
                url, len(payload), part, ranges, out, {}, lambda _m, _p: None, threading.Event(), connections=4
            )
            assert ok and out.read_bytes() == payload
            assert not ranges.exists() and not part.exists()
            assert "bytes=8192-16383" in seen_ranges
            assert "bytes=49152-65535" in seen_ranges
        finally:
            srv.shutdown()


def test_pause_resume_cleanup_and_stats(store):
    (store.games / "a.iso").write_bytes(header(b"RMGE01", b"Super Mario Galaxy"))
    (store.games / "slow.iso").write_bytes(header(b"RSBE01", b"Super Smash Bros. Brawl"))
    keys = {d.path.name: d.key for d in discs.scan(store.games)[0]}
    q = JobQueue(store, builder=fake_builder)

    # Stats endpoint shape
    st = q.stats()
    assert st["active_game"] == "Idle" and st["queue_count"] == 0 and st["ready_count"] == 0 and st["free_gb"] >= 0

    # Pause & resume a slow running job
    slow = q.add(keys["slow.iso"], "gamepad_cc")
    wait_for(lambda: slow.status == "running")
    q.pause(slow.id)
    wait_for(lambda: slow.status == "paused")
    assert q.get(slow.id).detail == "Paused"
    q.resume(slow.id)
    wait_for(lambda: slow.status == "running")
    q.remove(slow.id)
    wait_for(lambda: slow.id not in q.cancels)

    # Auto-delete expired ready jobs
    done = q.add(keys["a.iso"], "gamepad_cc")
    wait_for(lambda: done.status == "ready")
    assert q.stats()["ready_count"] == 1
    done.created = int(time.time()) - 10 * 86400
    store.set_archive_settings(auto_delete_days=3)
    assert q.cleanup_expired() == 1
    assert q.stats()["ready_count"] == 0


def test_archive_grouping_and_non_retail_filter(store):
    assert archive.is_non_retail("Mario Kart Wii (USA) (Demo).zip")
    assert archive.is_non_retail("Wii Fit (Europe) (Beta).zip")
    assert archive.is_non_retail("Zelda (USA) (Proto).zip")
    assert not archive.is_non_retail("Mario Kart Wii (USA) (En,Fr,Es) (Rev 1).zip")

    cat = archive.ArchiveCatalog(store)
    raw = [
        {"item_id": "P1", "name": "Mario Kart Wii (USA) (En,Fr,Es).zip", "size": 2000},
        {"item_id": "P1", "name": "Mario Kart Wii (USA) (En,Fr,Es) (Rev 1).zip", "size": 2100},
        {"item_id": "P1", "name": "Mario Kart Wii (USA) (Demo).zip", "size": 500},
        {"item_id": "P1", "name": "Mario Kart Wii (Europe) (En,Fr,De,Es,It).zip", "size": 2200},
        {"item_id": "P1", "name": "Mario Kart Wii (Europe) (Fr) (Rev 1).zip", "size": 2200},
    ]
    primary, by_key, groups = cat._build_discs(raw)
    # 2 regions stay separate; demo is skipped; USA picks Rev 1 as default; Europe keeps Rev 1 too
    assert len(primary) == 2
    assert len(by_key) == 4
    usa = next(d for d in primary if d.region == "USA")
    eu = next(d for d in primary if d.region == "Europe")
    assert "Rev 1" in usa.version
    assert len(groups[usa.key]) == 2
    assert len(groups[eu.key]) == 2
    cat._discs, cat._by_key, cat._groups = primary, by_key, groups
    vs = cat.variants(usa.key)
    assert len(vs) == 2 and vs[0]["is_default"] and "Recommended" in vs[0]["label"]
    assert not vs[1]["is_default"]
    # When hide_non_retail=False, demos/betas are kept too
    _, all_inc, _ = cat._build_discs(raw, hide_non_retail=False)
    assert len(all_inc) == 5

    # Country-tagged discs sharing the same GameTDB game_id collapse into one group, latest revision first
    raw_same_id = [
        {"item_id": "P1", "name": "Mario Kart Wii (Europe) (En,Fr,De,Es,It).zip", "size": 2200},
        {"item_id": "P1", "name": "Mario Kart Wii (Germany) (En,Fr,De,Es,It) (Rev 1).zip", "size": 2200},
    ]
    p2, _, g2 = cat._build_discs(raw_same_id)
    assert len(p2) == 1 and "Rev 1" in p2[0].version and len(g2[p2[0].key]) == 2


def test_artwork_cover_fallback_builds_icon_and_boot_screens(tmp_path, monkeypatch):
    from PIL import Image
    meta = tmp_path / "meta"
    covers = tmp_path / "covers"
    meta.mkdir()
    covers.mkdir()
    # Seed a cached GameTDB cover and pretend UWUVCI-Images returns None
    cov = Image.new("RGB", (160, 224), (200, 60, 40))
    cov.save(covers / "SOJP41.png", "PNG")
    monkeypatch.setattr(artwork, "_download", lambda gid, name: None)
    disc = discs.Disc(tmp_path / "game.iso", "k", "SOJP41", "Rayman Origins", "Platformer", 1000)
    artwork.write(meta, disc, download=True, cover_cache=covers)
    for name, expected_size in (("iconTex", (128, 128)), ("bootTvTex", (1280, 720)), ("bootDrcTex", (854, 480))):
        tga = meta / f"{name}.tga"
        assert tga.is_file()
        with Image.open(tga) as im:
            assert im.size == expected_size


def test_firmware_already_patched_and_base_zip(store, tmp_path):
    import zipfile
    make_disc.base_title(tmp_path / "base")
    fw = (tmp_path / "base/code/fw.img").read_bytes()
    patched = firmware.patch(fw, "gamepad_cc")
    assert firmware.is_compatible(fw) and firmware.is_compatible(patched)
    # Re-patching an already-patched fw.img succeeds seamlessly
    assert firmware.patch(patched, "gamepad_cc") == patched
    assert not firmware.is_compatible(bytes(100))

    # Build a wrapped base title ZIP and import it
    zpath = tmp_path / "base.zip"
    with zipfile.ZipFile(zpath, "w") as zf:
        for p in (tmp_path / "base").rglob("*"):
            if p.is_file():
                zf.write(p, f"MyBase/{p.relative_to(tmp_path / 'base').as_posix()}")
    store.base_import_zip(zpath)
    assert store.base_ready()

    # Incompatible fw.img is rejected immediately during base_finish()
    bad_zip = tmp_path / "bad.zip"
    (tmp_path / "base/code/fw.img").write_bytes(bytes(100))
    with zipfile.ZipFile(bad_zip, "w") as zf:
        for p in (tmp_path / "base").rglob("*"):
            if p.is_file():
                zf.write(p, p.relative_to(tmp_path / "base").as_posix())
    with pytest.raises(StoreError, match="not compatible"):
        store.base_import_zip(bad_zip)
    assert store.base_ready()  # existing working base stays intact
