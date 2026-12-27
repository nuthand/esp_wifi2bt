"""Tests for the firmware update entity and the image sources."""
from __future__ import annotations

import asyncio
import hashlib
import json
from pathlib import Path
from unittest.mock import patch

import aiohttp
import pytest

from homeassistant.const import STATE_OFF, STATE_ON
from homeassistant.core import HomeAssistant
from homeassistant.exceptions import HomeAssistantError
from homeassistant.setup import async_setup_component
from pytest_homeassistant_custom_component.common import MockConfigEntry, async_fire_mqtt_message

from custom_components.esp_wifi2bt.const import CONF_BASE_TOPIC, CONF_DEVICE_ID, DOMAIN
from custom_components.esp_wifi2bt.firmware import (
    FirmwareRelease,
    async_fetch_github_release,
    check_image,
    newest,
    parse_file_name,
)

DEVICE_ID = "esp-wifi2bt-a1b2c3"
BASE = f"esp_wifi2bt/{DEVICE_ID}"
ENTITY = "update.living_room_firmware"
IMAGE = bytes([0xE9]) + b"\x01" * 4000
IMAGE_SHA = hashlib.sha256(IMAGE).hexdigest()


async def _setup(hass: HomeAssistant, tmp_path: Path, fw: str = "0.5.0", ota: bool = True) -> MockConfigEntry:
    hass.config.config_dir = str(tmp_path)
    assert await async_setup_component(hass, "homeassistant", {})      # for homeassistant.update_entity
    entry = MockConfigEntry(
        domain=DOMAIN, unique_id=DEVICE_ID, title="Living room", data={CONF_BASE_TOPIC: BASE, CONF_DEVICE_ID: DEVICE_ID}
    )
    entry.add_to_hass(hass)
    assert await hass.config_entries.async_setup(entry.entry_id)
    await hass.async_block_till_done()
    async_fire_mqtt_message(hass, f"{BASE}/status", "online")
    version = {"fw": fw, "protocol": 1}
    if ota:
        version["ota"] = True
    async_fire_mqtt_message(hass, f"{BASE}/version", json.dumps(version))
    await hass.async_block_till_done()
    return entry


async def _refresh(hass: HomeAssistant) -> None:
    await hass.services.async_call("homeassistant", "update_entity", {"entity_id": ENTITY}, blocking=True)
    await hass.async_block_till_done(wait_background_tasks=True)


def _put_firmware(tmp_path: Path, version: str, data: bytes = IMAGE, sha: str | None = None) -> Path:
    folder = tmp_path / "esp_wifi2bt"
    folder.mkdir(exist_ok=True)
    path = folder / f"esp_wifi2bt-{version}.bin"
    path.write_bytes(data)
    if sha is not None:
        (folder / f"esp_wifi2bt-{version}.bin.sha256").write_text(f"{sha}  {path.name}\n")
    return path


# ---- helpers ----------------------------------------------------------------------------------
def test_file_names() -> None:
    assert parse_file_name("esp_wifi2bt-0.5.1.bin") == "0.5.1"
    assert parse_file_name("esp_wifi2bt-v0.6.0-dev.bin") == "0.6.0-dev"
    assert parse_file_name("firmware.bin") is None
    assert parse_file_name("esp_wifi2bt-0.5.1.bin.sha256") is None


def test_newest_prefers_higher_versions_and_github_on_a_tie() -> None:
    local = FirmwareRelease(version="0.5.1", origin="local")
    github = FirmwareRelease(version="0.5.1", origin="github")
    dev = FirmwareRelease(version="0.5.2-dev", origin="local")
    assert newest([local, github]) is github
    assert newest([github, dev]) is dev
    assert newest([FirmwareRelease(version="nonsense!", origin="local")]) is None
    assert newest([]) is None


def test_check_image() -> None:
    assert check_image(IMAGE, None) == IMAGE_SHA
    assert check_image(IMAGE, IMAGE_SHA.upper()) == IMAGE_SHA
    with pytest.raises(HomeAssistantError, match="checksum"):
        check_image(IMAGE, "0" * 64)
    with pytest.raises(HomeAssistantError, match="not an ESP32"):
        check_image(b"PK\x03\x04", None)
    with pytest.raises(HomeAssistantError, match="size"):
        check_image(b"", None)


