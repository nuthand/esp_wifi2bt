"""Tests for the ESP Bluetooth Audio Streamer integration (run with the Home Assistant test framework)."""
from __future__ import annotations

import json

from homeassistant.config_entries import SOURCE_MQTT, SOURCE_USER
from homeassistant.const import STATE_UNAVAILABLE
from homeassistant.core import HomeAssistant
from homeassistant.data_entry_flow import FlowResultType
from homeassistant.helpers import device_registry as dr, entity_registry as er, issue_registry as ir
from homeassistant.helpers.service_info.mqtt import MqttServiceInfo
from pytest_homeassistant_custom_component.common import (
    MockConfigEntry,
    async_capture_events,
    async_fire_mqtt_message,
    async_mock_service,
)

from custom_components.esp_wifi2bt.const import (
    CONF_BASE_TOPIC,
    CONF_DEVICE_ID,
    CONF_MA_PLAYER,
    DOMAIN,
    EVENT_LOG,
    PICK_PLACEHOLDER,
)
from custom_components.esp_wifi2bt.config_flow import parse_base_topic

DEVICE_ID = "esp-wifi2bt-a1b2c3"
BASE = f"esp_wifi2bt/{DEVICE_ID}"


def _info(topic: str, payload: str = '{"fw":"0.3.6-dev","protocol":1}') -> MqttServiceInfo:
    return MqttServiceInfo(
        topic=topic, payload=payload, qos=0, retain=True, subscribed_topic="esp_wifi2bt/+/version", timestamp=0.0
    )


def _sent(mqtt_mock, payload: str) -> bool:
    """Was this command sent, not retained? (Newer Home Assistant versions pass extra arguments along.)"""
    return any(c.args[:4] == (f"{BASE}/cmd", payload, 0, False) for c in mqtt_mock.async_publish.call_args_list)


async def _setup(hass: HomeAssistant, options: dict | None = None) -> MockConfigEntry:
    entry = MockConfigEntry(
        domain=DOMAIN,
        unique_id=DEVICE_ID,
        title="Living room",
        data={CONF_BASE_TOPIC: BASE, CONF_DEVICE_ID: DEVICE_ID},
        options=options or {},
    )
    entry.add_to_hass(hass)
    assert await hass.config_entries.async_setup(entry.entry_id)
    await hass.async_block_till_done()
    return entry


def _entity_id(hass: HomeAssistant, domain: str, key: str) -> str:
    entity_id = er.async_get(hass).async_get_entity_id(domain, DOMAIN, f"{DEVICE_ID}_{key}")
    assert entity_id, f"no {domain} entity for {key}"
    return entity_id


async def _online(hass: HomeAssistant) -> None:
    async_fire_mqtt_message(hass, f"{BASE}/status", "online")
    async_fire_mqtt_message(hass, f"{BASE}/version", '{"fw":"0.3.6-dev","protocol":1}')
    await hass.async_block_till_done()


# ---- topic parsing --------------------------------------------------------------------------
def test_parse_base_topic() -> None:
    assert parse_base_topic(BASE) == (BASE, DEVICE_ID)
    assert parse_base_topic(f"/home/audio/{DEVICE_ID}/") == (f"home/audio/{DEVICE_ID}", DEVICE_ID)
    assert parse_base_topic(DEVICE_ID) == (DEVICE_ID, DEVICE_ID)            # no prefix at all is fine
    for bad in ("", "esp_wifi2bt", "esp_wifi2bt/esp-wifi2bt-a1b2", "esp_wifi2bt/esp-wifi2bt-A1B2C3",
                "esp_wifi2bt/esp-wifi2bt-a1b2c3/extra", "bad topic/esp-wifi2bt-a1b2c3", "esp_wifi2bt/#"):
        assert parse_base_topic(bad) is None, bad


