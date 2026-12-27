"""The "Choose speaker" select: pick a speaker found by the last scan and pair with it.

Flow: press the "Pair new speaker" button (made by MQTT discovery), wait until the Pairing sensor says "ready", then
choose a speaker here. The list holds the speakers paired before (<base>/known) and the ones the last scan found
(<base>/pairing/devices). A speaker paired before can be chosen without a scan: the unit connects by address, which
works while the speaker still knows it.
"""
from __future__ import annotations

from homeassistant.components.select import SelectEntity
from homeassistant.config_entries import ConfigEntry
from homeassistant.core import HomeAssistant, callback
from homeassistant.helpers.entity_platform import AddEntitiesCallback

from .const import PICK_PLACEHOLDER
from .device import EspWifi2BtDevice


async def async_setup_entry(
    hass: HomeAssistant, entry: ConfigEntry, async_add_entities: AddEntitiesCallback
) -> None:
    async_add_entities([ChooseSpeakerSelect(entry.runtime_data)])


def _label(item: dict) -> str:
    """"Headphones (00:1b:66:aa:bb:02)", or just the address for a device without a name."""
    name = item.get("name") or ""
    return f"{name} ({item['addr']})" if name else item["addr"]


class ChooseSpeakerSelect(SelectEntity):
    """Starts the pairing with the chosen speaker."""

    _attr_should_poll = False
    _attr_has_entity_name = False
    _attr_icon = "mdi:bluetooth-audio"

    def __init__(self, device: EspWifi2BtDevice) -> None:
        self._device = device
        self._attr_name = f"{device.display_name} Choose speaker"
        self._attr_unique_id = f"{device.device_id}_choose_speaker"

    async def async_added_to_hass(self) -> None:
        self.async_on_remove(self._device.async_add_listener(self._handle_update))

    @callback
    def _handle_update(self) -> None:
        self.async_write_ha_state()

    @property
    def available(self) -> bool:
        return self._device.available

    def _choices(self) -> list[dict]:
        """Speakers paired before come first, then newly found ones. The speaker in use is not offered, and a speaker
        that is both known and found only once."""
        current = (self._device.peer.get("addr") or "").lower()
        seen = {current} if current else set()
        choices = []
        for item in self._device.known_speakers + self._device.pairing_devices:
            addr = item["addr"].lower()
            if addr not in seen:
                seen.add(addr)
                choices.append(item)
        return choices

    @property
    def options(self) -> list[str]:
        return [PICK_PLACEHOLDER] + [_label(d) for d in self._choices()]

    @property
    def current_option(self) -> str:
        return PICK_PLACEHOLDER                      # a choice starts a pairing; the select itself keeps no state

    @property
    def extra_state_attributes(self) -> dict[str, str]:
        return {"pairing": self._device.pairing_state, "known_speakers": len(self._device.known_speakers)}

    async def async_select_option(self, option: str) -> None:
        if option == PICK_PLACEHOLDER:
            return
        for item in self._choices():
            if _label(item) == option:
                await self._device.async_publish_cmd(f"pair_select {item['addr']}")
                return