async def test_github_release(hass: HomeAssistant, aioclient_mock) -> None:
    aioclient_mock.get(
        "https://api.github.com/repos/me/esp_wifi2bt/releases/latest",
        json={
            "tag_name": "v0.5.1",
            "html_url": "https://github.com/me/esp_wifi2bt/releases/tag/v0.5.1",
            "body": "Fixes",
            "assets": [
                {"name": "esp_wifi2bt-0.5.1.bin", "browser_download_url": "https://dl/esp_wifi2bt-0.5.1.bin"},
                {"name": "esp_wifi2bt-0.5.1.bin.sha256", "browser_download_url": "https://dl/sum"},
            ],
        },
    )
    aioclient_mock.get("https://dl/sum", text=f"{IMAGE_SHA}  esp_wifi2bt-0.5.1.bin\n")
    rel = await async_fetch_github_release(hass, "me/esp_wifi2bt")
    assert rel is not None
    assert (rel.version, rel.origin, rel.sha256, rel.notes) == ("0.5.1", "github", IMAGE_SHA, "Fixes")
    assert rel.url == "https://dl/esp_wifi2bt-0.5.1.bin"
    assert await async_fetch_github_release(hass, "OWNER/esp_wifi2bt") is None        # not published yet: no request


# ---- the entity ------------------------------------------------------------------------------
async def test_no_update_without_a_newer_image(hass: HomeAssistant, mqtt_mock, tmp_path) -> None:
    await _setup(hass, tmp_path)
    await _refresh(hass)
    state = hass.states.get(ENTITY)
    assert state.state == STATE_OFF
    assert state.attributes["installed_version"] == "0.5.0"

    _put_firmware(tmp_path, "0.4.9")                                   # older: nothing to offer
    await _refresh(hass)
    assert hass.states.get(ENTITY).state == STATE_OFF


async def test_local_image_is_offered(hass: HomeAssistant, mqtt_mock, tmp_path) -> None:
    await _setup(hass, tmp_path)
    _put_firmware(tmp_path, "0.5.1-dev")
    await _refresh(hass)
    state = hass.states.get(ENTITY)
    assert state.state == STATE_ON
    assert state.attributes["latest_version"] == "0.5.1-dev"
    assert state.attributes["supported_features"] & 1                 # INSTALL


async def test_old_firmware_gets_no_install_button(hass: HomeAssistant, mqtt_mock, tmp_path) -> None:
    await _setup(hass, tmp_path, fw="0.4.6-dev", ota=False)
    _put_firmware(tmp_path, "0.5.0")
    await _refresh(hass)
    state = hass.states.get(ENTITY)
    assert state.state == STATE_ON
    assert not state.attributes["supported_features"] & 1
    assert "USB" in state.attributes["release_summary"]
    with pytest.raises(HomeAssistantError):
        await hass.services.async_call("update", "install", {"entity_id": ENTITY}, blocking=True)


async def test_install(hass: HomeAssistant, mqtt_mock, tmp_path, socket_enabled) -> None:
    await _setup(hass, tmp_path)
    _put_firmware(tmp_path, "0.5.1", sha=IMAGE_SHA)
    await _refresh(hass)
    mqtt_mock.async_publish.reset_mock()

    with patch("custom_components.esp_wifi2bt.update.network.async_get_source_ip", return_value="127.0.0.1"):
        task = hass.async_create_task(
            hass.services.async_call("update", "install", {"entity_id": ENTITY}, blocking=True)
        )
        for _ in range(100):
            await asyncio.sleep(0.02)
            if mqtt_mock.async_publish.call_count:
                break
        topic, payload = mqtt_mock.async_publish.call_args[0][:2]
        assert topic == f"{BASE}/cmd"
        cmd, url, size, sha = payload.split(" ")
        assert (cmd, int(size), sha) == ("ota", len(IMAGE), IMAGE_SHA)
        assert url.startswith("http://127.0.0.1:8098/ota/")                 # the fixed default port

        async with aiohttp.ClientSession() as session:              # the unit downloads it
            async with session.get(url) as resp:
                assert resp.status == 200
                assert await resp.read() == IMAGE
            async with session.get(url.replace("/ota/", "/ota/x")) as resp:
                assert resp.status == 404                            # only the one-time address

        async_fire_mqtt_message(hass, f"{BASE}/ota", '{"state":"downloading","progress":40,"error":""}')
        await asyncio.sleep(0.1)   # not block_till_done: the install task is still waiting
        state = hass.states.get(ENTITY)
        assert state.attributes["in_progress"] is True
        assert state.attributes.get("update_percentage") == 40

        async_fire_mqtt_message(hass, f"{BASE}/ota", '{"state":"rebooting","progress":100,"error":""}')
        async_fire_mqtt_message(hass, f"{BASE}/status", "offline")
        await asyncio.sleep(0.1)   # not block_till_done: the install task is still waiting
        assert not task.done()
        async_fire_mqtt_message(hass, f"{BASE}/status", "online")
        async_fire_mqtt_message(hass, f"{BASE}/version", '{"fw":"0.5.1","protocol":1,"ota":true}')
        await asyncio.wait_for(task, 5)

    state = hass.states.get(ENTITY)
    assert state.state == STATE_OFF
    assert state.attributes["installed_version"] == "0.5.1"
    assert state.attributes["in_progress"] is False