# ---- config flow ----------------------------------------------------------------------------
async def test_mqtt_discovery_flow(hass: HomeAssistant, mqtt_mock) -> None:
    result = await hass.config_entries.flow.async_init(
        DOMAIN, context={"source": SOURCE_MQTT}, data=_info(f"{BASE}/version")
    )
    assert result["type"] is FlowResultType.FORM
    assert result["step_id"] == "confirm"
    assert result["description_placeholders"] == {"name": "Audio Streamer a1b2c3", "firmware": "0.3.6-dev"}

    result = await hass.config_entries.flow.async_configure(result["flow_id"], user_input={})
    assert result["type"] is FlowResultType.CREATE_ENTRY
    assert result["title"] == "Audio Streamer a1b2c3"
    assert result["data"] == {CONF_BASE_TOPIC: BASE, CONF_DEVICE_ID: DEVICE_ID}
    await hass.async_block_till_done()

    # the same unit announced again is not offered twice
    again = await hass.config_entries.flow.async_init(
        DOMAIN, context={"source": SOURCE_MQTT}, data=_info(f"{BASE}/version")
    )
    assert again["type"] is FlowResultType.ABORT and again["reason"] == "already_configured"


async def test_mqtt_discovery_rejects_other_topics(hass: HomeAssistant, mqtt_mock) -> None:
    for topic in (f"{BASE}/stream", "other/thing/version"):
        result = await hass.config_entries.flow.async_init(
            DOMAIN, context={"source": SOURCE_MQTT}, data=_info(topic)
        )
        assert result["type"] is FlowResultType.ABORT and result["reason"] == "invalid_topic"


async def test_discovery_title_uses_the_mqtt_device_name(hass: HomeAssistant, mqtt_mock) -> None:
    _mqtt_device(hass)
    result = await hass.config_entries.flow.async_init(
        DOMAIN, context={"source": SOURCE_MQTT}, data=_info(f"{BASE}/version")
    )
    assert result["description_placeholders"]["name"] == "Living room"
    result = await hass.config_entries.flow.async_configure(result["flow_id"], user_input={})
    assert result["title"] == "Living room"


async def test_manual_flow(hass: HomeAssistant, mqtt_mock) -> None:
    result = await hass.config_entries.flow.async_init(DOMAIN, context={"source": SOURCE_USER})
    assert result["type"] is FlowResultType.FORM and result["step_id"] == "user"

    result = await hass.config_entries.flow.async_configure(result["flow_id"], {CONF_BASE_TOPIC: "esp_wifi2bt/nonsense"})
    assert result["type"] is FlowResultType.FORM and result["errors"] == {"base": "invalid_topic"}

    result = await hass.config_entries.flow.async_configure(result["flow_id"], {CONF_BASE_TOPIC: f"home/audio/{DEVICE_ID}"})
    assert result["type"] is FlowResultType.CREATE_ENTRY
    assert result["data"] == {CONF_BASE_TOPIC: f"home/audio/{DEVICE_ID}", CONF_DEVICE_ID: DEVICE_ID}



async def test_adding_a_known_unit_with_another_prefix_moves_it(hass: HomeAssistant, mqtt_mock) -> None:
    entry = await _setup(hass)
    result = await hass.config_entries.flow.async_init(
        DOMAIN, context={"source": SOURCE_USER}, data={CONF_BASE_TOPIC: f"home/audio/{DEVICE_ID}"}
    )
    assert result["type"] is FlowResultType.ABORT and result["reason"] == "base_topic_updated"
    await hass.async_block_till_done()
    assert entry.data[CONF_BASE_TOPIC] == f"home/audio/{DEVICE_ID}"
    assert entry.runtime_data.base == f"home/audio/{DEVICE_ID}"                # reloaded: listens there now

    result = await hass.config_entries.flow.async_init(                        # a leftover under the old prefix
        DOMAIN, context={"source": SOURCE_MQTT}, data=_info(f"{BASE}/version")
    )
    assert result["reason"] == "already_configured"
    assert entry.data[CONF_BASE_TOPIC] == f"home/audio/{DEVICE_ID}"            # does not move it back

    result = await hass.config_entries.flow.async_init(
        DOMAIN, context={"source": SOURCE_USER}, data={CONF_BASE_TOPIC: f"home/audio/{DEVICE_ID}"}
    )
    assert result["reason"] == "already_configured"


