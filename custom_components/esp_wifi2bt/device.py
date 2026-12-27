"""One ESP Bluetooth Audio Streamer unit: all MQTT subscriptions and the state shared by the platforms.

Every platform (media player, select) reads from this object and registers a listener to be told about changes.
The MQTT topics are described in docs/PROTOCOL.md.
"""
from __future__ import annotations

from collections.abc import Callable
import json
import logging
from typing import Any

from homeassistant.components import mqtt
from homeassistant.config_entries import ConfigEntry
from homeassistant.core import Event, HomeAssistant, callback
from homeassistant.helpers import device_registry as dr, entity_registry as er, issue_registry as ir
from homeassistant.util import dt as dt_util

from .const import (
    CONF_BASE_TOPIC,
    CONF_DEVICE_ID,
    CONF_MA_PLAYER,
    DOMAIN,
    EVENT_LOG,
    MAX_PROTOCOL,
    MIN_PROTOCOL,
    REMOTE_ACTIONS,
)

_LOGGER = logging.getLogger(__name__)

# Stats are only trusted for the position while a stream is open (stale values otherwise).
POSITION_STATES = {"buffering", "playing", "waiting_for_speaker"}


def find_mqtt_device(hass: HomeAssistant, device_id: str) -> dr.DeviceEntry | None:
    """The device that MQTT discovery made for this unit, if it exists (yet).

    From Home Assistant 2026.8 identifiers are unique per integration, so the lookup has to name the MQTT config entry;
    older versions only have the global lookup.
    """
    registry = dr.async_get(hass)
    identifier = ("mqtt", device_id)
    by_identifier = getattr(registry, "async_get_device_by_identifier", None)
    if by_identifier is not None:
        for mqtt_entry in hass.config_entries.async_entries("mqtt"):
            device = by_identifier(identifier, mqtt_entry.entry_id)
            if device is not None:
                return device
        return None
    return registry.async_get_device(identifiers={identifier})


