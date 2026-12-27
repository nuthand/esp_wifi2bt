"""The "Firmware" update entity: shows when a newer firmware is available and installs it on request.

Sources and the hand-over to the unit are in firmware.py. Nothing is installed automatically: Home Assistant only
shows the update, the owner presses Install. A unit with firmware older than 0.5.0 cannot update itself; the entity
then shows the new version but offers no Install button (flash once over USB).
"""
from __future__ import annotations

import asyncio
from datetime import timedelta
import logging
import time
from typing import Any

from homeassistant.components import network
from homeassistant.components.update import UpdateDeviceClass, UpdateEntity, UpdateEntityFeature
from homeassistant.config_entries import ConfigEntry
from homeassistant.core import HomeAssistant, callback
from homeassistant.exceptions import HomeAssistantError
from homeassistant.helpers.entity_platform import AddEntitiesCallback

from .const import CONF_UPDATE_PORT, DEFAULT_UPDATE_PORT
from .device import EspWifi2BtDevice
from .firmware import (
    FirmwareRelease,
    ImageServer,
    async_fetch_github_release,
    async_load_image,
    local_folder,
    newest,
    scan_local_folder,
    version_key,
)

_LOGGER = logging.getLogger(__name__)

SCAN_INTERVAL = timedelta(minutes=5)        # the local folder; GitHub is asked less often
GITHUB_INTERVAL_S = 6 * 3600
INSTALL_TIMEOUT_S = 600                     # download, write, restart, trial start


async def async_setup_entry(
    hass: HomeAssistant, entry: ConfigEntry, async_add_entities: AddEntitiesCallback
) -> None:
    async_add_entities([FirmwareUpdate(entry.runtime_data)])