# ---- media player ---------------------------------------------------------------------------
async def test_media_player_follows_the_unit(hass: HomeAssistant, mqtt_mock) -> None:
    await _setup(hass)
    player = _entity_id(hass, "media_player", "player")
    assert player == "media_player.living_room_audio_link"           # device name + "Audio link"
    assert hass.states.get(player).state == STATE_UNAVAILABLE      # nothing heard yet

    await _online(hass)
    assert hass.states.get(player).state == "idle"

    async_fire_mqtt_message(hass, f"{BASE}/volume", "55")
    async_fire_mqtt_message(hass, f"{BASE}/stream", "connecting")
    async_fire_mqtt_message(hass, f"{BASE}/stream", "playing")
    async_fire_mqtt_message(hass, f"{BASE}/stats", json.dumps({"played_s": 12.34, "buf_s": 5.9}))
    await hass.async_block_till_done()
    state = hass.states.get(player)
    assert state.state == "playing"
    assert state.attributes["volume_level"] == 0.55
    assert state.attributes["media_position"] == 12.3
    assert state.attributes["media_position_updated_at"] is not None

    async_fire_mqtt_message(hass, f"{BASE}/stream", "waiting_for_speaker")     # speaker away, or pairing busy
    await hass.async_block_till_done()
    assert hass.states.get(player).state == "paused"

    async_fire_mqtt_message(hass, f"{BASE}/stream", "stopped")
    await hass.async_block_till_done()
    state = hass.states.get(player)
    assert state.state == "idle" and state.attributes.get("media_position") is None

    async_fire_mqtt_message(hass, f"{BASE}/status", "offline")                 # last will
    await hass.async_block_till_done()
    assert hass.states.get(player).state == STATE_UNAVAILABLE


async def test_stats_are_ignored_while_no_stream_is_open(hass: HomeAssistant, mqtt_mock) -> None:
    await _setup(hass)
    await _online(hass)
    player = _entity_id(hass, "media_player", "player")
    async_fire_mqtt_message(hass, f"{BASE}/stream", "stopped")
    async_fire_mqtt_message(hass, f"{BASE}/stats", json.dumps({"played_s": 99.0}))
    await hass.async_block_till_done()
    async_fire_mqtt_message(hass, f"{BASE}/stream", "connecting")              # a new stream starts at zero
    async_fire_mqtt_message(hass, f"{BASE}/stream", "playing")
    await hass.async_block_till_done()
    assert hass.states.get(player).attributes["media_position"] == 0.0


async def test_media_player_commands(hass: HomeAssistant, mqtt_mock) -> None:
    await _setup(hass)
    await _online(hass)
    player = _entity_id(hass, "media_player", "player")

    async def call(service: str, **data) -> None:
        await hass.services.async_call("media_player", service, {"entity_id": player, **data}, blocking=True)

    await call("play_media", media_content_id="http://192.168.1.10:8097/single/x.mp3", media_content_type="music")
    assert _sent(mqtt_mock, "play http://192.168.1.10:8097/single/x.mp3")
    assert hass.states.get(player).attributes["media_content_id"] == "http://192.168.1.10:8097/single/x.mp3"

    mqtt_mock.async_publish.reset_mock()
    await call("play_media", media_content_id="media-source://x", media_content_type="music")
    await call("play_media", media_content_id="https://192.168.1.10/x.mp3", media_content_type="music")
    mqtt_mock.async_publish.assert_not_called()                                # only http:// URLs

    await call("media_pause")
    assert _sent(mqtt_mock, "stop")   # a live stream has no pause
    await call("media_stop")
    await call("media_play")
    assert _sent(mqtt_mock, "play")
    await call("volume_set", volume_level=0.4)
    assert _sent(mqtt_mock, "volume 40")


