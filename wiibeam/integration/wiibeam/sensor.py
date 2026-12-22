"""Diagnostic and live conversion status sensors for WiiBeam."""
from __future__ import annotations

from datetime import timedelta
import logging

import aiohttp

from homeassistant.components.sensor import SensorEntity
from homeassistant.config_entries import ConfigEntry
from homeassistant.core import HomeAssistant
from homeassistant.helpers.aiohttp_client import async_get_clientsession
from homeassistant.helpers.device_registry import DeviceEntryType, DeviceInfo
from homeassistant.helpers.entity import EntityCategory
from homeassistant.helpers.entity_platform import AddEntitiesCallback
from homeassistant.helpers.network import NoURLAvailableError, get_url
from homeassistant.helpers.update_coordinator import (
    CoordinatorEntity,
    DataUpdateCoordinator,
    UpdateFailed,
)

from . import DOMAIN

_LOGGER = logging.getLogger(__name__)
SCAN_INTERVAL = timedelta(seconds=15)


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

    async def _fetch_stats() -> dict:
        url = f"http://{host}:{port}/v1/stats"
        try:
            async with async_get_clientsession(hass).get(
                url, timeout=aiohttp.ClientTimeout(total=8)
            ) as resp:
                if resp.status != 200:
                    raise UpdateFailed(f"HTTP {resp.status} from WiiBeam")
                return await resp.json()
        except (aiohttp.ClientError, TimeoutError, ValueError) as err:
            raise UpdateFailed(f"Could not reach WiiBeam: {err}") from err

    coordinator = DataUpdateCoordinator(
        hass,
        _LOGGER,
        name="wiibeam_stats",
        update_method=_fetch_stats,
        update_interval=SCAN_INTERVAL,
    )
    await coordinator.async_refresh()

    async_add_entities([
        _AddressSensor(entry.entry_id, "local_address", "Home network address", local or "Not set", info),
        _AddressSensor(entry.entry_id, "external_address", "Remote address", external or "Not set", info),
        _AddressSensor(entry.entry_id, "app_host", "App host", f"{host}:{port}", info),
        _StatSensor(coordinator, entry.entry_id, "active_game", "Active game", "mdi:nintendo-wiiu", None, info),
        _StatSensor(coordinator, entry.entry_id, "progress", "Conversion progress", "mdi:progress-clock", "%", info),
        _StatSensor(coordinator, entry.entry_id, "queue_count", "Queue count", "mdi:tray-full", None, info),
        _StatSensor(coordinator, entry.entry_id, "ready_count", "Ready packages", "mdi:package-check", None, info),
        _StatSensor(coordinator, entry.entry_id, "free_gb", "Free disk space", "mdi:harddisk", "GB", info),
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


class _StatSensor(CoordinatorEntity, SensorEntity):
    _attr_has_entity_name = True

    def __init__(
        self,
        coordinator: DataUpdateCoordinator,
        entry_id: str,
        key: str,
        name: str,
        icon: str,
        unit: str | None,
        info: DeviceInfo,
    ) -> None:
        super().__init__(coordinator)
        self._key = key
        self._attr_unique_id = f"{entry_id}_{key}"
        self._attr_name = name
        self._attr_icon = icon
        self._attr_native_unit_of_measurement = unit
        self._attr_device_info = info

    @property
    def native_value(self):
        if not self.coordinator.data:
            return None
        return self.coordinator.data.get(self._key)