class EspWifi2BtDevice:
    """State and MQTT plumbing of one unit."""

    def __init__(self, hass: HomeAssistant, entry: ConfigEntry) -> None:
        self.hass = hass
        self.entry = entry
        self.base: str = entry.data[CONF_BASE_TOPIC]
        self.device_id: str = entry.data[CONF_DEVICE_ID]
        self.options_at_setup: dict[str, Any] = dict(entry.options)     # to tell an options change from other updates

        # state, filled by the subscriptions below
        self.online = False
        self.compatible = True
        self.firmware: str | None = None
        self.protocol: int | None = None
        self.stream_state = "stopped"          # the firmware's own words
        self.volume: float | None = None       # 0..1
        self.played_s = 0.0
        self.position_updated_at = None
        self.peer: dict[str, str] = {"name": "", "addr": ""}
        self.pairing_state = "idle"
        self.pairing_devices: list[dict[str, Any]] = []     # found by the last scan
        self.known_speakers: list[dict[str, Any]] = []      # speakers paired before, most recent first
        self.version_seq = 0                                 # counts version messages (the update entity waits for one)
        self.supports_ota = False                            # firmware 0.5.0 and newer
        self.ota: dict[str, Any] = {"state": "idle", "progress": 0, "error": ""}

        self._listeners: list[Callable[[], None]] = []
        self._unsubscribe: list[Callable[[], None]] = []

    # ---- helpers --------------------------------------------------------------------------
    @property
    def available(self) -> bool:
        """The unit counts as available while its last will says online and the protocol fits."""
        return self.online and self.compatible

    @property
    def title(self) -> str:
        return self.entry.title

    @property
    def display_name(self) -> str:
        """The name of the unit: what MQTT discovery called the device, or the title of the config entry."""
        device = find_mqtt_device(self.hass, self.device_id)
        if device is not None and (device.name_by_user or device.name):
            return device.name_by_user or device.name  # type: ignore[return-value]
        return self.title

    @callback
    def async_link_entities(self) -> None:
        """Put our entities on the device MQTT discovery made.

        The entities do not describe a device themselves: asking Home Assistant to join another integration's device by
        its identifiers does not work any more (since 2026.8 identifiers are unique per integration), and would give a
        second device with the same name. Instead their registry entries are pointed at the MQTT device. A device of
        our own that is left without entities (made by an older version) is removed.
        """
        mqtt_device = find_mqtt_device(self.hass, self.device_id)
        if mqtt_device is None:
            return                                          # discovery is off, or has not arrived yet
        entity_registry = er.async_get(self.hass)
        for entity in er.async_entries_for_config_entry(entity_registry, self.entry.entry_id):
            if entity.device_id != mqtt_device.id:
                entity_registry.async_update_entity(entity.entity_id, device_id=mqtt_device.id)
        device_registry = dr.async_get(self.hass)
        for device in dr.async_entries_for_config_entry(device_registry, self.entry.entry_id):
            if device.id != mqtt_device.id and not er.async_entries_for_device(
                entity_registry, device.id, include_disabled_entities=True
            ):
                device_registry.async_remove_device(device.id)

    @callback
    def _async_device_registry_updated(self, event: Event) -> None:
        """The MQTT device may appear after this integration was set up: link as soon as it does."""
        if event.data.get("action") not in ("create", "update"):
            return
        device = dr.async_get(self.hass).async_get(event.data["device_id"])
        if device is not None and ("mqtt", self.device_id) in device.identifiers:
            self.async_link_entities()

    @callback
    def async_add_listener(self, update: Callable[[], None]) -> Callable[[], None]:
        """Register a function that is called whenever the state changes. Returns the remover."""
        self._listeners.append(update)

        @callback
        def remove() -> None:
            if update in self._listeners:
                self._listeners.remove(update)

        return remove

    @callback
    def _notify(self) -> None:
        for update in list(self._listeners):
            update()

    async def async_publish_cmd(self, payload: str) -> None:
        """Send a command to the unit (topic <base>/cmd)."""
        await mqtt.async_publish(self.hass, f"{self.base}/cmd", payload)

    # ---- start and stop -------------------------------------------------------------------
    async def async_start(self) -> None:
        self._unsubscribe.append(
            self.hass.bus.async_listen(dr.EVENT_DEVICE_REGISTRY_UPDATED, self._async_device_registry_updated)
        )
        handlers = (
            ("status", self._on_status),
            ("version", self._on_version),
            ("stream", self._on_stream),
            ("volume", self._on_volume),
            ("stats", self._on_stats),
            ("peer", self._on_peer),
            ("pairing", self._on_pairing),
            ("pairing/devices", self._on_pairing_devices),
            ("known", self._on_known),
            ("ota", self._on_ota),
            ("remote", self._on_remote),
            ("event", self._on_event),
            ("boot", self._on_boot),
        )
        for suffix, handler in handlers:
            self._unsubscribe.append(
                await mqtt.async_subscribe(self.hass, f"{self.base}/{suffix}", handler, qos=0)
            )

    async def async_stop(self) -> None:
        for unsubscribe in self._unsubscribe:
            unsubscribe()
        self._unsubscribe.clear()
        self._listeners.clear()
        ir.async_delete_issue(self.hass, DOMAIN, self._issue_id)

    # ---- incoming messages ----------------------------------------------------------------
    @callback
    def _on_status(self, msg) -> None:
        self.online = str(msg.payload).strip() == "online"
        self._notify()

    @property
    def _issue_id(self) -> str:
        return f"protocol_mismatch_{self.device_id}"

    @callback
    def _on_version(self, msg) -> None:
        try:
            data = json.loads(msg.payload)
            self.protocol = int(data["protocol"])
            self.firmware = str(data.get("fw", ""))
            self.supports_ota = bool(data.get("ota", False))
            self.version_seq += 1
        except (ValueError, KeyError, TypeError):
            _LOGGER.warning("%s: unreadable version message: %s", self.device_id, msg.payload)
            return
        self.compatible = MIN_PROTOCOL <= self.protocol <= MAX_PROTOCOL
        if self.compatible:
            ir.async_delete_issue(self.hass, DOMAIN, self._issue_id)
        else:
            ir.async_create_issue(
                self.hass,
                DOMAIN,
                self._issue_id,
                is_fixable=False,
                severity=ir.IssueSeverity.ERROR,
                translation_key="protocol_mismatch",
                translation_placeholders={
                    "device": self.title,
                    "firmware": self.firmware or "?",
                    "protocol": str(self.protocol),
                    "supported": f"{MIN_PROTOCOL}-{MAX_PROTOCOL}" if MIN_PROTOCOL != MAX_PROTOCOL else str(MIN_PROTOCOL),
                },
            )
        self._notify()

    def _stamp_position(self) -> None:
        """Pair the position with 'now'. Music Assistant extrapolates from here while playing, so it has to be
        refreshed on every state change, not only when a new position arrives."""
        self.position_updated_at = dt_util.utcnow()

    @callback
    def _on_stream(self, msg) -> None:
        self.stream_state = str(msg.payload).strip()
        if self.stream_state == "connecting":
            self.played_s = 0.0                      # a new stream starts at zero
        self._stamp_position()
        self._notify()

    @callback
    def _on_stats(self, msg) -> None:
        if self.stream_state not in POSITION_STATES:
            return
        try:
            self.played_s = float(json.loads(msg.payload)["played_s"])
        except (ValueError, KeyError, TypeError):
            return
        self._stamp_position()
        self._notify()

    @callback
    def _on_volume(self, msg) -> None:
        try:
            self.volume = min(max(float(msg.payload), 0.0), 100.0) / 100.0
        except (ValueError, TypeError):
            return
        self._notify()

    @callback
    def _on_peer(self, msg) -> None:
        try:
            data = json.loads(msg.payload)
            self.peer = {"name": str(data.get("name", "")), "addr": str(data.get("addr", ""))}
        except (ValueError, TypeError, AttributeError):
            return
        self._notify()

    @callback
    def _on_pairing(self, msg) -> None:
        self.pairing_state = str(msg.payload).strip() or "idle"
        self._notify()

    @callback
    def _on_pairing_devices(self, msg) -> None:
        try:
            data = json.loads(msg.payload)
            self.pairing_devices = [
                {"name": str(d.get("name", "")), "addr": str(d["addr"]), "rssi": d.get("rssi")}
                for d in data
                if isinstance(d, dict) and d.get("addr")
            ]
        except (ValueError, TypeError, KeyError):
            return
        self._notify()

    @callback
    def _on_known(self, msg) -> None:
        try:
            data = json.loads(msg.payload)
            self.known_speakers = [
                {"name": str(d.get("name", "")), "addr": str(d["addr"])}
                for d in data
                if isinstance(d, dict) and d.get("addr")
            ]
        except (ValueError, TypeError, KeyError):
            return
        self._notify()

    @callback
    def _on_ota(self, msg) -> None:
        try:
            data = json.loads(msg.payload)
            self.ota = {
                "state": str(data.get("state", "idle")),
                "progress": int(data.get("progress", 0) or 0),
                "error": str(data.get("error", "") or ""),
            }
        except (ValueError, TypeError, AttributeError):
            return
        self._notify()

    # ---- the speaker's buttons -> Music Assistant ------------------------------------------
    @callback
    def _on_remote(self, msg) -> None:
        key = str(msg.payload).strip()
        service = REMOTE_ACTIONS.get(key)
        target = self.entry.options.get(CONF_MA_PLAYER)
        if service is None or not target:
            return
        self.hass.async_create_task(
            self.hass.services.async_call(
                "media_player", service, {"entity_id": target}, blocking=False
            ),
            f"{DOMAIN} speaker button {key}",
        )

    # ---- logbook ---------------------------------------------------------------------------
    @callback
    def _log(self, message: str) -> None:
        """An entry for the Logbook: an event described by logbook.py, tied to the device and the player entity so it
        also shows on their pages (the logbook.log service has no device, and nothing showed up with it)."""
        if not message:
            return
        data: dict[str, str] = {"name": self.display_name, "message": message}
        entity_id = er.async_get(self.hass).async_get_entity_id("media_player", DOMAIN, f"{self.device_id}_player")
        if entity_id:
            data["entity_id"] = entity_id
        device = find_mqtt_device(self.hass, self.device_id)
        if device is not None:
            data["device_id"] = device.id
        self.hass.bus.async_fire(EVENT_LOG, data)

    @callback
    def _on_event(self, msg) -> None:
        self._log(str(msg.payload).strip())

    @callback
    def _on_boot(self, msg) -> None:
        self._log(f"Booted, reset reason: {str(msg.payload).strip()}")