# ---- choose speaker -------------------------------------------------------------------------
async def test_choose_speaker_select(hass: HomeAssistant, mqtt_mock) -> None:
    await _setup(hass)
    await _online(hass)
    select = _entity_id(hass, "select", "choose_speaker")
    assert hass.states.get(select).attributes["options"] == [PICK_PLACEHOLDER]

    async_fire_mqtt_message(hass, f"{BASE}/pairing", "ready")
    async_fire_mqtt_message(
        hass,
        f"{BASE}/pairing/devices",
        json.dumps([
            {"name": "Headphones", "addr": "00:1b:66:aa:bb:02", "rssi": -40},
            {"name": "", "addr": "04:04:04:04:04:04", "rssi": -90},
        ]),
    )
    await hass.async_block_till_done()
    state = hass.states.get(select)
    assert state.state == PICK_PLACEHOLDER
    assert state.attributes["options"] == [PICK_PLACEHOLDER, "Headphones (00:1b:66:aa:bb:02)", "04:04:04:04:04:04"]
    assert state.attributes["pairing"] == "ready"

    await hass.services.async_call(
        "select", "select_option", {"entity_id": select, "option": "Headphones (00:1b:66:aa:bb:02)"}, blocking=True
    )
    assert _sent(mqtt_mock, "pair_select 00:1b:66:aa:bb:02")

    mqtt_mock.async_publish.reset_mock()
    await hass.services.async_call(
        "select", "select_option", {"entity_id": select, "option": PICK_PLACEHOLDER}, blocking=True
    )
    mqtt_mock.async_publish.assert_not_called()

    async_fire_mqtt_message(hass, f"{BASE}/pairing/devices", "[]")             # list cleared by a new scan
    async_fire_mqtt_message(hass, f"{BASE}/pairing/devices", "this is not json")
    await hass.async_block_till_done()
    assert hass.states.get(select).attributes["options"] == [PICK_PLACEHOLDER]


async def test_known_speakers_can_be_chosen_without_a_scan(hass: HomeAssistant, mqtt_mock) -> None:
    await _setup(hass)
    await _online(hass)
    select = _entity_id(hass, "select", "choose_speaker")
    async_fire_mqtt_message(hass, f"{BASE}/known", json.dumps([
        {"name": "Living room speaker", "addr": "00:1b:66:aa:bb:01"},
        {"name": "Headphones", "addr": "00:1b:66:aa:bb:02"},
    ]))
    async_fire_mqtt_message(hass, f"{BASE}/peer", json.dumps({"name": "Living room speaker", "addr": "00:1b:66:aa:bb:01"}))
    await hass.async_block_till_done()
    state = hass.states.get(select)
    assert state.attributes["options"] == [PICK_PLACEHOLDER, "Headphones (00:1b:66:aa:bb:02)"]   # not the one in use
    assert state.attributes["known_speakers"] == 2

    # a scan result for a known speaker (even in other letters) is not listed twice; a new one is added
    async_fire_mqtt_message(hass, f"{BASE}/pairing/devices", json.dumps([
        {"name": "Headphones", "addr": "00:1B:66:AA:BB:02", "rssi": -40},
        {"name": "New speaker", "addr": "11:22:33:44:55:66", "rssi": -50},
    ]))
    await hass.async_block_till_done()
    assert hass.states.get(select).attributes["options"] == [
        PICK_PLACEHOLDER, "Headphones (00:1b:66:aa:bb:02)", "New speaker (11:22:33:44:55:66)"
    ]

    await hass.services.async_call(
        "select", "select_option", {"entity_id": select, "option": "Headphones (00:1b:66:aa:bb:02)"}, blocking=True
    )
    assert _sent(mqtt_mock, "pair_select 00:1b:66:aa:bb:02")

    async_fire_mqtt_message(hass, f"{BASE}/known", "not json")                              # ignored, the list stays
    async_fire_mqtt_message(hass, f"{BASE}/known", "[]")                                    # forgotten
    await hass.async_block_till_done()
    assert hass.states.get(select).attributes["known_speakers"] == 0