class FirmwareUpdate(UpdateEntity):
    """Firmware of one unit."""

    _attr_has_entity_name = False
    _attr_should_poll = True
    _attr_device_class = UpdateDeviceClass.FIRMWARE

    def __init__(self, device: EspWifi2BtDevice) -> None:
        self._device = device
        self._attr_name = f"{device.display_name} Firmware"
        self._attr_unique_id = f"{device.device_id}_firmware"
        self._candidates: list[FirmwareRelease] = []
        self._release: FirmwareRelease | None = None
        self._github: FirmwareRelease | None = None
        self._github_checked: float | None = None
        self._installing = False
        self._check_lock = asyncio.Lock()       # checks run one at a time, so an older result never wins

    async def async_added_to_hass(self) -> None:
        self.async_on_remove(self._device.async_add_listener(self._handle_update))
        self.hass.async_create_background_task(self.async_update_ha_state(True), "esp_wifi2bt firmware check")

    @callback
    def _handle_update(self) -> None:
        self.async_write_ha_state()

    # ---- state ------------------------------------------------------------------------------
    @property
    def available(self) -> bool:
        return self._device.online          # also when the protocol does not fit: an update is the way out

    @property
    def supported_features(self) -> UpdateEntityFeature:
        if self._device.supports_ota:
            return UpdateEntityFeature.INSTALL | UpdateEntityFeature.PROGRESS | UpdateEntityFeature.RELEASE_NOTES
        return UpdateEntityFeature.RELEASE_NOTES

    @property
    def installed_version(self) -> str | None:
        return self._device.firmware

    @property
    def latest_version(self) -> str | None:
        installed = self._device.firmware
        if self._release is None:
            return installed
        new, cur = version_key(self._release.version), version_key(installed or "")
        if installed and cur is not None and new is not None and new <= cur:
            return installed                    # running something newer (an own build): nothing to offer
        return self._release.version

    @property
    def in_progress(self) -> bool:
        return self._installing

    @property
    def update_percentage(self) -> int | None:
        if not self._installing:
            return None
        if self._device.ota.get("state") == "downloading":
            return max(0, min(100, int(self._device.ota.get("progress", 0))))
        return None

    @property
    def release_summary(self) -> str | None:
        if self._release is None:
            return None
        text = "Own build from the esp_wifi2bt folder." if self._release.origin == "local" else "Release from GitHub."
        if not self._device.supports_ota:
            text += " This unit's firmware cannot update itself yet: flash 0.5.0 or newer once over USB."
        return text[:255]

    @property
    def release_url(self) -> str | None:
        return self._release.release_url if self._release else None

    async def async_release_notes(self) -> str | None:
        return self._release.notes if self._release else None

    # ---- checking for new firmware ------------------------------------------------------------------
    async def async_update(self) -> None:
        async with self._check_lock:
            await self._async_check()

    async def _async_check(self) -> None:
        now = time.monotonic()
        if self._github_checked is None or now - self._github_checked > GITHUB_INTERVAL_S:
            self._github_checked = now
            self._github = await async_fetch_github_release(self.hass)
        local = await self.hass.async_add_executor_job(scan_local_folder, local_folder(self.hass))
        self._candidates = local + ([self._github] if self._github else [])
        self._release = newest(self._candidates)

    def _update_port(self) -> int:
        """The port from the integration's options (Firmware updates)."""
        return int(self._device.entry.options.get(CONF_UPDATE_PORT, DEFAULT_UPDATE_PORT))

    # ---- installing -----------------------------------------------------------------------------
    async def async_install(self, version: str | None, backup: bool, **kwargs: Any) -> None:
        device = self._device
        if not device.supports_ota:
            raise HomeAssistantError("This firmware cannot update itself: flash 0.5.0 or newer once over USB")
        release = self._release
        if version is not None:
            release = next((r for r in self._candidates if r.version == version), None)
        if release is None:
            raise HomeAssistantError(f"No firmware {version or ''} to install".replace("  ", " "))

        self._installing = True
        self.async_write_ha_state()
        server: ImageServer | None = None
        remove_listener = None
        try:
            data, sha = await async_load_image(self.hass, release)
            port = int(self._update_port())
            server = ImageServer(data, port)
            await server.async_start()
            host = await network.async_get_source_ip(self.hass)

            loop = asyncio.get_running_loop()
            done: asyncio.Future[None] = loop.create_future()
            old_firmware = device.firmware
            progress = {"rebooting": False, "offline": False, "seq": None}

            @callback
            def watch() -> None:
                if done.done():
                    return
                state = device.ota.get("state")
                if state == "failed":
                    done.set_exception(HomeAssistantError(f"The unit reported: {device.ota.get('error') or 'update failed'}"))
                    return
                if state == "rebooting":
                    progress["rebooting"] = True
                if not progress["rebooting"] and not device.online:
                    done.set_exception(HomeAssistantError(
                        "The unit went offline during the update; it keeps its old firmware"))
                    return
                if progress["rebooting"]:
                    if not device.online:
                        progress["offline"] = True
                    elif progress["offline"] and progress["seq"] is None:
                        progress["seq"] = device.version_seq          # back: wait for its version message
                    if device.firmware != old_firmware:
                        done.set_result(None)
                        return
                    if progress["seq"] is not None and device.version_seq > progress["seq"]:
                        if release.version.lstrip("vV") == (old_firmware or ""):
                            done.set_result(None)                     # the same version again: fine
                        else:
                            done.set_exception(HomeAssistantError(
                                f"The unit came back with its old firmware {old_firmware}: the new one did not "
                                "start properly and the unit went back to the old one"))
                        return
                self.async_write_ha_state()                           # progress bar

            remove_listener = device.async_add_listener(watch)
            device.ota = {"state": "sent", "progress": 0, "error": ""}   # only answers to this command count
            await device.async_publish_cmd(f"ota {server.url(host)} {len(data)} {sha}")
            _LOGGER.info("%s: firmware %s offered at %s", device.device_id, release.version, server.url(host))
            try:
                async with asyncio.timeout(INSTALL_TIMEOUT_S):
                    await done
            except TimeoutError as err:
                raise HomeAssistantError("The unit did not finish the update within 10 minutes") from err
        finally:
            if remove_listener is not None:
                remove_listener()
            if server is not None:
                await server.async_stop()
            self._installing = False
            self.async_write_ha_state()
