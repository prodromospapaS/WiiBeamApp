"""HTTP servers: the admin page (Home Assistant ingress only) and the API the Wii U app uses."""
from __future__ import annotations

import asyncio
import io
import json
import logging
import os
import re
import shutil
import urllib.request
from pathlib import Path

from aiohttp import web

from . import __version__, archive, artwork, discs
from .firmware import DEFAULT_MODE, MODES
from .integration import Integration
from .jobs import JobQueue
from .store import Store, StoreError

log = logging.getLogger(__name__)
INGRESS_PROXY = "172.30.32.2"
MAX_BASE_FILE = 512 * 1024 * 1024
STORE, JOBS = web.AppKey("store", Store), web.AppKey("jobs", JobQueue)
INTEGRATION, ALLOW = web.AppKey("integration", Integration), web.AppKey("allow", object)
HERE = Path(__file__).parent


@web.middleware
async def errors(request: web.Request, handler):
    try:
        return await handler(request)
    except StoreError as e:
        return web.json_response({"error": str(e)}, status=400)
    except (json.JSONDecodeError, UnicodeDecodeError, KeyError, TypeError, AttributeError, ValueError):
        return web.json_response({"error": "The request was not understood."}, status=400)


# -- Console API ---------------------------------------------------------------
# Lists are tab-separated lines, which keeps the Wii U app free of a JSON parser.

@web.middleware
async def console_auth(request: web.Request, handler):
    if request.path in ("/v1/hello", "/v1/pair", "/v1/stats", "/v1/speedtest"):
        return await handler(request)
    scheme, _, token = request.headers.get("Authorization", "").partition(" ")
    if scheme != "Bearer" or not token or not request.app[STORE].authenticate(token):
        return web.json_response({"error": "This console is not paired."}, status=401)
    return await handler(request)


def tsv(*rows) -> web.Response:
    return web.Response(text="".join("\t".join(re.sub(r"[\t\r\n]+", " ", str(c)) for c in r) + "\n" for r in rows))