# ---- speaker buttons ------------------------------------------------------------------------
async def test_speaker_buttons_act_on_the_music_assistant_player(hass: HomeAssistant, mqtt_mock) -> None:
    await _setup(hass, options={CONF_MA_PLAYER: "media_player.ma_living_room"})
    # after the setup: loading the real media_player integration would replace services mocked earlier
    nxt = async_mock_service(hass, "media_player", "media_next_track")
    prev = async_mock_service(hass, "media_player", "media_previous_track")
    toggle = async_mock_service(hass, "media_player", "media_play_pause")
    stop = async_mock_service(hass, "media_player", "media_stop")

    for payload in ("next", "previous", "play", "pause", "stop", "volume_up", "nonsense"):
        async_fire_mqtt_message(hass, f"{BASE}/remote", payload)
    await hass.async_block_till_done()

    assert [c.data["entity_id"] for c in nxt] == ["media_player.ma_living_room"]
    assert len(prev) == 1
    assert len(toggle) == 2                                                    # play and pause both toggle
    assert len(stop) == 1


async def test_speaker_buttons_do_nothing_without_a_player(hass: HomeAssistant, mqtt_mock) -> None:
    await _setup(hass)
    nxt = async_mock_service(hass, "media_player", "media_next_track")
    async_fire_mqtt_message(hass, f"{BASE}/remote", "next")
    await hass.async_block_till_done()
    assert nxt == []


# ---- firmware and integration must match -----------------------------------------------------
async def test_protocol_mismatch_raises_a_repair_issue(hass: HomeAssistant, mqtt_mock) -> None:
    await _setup(hass)
    player = _entity_id(hass, "media_player", "player")
    async_fire_mqtt_message(hass, f"{BASE}/status", "online")
    async_fire_mqtt_message(hass, f"{BASE}/version", '{"fw":"9.0.0","protocol":2}')
    await hass.async_block_till_done()

    issue = ir.async_get(hass).async_get_issue(DOMAIN, f"protocol_mismatch_{DEVICE_ID}")
    assert issue is not None and issue.translation_key == "protocol_mismatch"
    assert issue.translation_placeholders["firmware"] == "9.0.0"
    assert hass.states.get(player).state == STATE_UNAVAILABLE                  # online, but not understood

    async_fire_mqtt_message(hass, f"{BASE}/version", '{"fw":"0.3.6-dev","protocol":1}')
    await hass.async_block_till_done()
    assert ir.async_get(hass).async_get_issue(DOMAIN, f"protocol_mismatch_{DEVICE_ID}") is None
    assert hass.states.get(player).state == "idle"


async def test_unreadable_version_is_ignored(hass: HomeAssistant, mqtt_mock) -> None:
    await _setup(hass)
    async_fire_mqtt_message(hass, f"{BASE}/status", "online")
    async_fire_mqtt_message(hass, f"{BASE}/version", "garbage")
    await hass.async_block_till_done()
    assert ir.async_get(hass).async_get_issue(DOMAIN, f"protocol_mismatch_{DEVICE_ID}") is None
    assert hass.states.get(_entity_id(hass, "media_player", "player")).state == "idle"


