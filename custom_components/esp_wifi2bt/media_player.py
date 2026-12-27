"""Media player for the ESP Bluetooth Audio Streamer unit: the link Music Assistant uses to reach it.

Why this exists instead of a Universal Media Player: Music Assistant keeps its progress bar and "now playing"
track in sync using the entity's media_position and media_position_updated_at attributes. A Universal Media Player
can only take those from a child media player, so it cannot pass the real playback position of the ESP32 through.
Use Music Assistant's own player entity for the media card; this one is the technical link.
"""
from __future__ import annotations

import logging
from typing import Any

from homeassistant.components.media_player import (
    MediaPlayerDeviceClass,
    MediaPlayerEntity,
    MediaPlayerEntityFeature,
    MediaPlayerState,
    MediaType,
)
from homeassistant.config_entries import ConfigEntry
from homeassistant.core import HomeAssistant, callback
from homeassistant.helpers.entity_platform import AddEntitiesCallback

from .device import EspWifi2BtDevice

_LOGGER = logging.getLogger(__name__)

# Firmware stream state -> Home Assistant state.
# "connecting/buffering/retry" count as playing: Music Assistant reads "idle" as "the track ended".
# "waiting_for_speaker" is paused: the speaker is away (or pairing is busy) and the firmware keeps the intent to play.
STATE_MAP = {
    "stopped": MediaPlayerState.IDLE,
    "connecting": MediaPlayerState.PLAYING,
    "buffering": MediaPlayerState.PLAYING,
    "playing": MediaPlayerState.PLAYING,
    "retry": MediaPlayerState.PLAYING,
    "waiting_for_speaker": MediaPlayerState.PAUSED,
}


async def async_setup_entry(
    hass: HomeAssistant, entry: ConfigEntry, async_add_entities: AddEntitiesCallback
) -> None:
    async_add_entities([EspWifi2BtPlayer(entry.runtime_data)])


class EspWifi2BtPlayer(MediaPlayerEntity):
    """The ESP32 as a media player."""

    _attr_should_poll = False
    _attr_has_entity_name = False        # the name carries the device name itself: the entity is linked to the device later
    _attr_device_class = MediaPlayerDeviceClass.SPEAKER
    _attr_media_content_type = MediaType.MUSIC
    _attr_supported_features = (
        MediaPlayerEntityFeature.PLAY
        | MediaPlayerEntityFeature.PAUSE
        | MediaPlayerEntityFeature.STOP
        | MediaPlayerEntityFeature.VOLUME_SET
        | MediaPlayerEntityFeature.PLAY_MEDIA
    )

    def __init__(self, device: EspWifi2BtDevice) -> None:
        self._device = device
        self._attr_name = f"{device.display_name} Audio link"     # not "Player": Music Assistant has one of those too
        self._attr_unique_id = f"{device.device_id}_player"
        self._attr_media_content_id: str | None = None

    async def async_added_to_hass(self) -> None:
        self.async_on_remove(self._device.async_add_listener(self._handle_update))

    @callback
    def _handle_update(self) -> None:
        self.async_write_ha_state()

    # ---- state ---------------------------------------------------------------------------
    @property
    def available(self) -> bool:
        return self._device.available

    @property
    def state(self) -> MediaPlayerState:
        return STATE_MAP.get(self._device.stream_state, MediaPlayerState.IDLE)

    @property
    def volume_level(self) -> float | None:
        return self._device.volume

    @property
    def media_position(self) -> float | None:
        if self.state in (MediaPlayerState.PLAYING, MediaPlayerState.PAUSED):
            return round(self._device.played_s, 1)
        return None

    @property
    def media_position_updated_at(self):
        if self.state in (MediaPlayerState.PLAYING, MediaPlayerState.PAUSED):
            return self._device.position_updated_at
        return None

    @property
    def extra_state_attributes(self) -> dict[str, Any]:
        return {
            "stream_state": self._device.stream_state,
            "speaker": self._device.peer.get("name") or self._device.peer.get("addr") or None,
        }

    # ---- commands --------------------------------------------------------------------------
    async def async_media_play(self) -> None:
        await self._device.async_publish_cmd("play")                    # the firmware resumes the last URL since boot

    async def async_media_pause(self) -> None:
        # Live stream: there is nothing to keep, pausing is stopping. Music Assistant restarts the stream at its own
        # (now accurate) position when you press play.
        await self._device.async_publish_cmd("stop")

    async def async_media_stop(self) -> None:
        await self._device.async_publish_cmd("stop")

    async def async_set_volume_level(self, volume: float) -> None:
        await self._device.async_publish_cmd(f"volume {round(volume * 100)}")

    async def async_play_media(self, media_type: str, media_id: str, **kwargs: Any) -> None:
        if not media_id.startswith("http://"):
            _LOGGER.warning("The ESP Bluetooth Audio Streamer only plays http:// stream URLs, got %s", media_id)
            return
        self._attr_media_content_id = media_id
        self.async_write_ha_state()
        await self._device.async_publish_cmd(f"play {media_id}")