async def test_install_fails_when_the_unit_reports_an_error(hass: HomeAssistant, mqtt_mock, tmp_path, socket_enabled) -> None:
    await _setup(hass, tmp_path)
    async_fire_mqtt_message(hass, f"{BASE}/ota", '{"state":"failed","progress":0,"error":"old failure"}')   # retained
    _put_firmware(tmp_path, "0.5.1")
    await _refresh(hass)
    mqtt_mock.async_publish.reset_mock()

    with patch("custom_components.esp_wifi2bt.update.network.async_get_source_ip", return_value="127.0.0.1"):
        task = hass.async_create_task(
            hass.services.async_call("update", "install", {"entity_id": ENTITY}, blocking=True)
        )
        for _ in range(100):
            await asyncio.sleep(0.02)
            if mqtt_mock.async_publish.call_count:
                break
        assert not task.done()                                       # the old retained failure does not count
        async_fire_mqtt_message(hass, f"{BASE}/ota", '{"state":"failed","progress":12,"error":"checksum does not match"}')
        with pytest.raises(HomeAssistantError, match="checksum does not match"):
            await asyncio.wait_for(task, 5)
    assert hass.states.get(ENTITY).attributes["in_progress"] is False


async def test_bad_local_checksum_stops_before_the_unit_is_asked(hass: HomeAssistant, mqtt_mock, tmp_path) -> None:
    await _setup(hass, tmp_path)
    _put_firmware(tmp_path, "0.5.1", sha="0" * 64)
    await _refresh(hass)
    mqtt_mock.async_publish.reset_mock()
    with pytest.raises(HomeAssistantError, match="checksum"):
        await hass.services.async_call("update", "install", {"entity_id": ENTITY}, blocking=True)
    assert not any(c[0][0] == f"{BASE}/cmd" for c in mqtt_mock.async_publish.call_args_list)


async def test_install_fails_when_the_unit_goes_offline(hass: HomeAssistant, mqtt_mock, tmp_path, socket_enabled) -> None:
    """Power lost during the download: the last will arrives, the install ends at once instead of after 10 minutes."""
    await _setup(hass, tmp_path)
    _put_firmware(tmp_path, "0.5.1")
    await _refresh(hass)
    mqtt_mock.async_publish.reset_mock()
    with patch("custom_components.esp_wifi2bt.update.network.async_get_source_ip", return_value="127.0.0.1"):
        task = hass.async_create_task(
            hass.services.async_call("update", "install", {"entity_id": ENTITY}, blocking=True)
        )
        for _ in range(100):
            await asyncio.sleep(0.02)
            if mqtt_mock.async_publish.call_count:
                break
        async_fire_mqtt_message(hass, f"{BASE}/ota", '{"state":"downloading","progress":50,"error":""}')
        await asyncio.sleep(0.05)
        async_fire_mqtt_message(hass, f"{BASE}/status", "offline")
        with pytest.raises(HomeAssistantError, match="went offline"):
            await asyncio.wait_for(task, 5)
    assert hass.states.get(ENTITY).state == "unavailable"            # offline unit
    async_fire_mqtt_message(hass, f"{BASE}/status", "online")         # back with the old firmware
    await hass.async_block_till_done()
    state = hass.states.get(ENTITY)
    assert state.attributes["in_progress"] is False and state.attributes["installed_version"] == "0.5.0"