# ---- logbook ---------------------------------------------------------------------------------
async def test_events_and_boot_go_to_the_logbook(hass: HomeAssistant, mqtt_mock) -> None:
    discovered = _mqtt_device(hass)
    await _setup(hass)
    player = _entity_id(hass, "media_player", "player")
    events = async_capture_events(hass, EVENT_LOG)
    async_fire_mqtt_message(hass, f"{BASE}/event", "pairing failed: page timeout")
    async_fire_mqtt_message(hass, f"{BASE}/boot", "software restart")
    async_fire_mqtt_message(hass, f"{BASE}/event", "")
    await hass.async_block_till_done()
    assert [(e.data["name"], e.data["message"]) for e in events] == [
        ("Living room", "pairing failed: page timeout"),
        ("Living room", "Booted, reset reason: software restart"),
    ]
    assert all(e.data["entity_id"] == player and e.data["device_id"] == discovered.id for e in events)


async def test_logbook_entries_work_without_the_mqtt_device(hass: HomeAssistant, mqtt_mock) -> None:
    await _setup(hass)
    events = async_capture_events(hass, EVENT_LOG)
    async_fire_mqtt_message(hass, f"{BASE}/event", "something happened")
    await hass.async_block_till_done()
    assert len(events) == 1 and "device_id" not in events[0].data and events[0].data["name"] == "Living room"


async def test_the_logbook_knows_how_to_describe_the_event(hass: HomeAssistant) -> None:
    from homeassistant.components.logbook import (
        LOGBOOK_ENTRY_ENTITY_ID,
        LOGBOOK_ENTRY_MESSAGE,
        LOGBOOK_ENTRY_NAME,
    )
    from homeassistant.core import Event

    from custom_components.esp_wifi2bt import logbook as platform

    registered: dict = {}
    platform.async_describe_events(hass, lambda domain, name, callback: registered.update({(domain, name): callback}))
    describe = registered[(DOMAIN, EVENT_LOG)]
    out = describe(Event(EVENT_LOG, {"name": "Living room", "message": "hello", "entity_id": "media_player.x"}))
    assert out == {
        LOGBOOK_ENTRY_NAME: "Living room",
        LOGBOOK_ENTRY_MESSAGE: "hello",
        LOGBOOK_ENTRY_ENTITY_ID: "media_player.x",
    }
    assert describe(Event(EVENT_LOG, {"name": "n", "message": "m"}))[LOGBOOK_ENTRY_ENTITY_ID] is None


# ---- device and options -----------------------------------------------------------------------
def _mqtt_device(hass: HomeAssistant, name: str = "Living room") -> dr.DeviceEntry:
    """What MQTT discovery does: a device owned by another config entry, identified by ("mqtt", <id>)."""
    mqtt_entry = MockConfigEntry(domain="mqtt", title="MQTT")
    mqtt_entry.add_to_hass(hass)
    return dr.async_get(hass).async_get_or_create(
        config_entry_id=mqtt_entry.entry_id, identifiers={("mqtt", DEVICE_ID)}, name=name
    )


async def test_entities_join_the_mqtt_device(hass: HomeAssistant, mqtt_mock) -> None:
    discovered = _mqtt_device(hass)
    await _setup(hass)
    registry = er.async_get(hass)
    for domain, key in (("media_player", "player"), ("select", "choose_speaker")):
        assert registry.async_get(_entity_id(hass, domain, key)).device_id == discovered.id
    assert len(dr.async_get(hass).devices) == 1                                # no second device of our own
    assert hass.states.get(_entity_id(hass, "media_player", "player")).name == "Living room Audio link"


async def test_entities_join_the_mqtt_device_when_it_appears_later(hass: HomeAssistant, mqtt_mock) -> None:
    await _setup(hass)                                                         # discovery has not arrived yet
    registry = er.async_get(hass)
    player = _entity_id(hass, "media_player", "player")
    assert registry.async_get(player).device_id is None
    assert len(dr.async_get(hass).devices) == 0

    discovered = _mqtt_device(hass)                                            # now it does
    await hass.async_block_till_done()
    assert registry.async_get(player).device_id == discovered.id
    assert registry.async_get(_entity_id(hass, "select", "choose_speaker")).device_id == discovered.id


