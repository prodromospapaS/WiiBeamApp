"""Setup: found automatically through the WiiBeam app, or entered by hand."""
from __future__ import annotations

import aiohttp
import voluptuous as vol

from homeassistant.config_entries import ConfigFlow
from homeassistant.helpers.aiohttp_client import async_get_clientsession
from homeassistant.helpers.network import NoURLAvailableError, get_url

DOMAIN = "wiibeam"


def _ha_address(hass) -> str:
    try:
        external = get_url(hass, allow_external=True, allow_internal=False)
    except NoURLAvailableError:
        external = None
    try:
        local = get_url(hass, allow_external=False, allow_internal=True)
    except NoURLAvailableError:
        local = None
    parts = [p for p in (external, local) if p]
    return " or ".join(dict.fromkeys(parts)) if parts else "your Home Assistant address"


class WiiBeamFlow(ConfigFlow, domain=DOMAIN):
    VERSION = 1

    def __init__(self) -> None:
        self._found: dict = {}

    async def _answers(self, data: dict) -> bool:
        try:
            async with async_get_clientsession(self.hass).get(
                    f"http://{data['host']}:{data['port']}/v1/hello", timeout=aiohttp.ClientTimeout(total=10)) as r:
                return r.status == 200 and (await r.text()).startswith("wiibeam\t")
        except (aiohttp.ClientError, TimeoutError, ValueError):
            return False

    async def async_step_hassio(self, discovery_info):
        self._found = {"host": discovery_info.config["host"], "port": discovery_info.config["port"]}
        await self.async_set_unique_id(DOMAIN)
        self._abort_if_unique_id_configured(updates=self._found)
        return await self.async_step_confirm()

    async def async_step_confirm(self, user_input=None):
        placeholders = {
            "host": f"{self._found.get('host', 'local-wiibeam')}:{self._found.get('port', 8098)}",
            "url": _ha_address(self.hass),
        }
        if user_input is None:
            return self.async_show_form(step_id="confirm", description_placeholders=placeholders)
        if not await self._answers(self._found):
            return self.async_show_form(
                step_id="confirm", errors={"base": "cannot_connect"}, description_placeholders=placeholders
            )
        return self.async_create_entry(title="WiiBeam", data=self._found)

    async def async_step_user(self, user_input=None):
        errors = {}
        if user_input is not None:
            if await self._answers(user_input):
                await self.async_set_unique_id(DOMAIN)
                self._abort_if_unique_id_configured()
                return self.async_create_entry(title="WiiBeam", data=user_input)
            errors["base"] = "cannot_connect"
        return self.async_show_form(
            step_id="user",
            errors=errors,
            description_placeholders={"url": _ha_address(self.hass)},
            data_schema=vol.Schema({
                vol.Required("host", default="local-wiibeam"): str,
                vol.Required("port", default=8098): int,
            }),
        )
