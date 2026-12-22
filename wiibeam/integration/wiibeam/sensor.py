"""Diagnostic sensors showing the addresses Wii U consoles use to connect to WiiBeam."""
from __future__ import annotations

from homeassistant.components.sensor import SensorEntity
from homeassistant.config_entries import ConfigEntry
from homeassistant.core import HomeAssistant
from homeassistant.helpers.device_registry import DeviceEntryType, DeviceInfo
from homeassistant.helpers.entity import EntityCategory
from homeassistant.helpers.entity_platform import AddEntitiesCallback
from homeassistant.helpers.network import NoURLAvailableError, get_url

from . import DOMAIN


def _urls(hass: HomeAssistant) -> tuple[str | None, str | None]:
    try:
        local = get_url(hass, allow_external=False, allow_internal=True)
    except NoURLAvailableError:
        local = None
    try:
        external = get_url(hass, allow_external=True, allow_internal=False)
    except NoURLAvailableError:
        external = None
    return local, external


async def async_setup_entry(
    hass: HomeAssistant, entry: ConfigEntry, async_add_entities: AddEntitiesCallback
) -> None:
    local, external = _urls(hass)
    host = entry.data["host"]
    port = entry.data["port"]
    info = DeviceInfo(
        identifiers={(DOMAIN, entry.entry_id)},
        name="WiiBeam",
        entry_type=DeviceEntryType.SERVICE,
        manufacturer="WiiBeam",
    )
    async_add_entities([
        _AddressSensor(entry.entry_id, "local_address", "Home network address", local or "Not set", info),
        _AddressSensor(entry.entry_id, "external_address", "Remote address", external or "Not set", info),
        _AddressSensor(entry.entry_id, "app_host", "App host", f"{host}:{port}", info),
    ])


class _AddressSensor(SensorEntity):
    _attr_has_entity_name = True
    _attr_entity_category = EntityCategory.DIAGNOSTIC
    _attr_icon = "mdi:ip-network"

    def __init__(self, entry_id: str, key: str, name: str, value: str, info: DeviceInfo) -> None:
        self._attr_unique_id = f"{entry_id}_{key}"
        self._attr_name = name
        self._attr_native_value = value
        self._attr_device_info = info