async def speedtest(request):
    """Stream 16 MB from RAM (zero disk) to diagnose raw LAN transfer speed."""
    total = 16 * 1024 * 1024
    chunk = b"\0" * (256 * 1024)
    resp = web.StreamResponse(status=200, headers={
        "Content-Type": "application/octet-stream",
        "Content-Length": str(total),
        "Cache-Control": "no-store",
    })
    await resp.prepare(request)
    for _ in range(total // len(chunk)):
        await resp.write(chunk)
    await resp.write_eof()
    return resp


async def hello(_):
    return tsv(("wiibeam", __version__))


async def pair(request):
    body = await request.json()
    return tsv(("token", request.app[STORE].pair(str(body["code"]), str(body.get("name", "")))))


async def status(request):
    store = request.app[STORE]
    return tsv(("base", int(store.base_ready())), ("keys", int(store.keys() is not None)))


async def put_keys(request):
    request.app[STORE].set_keys(await request.json())
    return tsv(("ok",))


async def base_begin(request):
    request.app[STORE].base_begin()
    return tsv(("ok",))


async def base_file(request):
    target = request.app[STORE].base_target(request.match_info["name"])
    size = 0
    with target.open("wb") as f:
        async for chunk in request.content.iter_chunked(256 * 1024):
            size += len(chunk)
            if size > MAX_BASE_FILE:
                raise StoreError("This base title file is too large.")
            f.write(chunk)
    if request.content_length is not None and size != request.content_length:
        raise StoreError("The upload was interrupted.")
    return tsv(("ok", size))


async def base_finish(request):
    request.app[STORE].base_finish()
    return tsv(("ok",))


async def games(request):
    found, _ = await asyncio.to_thread(request.app[JOBS].all_discs, True)
    return tsv(*((d.key, d.game_id, d.size, d.title, d.genre, d.to_dict()["format"]) for d in found))


async def game_variants(request):
    key = request.match_info["key"]
    variants = await asyncio.to_thread(request.app[JOBS].archive.variants, key)
    if not variants:
        return tsv()
    return tsv(*((v["key"], v["size"], int(v["is_default"]), v["label"]) for v in variants))


async def cover(request):
    game_id = request.match_info["id"]
    if not request.app[JOBS].download_artwork:
        raise web.HTTPNotFound
    path = await asyncio.to_thread(artwork.cover, game_id, request.app[STORE].data / "covers")
    if not path:
        raise web.HTTPNotFound
    return web.FileResponse(path, headers={"Cache-Control": "public, max-age=604800"})


async def modes(_):
    return tsv(*((k, int(k == DEFAULT_MODE), v) for k, v in MODES.items()))


def job_row(j):
    return j.id, j.status, int(j.progress * 100), j.game_id, j.title, j.detail


async def job_add(request):
    body = await request.json()
    job = await asyncio.to_thread(request.app[JOBS].add, str(body["game"]), str(body["mode"]))
    return tsv(job_row(job))


async def job_list(request):
    return tsv(*map(job_row, request.app[JOBS].list()))


async def job_get(request):
    return tsv(job_row(request.app[JOBS].get(request.match_info["id"])))


async def job_delete(request):
    await asyncio.to_thread(request.app[JOBS].remove, request.match_info["id"])
    return tsv(("ok",))


async def job_pause(request):
    job = await asyncio.to_thread(request.app[JOBS].pause, request.match_info["id"])
    return tsv(job_row(job))


async def job_resume(request):
    job = await asyncio.to_thread(request.app[JOBS].resume, request.match_info["id"])
    return tsv(job_row(job))


async def stats(request):
    return web.json_response(await asyncio.to_thread(request.app[JOBS].stats))


async def game_meta(request):
    gid = request.match_info["id"]
    if not request.app[JOBS].download_artwork:
        return tsv(("players", ""), ("synopsis", ""))
    data = await asyncio.to_thread(artwork.metadata, gid, request.app[STORE].data / "covers")
    return tsv(("players", data.get("players", "")), ("synopsis", data.get("synopsis", "")))


async def job_files(request):
    job = request.app[JOBS].get(request.match_info["id"])
    if job.status != "ready":
        raise StoreError("This game is not ready yet.")
    return tsv(*((f["name"], f["size"], f["sha256"]) for f in job.manifest))


async def job_file(request):
    job, name = request.app[JOBS].get(request.match_info["id"]), request.match_info["name"]
    if job.status != "ready" or name not in {f["name"] for f in job.manifest}:
        raise web.HTTPNotFound
    return web.FileResponse(request.app[STORE].packages / job.id / name)     # supports Range, so resumes work


def console_app(store: Store, jobs: JobQueue) -> web.Application:
    app = web.Application(middlewares=[errors, console_auth], client_max_size=64 * 1024)
    app[STORE], app[JOBS] = store, jobs
    app.add_routes([
        web.get("/v1/hello", hello), web.get("/v1/speedtest", speedtest), web.post("/v1/pair", pair), web.get("/v1/status", status),
        web.post("/v1/keys", put_keys), web.post("/v1/base", base_begin),
        web.put("/v1/base/{name:.+}", base_file), web.post("/v1/base-finish", base_finish),
        web.get("/v1/games", games), web.get("/v1/games/{key}/variants", game_variants), web.get("/v1/modes", modes),
        web.get("/v1/covers/{id:[A-Z0-9]{6}}", cover),
        web.get("/v1/meta/{id:[A-Z0-9]{6}}", game_meta),
        web.get("/v1/stats", stats),
        web.get("/v1/jobs", job_list), web.post("/v1/jobs", job_add), web.get("/v1/jobs/{id}", job_get),
        web.post("/v1/jobs/{id}/pause", job_pause), web.post("/v1/jobs/{id}/resume", job_resume),
        web.delete("/v1/jobs/{id}", job_delete), web.get("/v1/jobs/{id}/files", job_files),
        web.get("/v1/jobs/{id}/files/{name}", job_file)])
    return app


# -- Admin page ----------------------------------------------------------------

@web.middleware
async def ingress_only(request: web.Request, handler):
    if request.app[ALLOW] and request.remote != request.app[ALLOW]:
        raise web.HTTPForbidden(text="Open WiiBeam from the Home Assistant sidebar.")
    # A custom header cannot be sent cross-site without CORS approval, which this server never gives.
    if request.method != "GET" and request.headers.get("X-WiiBeam") != "1":
        raise web.HTTPForbidden
    return await handler(request)


async def index(_):
    return web.FileResponse(HERE / "web/index.html", headers={"Cache-Control": "no-cache"})


_local_url_cache: str | None = None


def _local_url() -> str:
    """Return Home Assistant's direct LAN IP URL via Supervisor (never Nabu Casa)."""
    global _local_url_cache
    if _local_url_cache is not None:
        return _local_url_cache
    token = os.environ.get("SUPERVISOR_TOKEN")
    if not token:
        return ""
    try:
        req = urllib.request.Request(
            "http://supervisor/network/info",
            headers={"Authorization": f"Bearer {token}"},
        )
        with urllib.request.urlopen(req, timeout=3) as r:
            data = json.loads(r.read().decode("utf-8"))
        candidates: list[str] = []
        for iface in (data.get("data") or {}).get("interfaces") or []:
            for addr in ((iface.get("ipv4") or {}).get("address") or []):
                ip = str(addr).split("/", 1)[0].strip()
                if ip and not ip.startswith(("127.", "172.30.", "169.254.")):
                    if iface.get("primary"):
                        _local_url_cache = f"http://{ip}:8123"
                        return _local_url_cache
                    candidates.append(ip)
        if candidates:
            _local_url_cache = f"http://{candidates[0]}:8123"
            return _local_url_cache
    except (OSError, ValueError, KeyError, TypeError) as e:
        log.debug("Could not determine Home Assistant LAN IP: %s", e)
    return ""


async def overview(request):
    store, jobs = request.app[STORE], request.app[JOBS]
    found, problems = await asyncio.to_thread(jobs.local_and_remote_discs)
    if store.archive_config().get("enabled"):
        jobs.archive.trigger_refresh()
    local_url = await asyncio.to_thread(_local_url)
    direct_url = re.sub(r":\d+$", ":8098", local_url) if local_url else ""
    return web.json_response({
        "version": __version__, "base": store.base_ready(), "keys": store.keys() is not None,
        "integration": request.app[INTEGRATION].installed(), "remote_ready": request.app[INTEGRATION].current(),
        "remote_library": store.remote_library(), "archive": jobs.archive.status(),
        "local_url": local_url, "direct_url": direct_url,
        "consoles": store.consoles(), "games": [d.to_dict() for d in found], "problems": problems,
        "modes": MODES, "jobs": [j.public() for j in jobs.list()], "free": shutil.disk_usage(store.packages).free})


async def qr_code(request):
    """Render a high-contrast QR code PNG locally for the Wii U GamePad camera scanner."""
    text = request.query.get("text", "").strip()
    if not text or len(text) > 300:
        raise StoreError("Invalid QR code text.")
    def _make_png() -> bytes:
        import qrcode
        qr = qrcode.QRCode(
            error_correction=qrcode.constants.ERROR_CORRECT_M,
            box_size=10,
            border=4,
        )
        qr.add_data(text)
        qr.make(fit=True)
        img = qr.make_image(fill_color="black", back_color="white")
        buf = io.BytesIO()
        img.save(buf, format="PNG")
        return buf.getvalue()
    png = await asyncio.to_thread(_make_png)
    return web.Response(body=png, content_type="image/png", headers={"Cache-Control": "no-store"})


async def new_code(request):
    return web.json_response(request.app[STORE].new_code())


async def console_delete(request):
    request.app[STORE].remove_console(request.match_info["id"])
    return web.json_response({})


async def install_integration(request):
    await asyncio.to_thread(request.app[INTEGRATION].install)
    return web.json_response({})


async def base_import(request):
    await asyncio.to_thread(request.app[STORE].base_import)
    return web.json_response({})


async def base_upload(request):
    """Accept a user-supplied base title .zip (code/content/meta), validate fw.img immediately."""
    store = request.app[STORE]
    tmp = store.data / "base_upload.zip"
    size = 0
    try:
        with tmp.open("wb") as f:
            async for chunk in request.content.iter_chunked(256 * 1024):
                size += len(chunk)
                if size > 512 * 1024 * 1024:
                    raise StoreError("The base title archive is too large.")
                f.write(chunk)
        await asyncio.to_thread(store.base_import_zip, tmp)
    finally:
        tmp.unlink(missing_ok=True)
    return web.json_response({})


async def set_remote_library(request):
    body = await request.json()
    request.app[STORE].set_remote_library(str(body.get("url", "")))
    return web.json_response({})


async def archive_games(request):
    q = request.query.get("q", "")
    region = request.query.get("region", "")
    genre = request.query.get("genre", "")
    limit = max(1, min(200, int(request.query.get("limit", "50"))))
    offset = max(0, int(request.query.get("offset", "0")))
    data = await asyncio.to_thread(request.app[JOBS].archive.search, q, region, genre, limit, offset)
    return web.json_response(data)


async def archive_variants(request):
    key = request.match_info["key"]
    variants = await asyncio.to_thread(request.app[JOBS].archive.variants, key)
    return web.json_response({"variants": variants})


async def archive_config(request):
    body = await request.json()
    store, jobs = request.app[STORE], request.app[JOBS]
    enabled = body["enabled"] if "enabled" in body else None
    items = body["items"] if "items" in body else None
    regions = body["regions"] if "regions" in body else None
    auto_delete_days = body["auto_delete_days"] if "auto_delete_days" in body else None
    speed_limit_kbps = body["speed_limit_kbps"] if "speed_limit_kbps" in body else None
    notify_enabled = body["notify_enabled"] if "notify_enabled" in body else None
    hide_non_retail = body["hide_non_retail"] if "hide_non_retail" in body else None
    cfg = store.set_archive_settings(
        enabled=enabled, items=items, regions=regions,
        auto_delete_days=auto_delete_days, speed_limit_kbps=speed_limit_kbps,
        notify_enabled=notify_enabled, hide_non_retail=hide_non_retail,
    )
    if hide_non_retail is not None:
        await asyncio.to_thread(jobs.archive.rebuild_from_cache)
    if auto_delete_days is not None:
        jobs.cleanup_expired()
    if cfg.get("enabled"):
        jobs.archive.trigger_refresh(force=items is not None)
    return web.json_response(jobs.archive.status())


async def archive_refresh(request):
    jobs = request.app[JOBS]
    await asyncio.to_thread(jobs.archive.refresh, True)
    return web.json_response(jobs.archive.status())


async def archive_login(request):
    body = await request.json()
    store, jobs = request.app[STORE], request.app[JOBS]
    await asyncio.to_thread(archive.login, store, str(body.get("email", "")), str(body.get("password", "")))
    return web.json_response(jobs.archive.status())


async def archive_cookies(request):
    body = await request.json()
    store, jobs = request.app[STORE], request.app[JOBS]
    await asyncio.to_thread(archive.apply_cookie_string, store, str(body.get("cookies", "")))
    return web.json_response(jobs.archive.status())


async def archive_logout(request):
    request.app[STORE].clear_archive_credentials()
    return web.json_response(request.app[JOBS].archive.status())


async def archive_verify(request):
    store, jobs = request.app[STORE], request.app[JOBS]
    discs_list, _ = jobs.archive.discs(wait_if_empty=False)
    sample = discs_list[0] if discs_list else None
    ok, message = await asyncio.to_thread(
        archive.verify_access, store.archive_config(), sample, jobs.archive.download_base
    )
    return web.json_response({"ok": ok, "message": message})


def _game_path(store: Store, name: str) -> Path:
    if not name or Path(name).name != name or "\\" in name or name.startswith("."):
        raise StoreError("Invalid file name.")
    if Path(name).suffix.lower() not in discs.EXTENSIONS:
        raise StoreError("Only .iso, .wbfs, .rvz and .wia files can be added.")
    return store.games / name


async def upload(request):
    """Append one chunk. Small chunks get through proxies that limit request size, and can be retried."""
    target = _game_path(request.app[STORE], request.match_info["name"])
    offset, total = int(request.query["offset"]), int(request.query["total"])
    part = target.with_name(f".{target.name}.part")
    if target.exists():
        raise StoreError("A game with this file name is already in the library.")
    data = await request.read()
    if offset == 0:
        if shutil.disk_usage(target.parent).free < total + 1024 ** 3:
            raise StoreError("There is not enough free space for this game.")
        part.write_bytes(b"")
    if not part.exists() or part.stat().st_size < offset or offset + len(data) > total:
        raise StoreError("The upload got out of step. Start it again.")
    with part.open("r+b") as f:
        f.seek(offset)
        f.write(data)
        f.truncate()
    if offset + len(data) == total:
        try:
            discs.read_header(part)
        except discs.DiscError:
            part.unlink()
            raise StoreError("This file is not a Wii disc image.") from None
        os.replace(part, target)
    return web.json_response({"received": offset + len(data)})


async def admin_job_add(request):
    body = await request.json()
    job = await asyncio.to_thread(request.app[JOBS].add, str(body["game"]), str(body["mode"]))
    return web.json_response(job.public())


async def admin_job_delete(request):
    await asyncio.to_thread(request.app[JOBS].remove, request.match_info["id"])
    return web.json_response({})


async def admin_job_pause(request):
    job = await asyncio.to_thread(request.app[JOBS].pause, request.match_info["id"])
    return web.json_response(job.public())


async def admin_job_resume(request):
    job = await asyncio.to_thread(request.app[JOBS].resume, request.match_info["id"])
    return web.json_response(job.public())


def admin_app(store: Store, jobs: JobQueue, integration, allow: str | None = INGRESS_PROXY) -> web.Application:
    app = web.Application(middlewares=[errors, ingress_only], client_max_size=16 * 1024 ** 2)
    app[STORE], app[JOBS] = store, jobs
    app[ALLOW], app[INTEGRATION] = allow, integration
    app.add_routes([
        web.get("/", index), web.get("/api/overview", overview), web.get("/api/qr", qr_code),
        web.get("/api/covers/{id:[A-Z0-9]{6}}", cover), web.post("/api/code", new_code),
        web.delete("/api/consoles/{id}", console_delete), web.post("/api/integration", install_integration),
        web.post("/api/base-import", base_import), web.post("/api/base-upload", base_upload),
        web.post("/api/remote-library", set_remote_library),
        web.get("/api/archive/games", archive_games), web.get("/api/archive/variants/{key}", archive_variants),
        web.post("/api/archive/config", archive_config),
        web.post("/api/archive/refresh", archive_refresh), web.post("/api/archive/login", archive_login),
        web.post("/api/archive/cookies", archive_cookies), web.post("/api/archive/logout", archive_logout),
        web.post("/api/archive/verify", archive_verify),
        web.put("/api/upload/{name}", upload), web.post("/api/jobs", admin_job_add),
        web.post("/api/jobs/{id}/pause", admin_job_pause), web.post("/api/jobs/{id}/resume", admin_job_resume),
        web.delete("/api/jobs/{id}", admin_job_delete)])
    return app
