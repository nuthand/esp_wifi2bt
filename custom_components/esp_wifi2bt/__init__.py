"""ESP Bluetooth Audio Streamer: an ESP32 Bluetooth audio bridge for Home Assistant and Music Assistant.

The firmware announces its sensors, buttons and sliders through MQTT discovery. This integration adds what discovery
cannot do (see docs/PROTOCOL.md, section 7): the media player Music Assistant plays to, choosing a speaker to pair
with, the speaker's buttons acting on Music Assistant, Logbook entries, and a warning when firmware and integration
do not match.
"""
from __future__ import annotations

from homeassistant.components import mqtt
from homeassistant.config_entries import ConfigEntry
from homeassistant.const import Platform
from homeassistant.core import HomeAssistant
from homeassistant.exceptions import ConfigEntryNotReady

from .const import CONF_BASE_TOPIC
from .device import EspWifi2BtDevice

PLATFORMS = [Platform.MEDIA_PLAYER, Platform.SELECT, Platform.UPDATE]

type EspWifi2BtConfigEntry = ConfigEntry[EspWifi2BtDevice]


async def async_setup_entry(hass: HomeAssistant, entry: EspWifi2BtConfigEntry) -> bool:
    """Set up one unit from a config entry."""
    if not await mqtt.async_wait_for_mqtt_client(hass):
        raise ConfigEntryNotReady("MQTT is not available")

    device = EspWifi2BtDevice(hass, entry)
    await device.async_start()
    entry.runtime_data = device

    await hass.config_entries.async_forward_entry_setups(entry, PLATFORMS)
    device.async_link_entities()
    entry.async_on_unload(entry.add_update_listener(_async_options_updated))
    return True


async def async_unload_entry(hass: HomeAssistant, entry: EspWifi2BtConfigEntry) -> bool:
    """Unload a unit."""
    unloaded = await hass.config_entries.async_unload_platforms(entry, PLATFORMS)
    if unloaded:
        await entry.runtime_data.async_stop()
    return unloaded


async def _async_options_updated(hass: HomeAssistant, entry: EspWifi2BtConfigEntry) -> None:
    """Reload when the options changed (for example the Music Assistant player) or the unit moved to another prefix.

    Home Assistant also calls update listeners for other changes to the entry. Every retained "version" message of
    a unit starts a discovery flow, which ends as "already configured" but still records the discovery on the entry;
    reloading for that would restart the integration for nothing.
    """
    if (
        dict(entry.options) != entry.runtime_data.options_at_setup
        or entry.data[CONF_BASE_TOPIC] != entry.runtime_data.base
    ):
        await hass.config_entries.async_reload(entry.entry_id)
