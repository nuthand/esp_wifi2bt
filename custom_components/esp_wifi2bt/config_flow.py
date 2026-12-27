"""Config flow: the unit is found through its retained "version" topic, or added by hand with its base topic."""
from __future__ import annotations

import json
import re
from typing import Any

import voluptuous as vol

from homeassistant.components import mqtt
from homeassistant.config_entries import ConfigEntry, ConfigEntryState, ConfigFlow, ConfigFlowResult, OptionsFlow
from homeassistant.core import callback
from homeassistant.helpers import selector
from homeassistant.helpers.service_info.mqtt import MqttServiceInfo

from .const import (
    CONF_BASE_TOPIC,
    CONF_DEVICE_ID,
    CONF_MA_PLAYER,
    CONF_UPDATE_PORT,
    DEFAULT_UPDATE_PORT,
    DEVICE_ID_PREFIX,
    DOMAIN,
)
from .device import find_mqtt_device

# "<prefix>/esp-wifi2bt-a1b2c3": the prefix is letters, digits, _ - and /; the id is the last part
_BASE_RE = re.compile(r"^(?:[A-Za-z0-9_\-]+/)*(?P<id>esp-wifi2bt-[0-9a-f]{6})$")


def parse_base_topic(base: str) -> tuple[str, str] | None:
    """Return (base topic, device id) or None if this does not look like a unit's base topic."""
    base = base.strip().strip("/")
    match = _BASE_RE.match(base)
    return (base, match.group("id")) if match else None


class EspWifi2BtConfigFlow(ConfigFlow, domain=DOMAIN):
    """Set up a unit."""

    VERSION = 1

    def __init__(self) -> None:
        self._base: str | None = None
        self._device_id: str | None = None
        self._firmware: str | None = None

    def _title(self) -> str:
        """The name MQTT discovery gave the device ("Living room"), or "Audio Streamer a1b2c3"."""
        assert self._device_id
        device = find_mqtt_device(self.hass, self._device_id)
        if device and (device.name_by_user or device.name):
            return device.name_by_user or device.name  # type: ignore[return-value]
        return f"Audio Streamer {self._device_id[len(DEVICE_ID_PREFIX):]}"

    def _create(self) -> ConfigFlowResult:
        assert self._base and self._device_id
        return self.async_create_entry(
            title=self._title(),
            data={CONF_BASE_TOPIC: self._base, CONF_DEVICE_ID: self._device_id},
        )

    # ---- found through the retained "version" message --------------------------------------
    async def async_step_mqtt(self, discovery_info: MqttServiceInfo) -> ConfigFlowResult:
        suffix = "/version"
        if not discovery_info.topic.endswith(suffix):
            return self.async_abort(reason="invalid_topic")
        parsed = parse_base_topic(discovery_info.topic[: -len(suffix)])
        if parsed is None:
            return self.async_abort(reason="invalid_topic")
        self._base, self._device_id = parsed
        try:
            self._firmware = str(json.loads(discovery_info.payload).get("fw", "")) or None
        except (ValueError, TypeError, AttributeError):
            self._firmware = None

        await self.async_set_unique_id(self._device_id)
        self._abort_if_unique_id_configured()
        self.context["title_placeholders"] = {"name": self._title()}
        return await self.async_step_confirm()

    async def async_step_confirm(self, user_input: dict[str, Any] | None = None) -> ConfigFlowResult:
        if user_input is not None:
            return self._create()
        return self.async_show_form(
            step_id="confirm",
            description_placeholders={"name": self._title(), "firmware": self._firmware or "?"},
        )

    # ---- added by hand ---------------------------------------------------------------------
    async def async_step_user(self, user_input: dict[str, Any] | None = None) -> ConfigFlowResult:
        if not await mqtt.async_wait_for_mqtt_client(self.hass):
            return self.async_abort(reason="mqtt_unavailable")

        errors: dict[str, str] = {}
        if user_input is not None:
            parsed = parse_base_topic(user_input[CONF_BASE_TOPIC])
            if parsed is None:
                errors["base"] = "invalid_topic"
            else:
                self._base, self._device_id = parsed
                entry = await self.async_set_unique_id(self._device_id)
                if entry is not None and entry.data.get(CONF_BASE_TOPIC) != self._base:
                    # The unit got another MQTT prefix. Only by hand, not from discovery: an old retained message
                    # under the previous prefix would switch it back at every start.
                    self.hass.config_entries.async_update_entry(
                        entry, data={**entry.data, CONF_BASE_TOPIC: self._base}
                    )                                         # a loaded entry reloads through its update listener
                    if entry.state is not ConfigEntryState.LOADED:
                        self.hass.config_entries.async_schedule_reload(entry.entry_id)
                    return self.async_abort(reason="base_topic_updated")
                self._abort_if_unique_id_configured()
                return self._create()

        return self.async_show_form(
            step_id="user",
            data_schema=vol.Schema(
                {vol.Required(CONF_BASE_TOPIC, default=user_input[CONF_BASE_TOPIC] if user_input else "esp_wifi2bt/esp-wifi2bt-"): str}
            ),
            errors=errors,
        )

    # ---- options ---------------------------------------------------------------------------
    @staticmethod
    @callback
    def async_get_options_flow(config_entry: ConfigEntry) -> EspWifi2BtOptionsFlow:
        return EspWifi2BtOptionsFlow()


class EspWifi2BtOptionsFlow(OptionsFlow):
    """Speaker buttons -> Music Assistant player, and forgetting the stored speaker."""

    async def async_step_init(self, user_input: dict[str, Any] | None = None) -> ConfigFlowResult:
        return self.async_show_menu(step_id="init", menu_options=["settings", "updates", "forget"])

    async def async_step_settings(self, user_input: dict[str, Any] | None = None) -> ConfigFlowResult:
        if user_input is not None:
            options = dict(self.config_entry.options)
            options.pop(CONF_MA_PLAYER, None)                 # an emptied field means: no player
            options.update(user_input)
            return self.async_create_entry(data=options)
        schema = vol.Schema(
            {
                vol.Optional(
                    CONF_MA_PLAYER,
                    description={"suggested_value": self.config_entry.options.get(CONF_MA_PLAYER)},
                ): selector.EntitySelector(selector.EntitySelectorConfig(domain="media_player"))
            }
        )
        return self.async_show_form(step_id="settings", data_schema=schema)

    async def async_step_updates(self, user_input: dict[str, Any] | None = None) -> ConfigFlowResult:
        if user_input is not None:
            return self.async_create_entry(data={**self.config_entry.options, **user_input})
        schema = vol.Schema(
            {
                vol.Required(
                    CONF_UPDATE_PORT,
                    default=self.config_entry.options.get(CONF_UPDATE_PORT, DEFAULT_UPDATE_PORT),
                ): selector.NumberSelector(
                    selector.NumberSelectorConfig(min=0, max=65535, step=1, mode=selector.NumberSelectorMode.BOX)
                )
            }
        )
        return self.async_show_form(step_id="updates", data_schema=schema)

    async def async_step_forget(self, user_input: dict[str, Any] | None = None) -> ConfigFlowResult:
        if user_input is not None:
            await self.config_entry.runtime_data.async_publish_cmd("forget")
            return self.async_abort(reason="forget_sent")
        return self.async_show_form(step_id="forget")
