from __future__ import annotations

import asyncio
import json
import logging
import os
import urllib.request
from pathlib import Path

from aiohttp import web

from .integration import Integration
from .jobs import JobQueue
from .store import Store, read_json
from .web import INGRESS_PROXY, admin_app, console_app

ADMIN_PORT, CONSOLE_PORT = 8099, 8098
log = logging.getLogger("wiibeam")


def announce() -> None:
    """Tell Home Assistant where the console API is, so the integration sets itself up."""
    token = os.environ.get("SUPERVISOR_TOKEN")
    if not token:
        return
    body = json.dumps({"service": "wiibeam", "config": {"host": os.uname().nodename, "port": CONSOLE_PORT}}).encode()
    request = urllib.request.Request("http://supervisor/discovery", body, {
        "Authorization": f"Bearer {token}", "Content-Type": "application/json"})
    try:
        urllib.request.urlopen(request, timeout=10).close()
    except OSError as e:
        log.warning("Home Assistant was not notified; add the integration by hand: %s", e)


async def main() -> None:
    logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s %(message)s")
    data = Path(os.environ.get("WIIBEAM_DATA", "/data"))
    store = Store(data, Path(os.environ.get("WIIBEAM_SHARE", "/share/wiibeam")), archive_default_enabled=True)
    options = read_json(data / "options.json", {})
    jobs = JobQueue(store, options.get("download_artwork", True))
    jobs.archive.trigger_refresh()
    integration = Integration(Path("/opt/integration/wiibeam"), Path("/homeassistant"))
    allow = None if os.environ.get("WIIBEAM_DEV") == "1" else INGRESS_PROXY
    for app, port in ((admin_app(store, jobs, integration, allow), ADMIN_PORT), (console_app(store, jobs), CONSOLE_PORT)):
        runner = web.AppRunner(app, access_log=None)
        await runner.setup()
        await web.TCPSite(runner, "0.0.0.0", port).start()
    await asyncio.to_thread(announce)
    log.info("WiiBeam is ready")
    await asyncio.Event().wait()


asyncio.run(main())