async def test_an_empty_device_of_an_older_version_is_removed(hass: HomeAssistant, mqtt_mock) -> None:
    discovered = _mqtt_device(hass)
    entry = MockConfigEntry(
        domain=DOMAIN, unique_id=DEVICE_ID, title="Living room",
        data={CONF_BASE_TOPIC: BASE, CONF_DEVICE_ID: DEVICE_ID},
    )
    entry.add_to_hass(hass)
    # what version 0.1.0 left behind: a device of our own, with our entities on it
    old = dr.async_get(hass).async_get_or_create(
        config_entry_id=entry.entry_id, identifiers={(DOMAIN, DEVICE_ID)}, name="Living room"
    )
    registry = er.async_get(hass)
    registry.async_get_or_create(
        "media_player", DOMAIN, f"{DEVICE_ID}_player", config_entry=entry, device_id=old.id, suggested_object_id="old_player"
    )
    assert await hass.config_entries.async_setup(entry.entry_id)
    await hass.async_block_till_done()

    assert registry.async_get("media_player.old_player").device_id == discovered.id     # keeps its id, joins the device
    assert dr.async_get(hass).async_get(old.id) is None                                  # the empty device is gone
    assert len(dr.async_get(hass).devices) == 1


async def test_without_discovery_the_entities_still_work(hass: HomeAssistant, mqtt_mock) -> None:
    await _setup(hass)
    await _online(hass)
    assert hass.states.get(_entity_id(hass, "media_player", "player")).state == "idle"


async def test_options_flow_sets_the_player_and_reloads(hass: HomeAssistant, mqtt_mock) -> None:
    entry = await _setup(hass)
    result = await hass.config_entries.options.async_init(entry.entry_id)
    assert result["type"] is FlowResultType.MENU
    result = await hass.config_entries.options.async_configure(result["flow_id"], {"next_step_id": "settings"})
    assert result["type"] is FlowResultType.FORM and result["step_id"] == "settings"
    result = await hass.config_entries.options.async_configure(result["flow_id"], {CONF_MA_PLAYER: "media_player.ma_living_room"})
    assert result["type"] is FlowResultType.CREATE_ENTRY
    await hass.async_block_till_done()
    assert entry.options[CONF_MA_PLAYER] == "media_player.ma_living_room"

    nxt = async_mock_service(hass, "media_player", "media_next_track")
    async_fire_mqtt_message(hass, f"{BASE}/remote", "next")                    # works after the reload
    await hass.async_block_till_done()
    assert len(nxt) == 1


async def test_options_flow_forget_speaker(hass: HomeAssistant, mqtt_mock) -> None:
    entry = await _setup(hass)
    result = await hass.config_entries.options.async_init(entry.entry_id)
    result = await hass.config_entries.options.async_configure(result["flow_id"], {"next_step_id": "forget"})
    assert result["type"] is FlowResultType.FORM and result["step_id"] == "forget"
    mqtt_mock.async_publish.assert_not_called()                                # only after the confirmation
    result = await hass.config_entries.options.async_configure(result["flow_id"], {})
    assert result["type"] is FlowResultType.ABORT and result["reason"] == "forget_sent"
    assert _sent(mqtt_mock, "forget")


async def test_unload_cleans_up(hass: HomeAssistant, mqtt_mock) -> None:
    entry = await _setup(hass)
    async_fire_mqtt_message(hass, f"{BASE}/status", "online")
    async_fire_mqtt_message(hass, f"{BASE}/version", '{"fw":"9.0.0","protocol":2}')
    await hass.async_block_till_done()
    assert ir.async_get(hass).async_get_issue(DOMAIN, f"protocol_mismatch_{DEVICE_ID}") is not None

    assert await hass.config_entries.async_unload(entry.entry_id)
    await hass.async_block_till_done()
    assert ir.async_get(hass).async_get_issue(DOMAIN, f"protocol_mismatch_{DEVICE_ID}") is None
    assert hass.states.get(_entity_id(hass, "media_player", "player")).state == STATE_UNAVAILABLE