async def test_update_port_option_and_port_in_use(hass: HomeAssistant, mqtt_mock, tmp_path, socket_enabled) -> None:
    entry = await _setup(hass, tmp_path)
    flow = await hass.config_entries.options.async_init(entry.entry_id)
    flow = await hass.config_entries.options.async_configure(flow["flow_id"], {"next_step_id": "updates"})
    assert flow["step_id"] == "updates"
    flow = await hass.config_entries.options.async_configure(flow["flow_id"], {"update_port": 8199})
    assert entry.options["update_port"] == 8199
    await hass.async_block_till_done()                                 # the entry reloads: the unit says hello again
    async_fire_mqtt_message(hass, f"{BASE}/status", "online")
    async_fire_mqtt_message(hass, f"{BASE}/version", '{"fw":"0.5.0","protocol":1,"ota":true}')
    await hass.async_block_till_done()

    _put_firmware(tmp_path, "0.5.1")
    await _refresh(hass)
    import socket as _socket
    blocker = _socket.socket(_socket.AF_INET, _socket.SOCK_STREAM)
    blocker.bind(("0.0.0.0", 8199))
    blocker.listen(1)
    try:
        with patch("custom_components.esp_wifi2bt.update.network.async_get_source_ip", return_value="127.0.0.1"):
            with pytest.raises(HomeAssistantError, match="Port 8199 .* in use"):
                await hass.services.async_call("update", "install", {"entity_id": ENTITY}, blocking=True)
    finally:
        blocker.close()
    assert not any(c[0][0] == f"{BASE}/cmd" for c in mqtt_mock.async_publish.call_args_list)


async def test_speaker_button_option_keeps_the_update_port(hass: HomeAssistant, mqtt_mock, tmp_path) -> None:
    entry = await _setup(hass, tmp_path)
    hass.config_entries.async_update_entry(entry, options={"update_port": 9000, "ma_player": "media_player.old"})
    await hass.async_block_till_done()
    flow = await hass.config_entries.options.async_init(entry.entry_id)
    flow = await hass.config_entries.options.async_configure(flow["flow_id"], {"next_step_id": "settings"})
    flow = await hass.config_entries.options.async_configure(flow["flow_id"], {})          # player field emptied
    assert entry.options == {"update_port": 9000}


async def test_install_reports_a_rollback(hass: HomeAssistant, mqtt_mock, tmp_path, socket_enabled) -> None:
    """The new image failed its trial: the unit returns with the old version, which is an error, not a success."""
    await _setup(hass, tmp_path)
    _put_firmware(tmp_path, "0.5.1")
    await _refresh(hass)
    mqtt_mock.async_publish.reset_mock()
    with patch("custom_components.esp_wifi2bt.update.network.async_get_source_ip", return_value="127.0.0.1"):
        task = hass.async_create_task(
            hass.services.async_call("update", "install", {"entity_id": ENTITY}, blocking=True)
        )
        for _ in range(100):
            await asyncio.sleep(0.02)
            if mqtt_mock.async_publish.call_count:
                break
        async_fire_mqtt_message(hass, f"{BASE}/ota", '{"state":"rebooting","progress":100,"error":""}')
        async_fire_mqtt_message(hass, f"{BASE}/status", "offline")
        await asyncio.sleep(0.05)
        async_fire_mqtt_message(hass, f"{BASE}/status", "online")
        async_fire_mqtt_message(hass, f"{BASE}/version", '{"fw":"0.5.0","protocol":1,"ota":true}')
        with pytest.raises(HomeAssistantError, match="old firmware 0.5.0"):
            await asyncio.wait_for(task, 5)


async def test_firmware_stays_available_when_the_protocol_does_not_match(hass: HomeAssistant, mqtt_mock, tmp_path) -> None:
    """An update is the way out of a mismatch, so exactly then the entity has to work."""
    await _setup(hass, tmp_path)
    _put_firmware(tmp_path, "9.0.1")
    async_fire_mqtt_message(hass, f"{BASE}/version", '{"fw":"9.0.0","protocol":2,"ota":true}')
    await _refresh(hass)
    state = hass.states.get(ENTITY)
    assert state.state == STATE_ON and state.attributes["supported_features"] & 1
