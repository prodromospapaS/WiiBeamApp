"""Carries the Wii U app's requests from Home Assistant's own address to the WiiBeam app.

WiiBeam checks the console's key itself, so these requests do not need a Home Assistant login.
Only the console API is reachable here. The admin page stays behind Home Assistant's sign-in.
"""
from __future__ import annotations

import re

import aiohttp
from yarl import URL
from aiohttp import web

from homeassistant.components.http import HomeAssistantView
from homeassistant.config_entries import ConfigEntry
from homeassistant.const import Platform
from homeassistant.core import HomeAssistant
from homeassistant.helpers.aiohttp_client import async_get_clientsession

DOMAIN = "wiibeam"
PLATFORMS = [Platform.SENSOR]
SAFE_PATH = re.compile(r"v1(/(?!\.{1,2}(/|$))[^/\\\x00-\x1f]+)+")
REQUEST_HEADERS = ("Authorization", "Range", "Content-Type", "Content-Length")
RESPONSE_HEADERS = ("Content-Type", "Content-Length", "Content-Range", "Accept-Ranges")
TIMEOUT = aiohttp.ClientTimeout(total=None, sock_connect=10, sock_read=120)


async def async_setup_entry(hass: HomeAssistant, entry: ConfigEntry) -> bool:
    first = DOMAIN not in hass.data
    hass.data[DOMAIN] = (entry.data["host"], entry.data["port"])
    if first:
        hass.http.register_view(WiiBeamView)
    await hass.config_entries.async_forward_entry_setups(entry, PLATFORMS)
    return True


async def async_unload_entry(hass: HomeAssistant, entry: ConfigEntry) -> bool:
    unloaded = await hass.config_entries.async_unload_platforms(entry, PLATFORMS)
    if unloaded:
        hass.data[DOMAIN] = None    # views cannot be removed, so the view answers 503 from now on
    return unloaded


class WiiBeamView(HomeAssistantView):
    url = "/api/wiibeam/{path:.+}"
    name = "api:wiibeam"
    requires_auth = False

    async def _forward(self, request: web.Request, path: str) -> web.StreamResponse:
        hass = request.app["hass"]
        target = hass.data.get(DOMAIN)
        if not target:
            return web.Response(status=503, text="WiiBeam is not set up.")
        if not SAFE_PATH.fullmatch(path):
            return web.Response(status=404)
        host, port = target
        headers = {h: request.headers[h] for h in REQUEST_HEADERS if h in request.headers}
        headers["Accept-Encoding"] = "identity"
        body = request.content if request.body_exists else None
        try:
            async with async_get_clientsession(hass).request(
                    request.method, URL.build(scheme="http", host=host, port=port, path=f"/{path}"),
                    headers=headers, data=body, timeout=TIMEOUT, allow_redirects=False) as answer:
                response = web.StreamResponse(status=answer.status, headers={
                    h: answer.headers[h] for h in RESPONSE_HEADERS if h in answer.headers})
                response.headers["Cache-Control"] = "no-store"
                await response.prepare(request)
                async for chunk in answer.content.iter_chunked(1024 * 1024):
                    await response.write(chunk)
                await response.write_eof()
                return response
        except (aiohttp.ClientConnectorError, TimeoutError):
            return web.Response(status=502, text="The WiiBeam app is not running.")

    get = post = put = delete = _forward
