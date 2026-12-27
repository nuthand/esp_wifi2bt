"""Constants for the ESP Bluetooth Audio Streamer integration (domain esp_wifi2bt)."""
from __future__ import annotations

DOMAIN = "esp_wifi2bt"

# Event fired for the Logbook (described in logbook.py)
EVENT_LOG = "esp_wifi2bt_event"

CONF_BASE_TOPIC = "base_topic"    # "<prefix>/<id>", for example "esp_wifi2bt/esp-wifi2bt-a1b2c3"
CONF_DEVICE_ID = "device_id"      # "esp-wifi2bt-a1b2c3"
CONF_MA_PLAYER = "ma_player"      # option: entity the speaker buttons act on (Music Assistant's player)
CONF_UPDATE_PORT = "update_port"  # option: port on which Home Assistant offers a firmware image to the unit
DEFAULT_UPDATE_PORT = 8098        # one fixed port, so a firewall between the unit and Home Assistant needs one rule

DEVICE_ID_PREFIX = "esp-wifi2bt-"

# Protocol versions of the firmware this integration understands (docs/PROTOCOL.md, section 8).
MIN_PROTOCOL = 1
MAX_PROTOCOL = 1

# Option shown first in the "Choose speaker" select
PICK_PLACEHOLDER = "Select a speaker to pair"

# What the speaker buttons do in Home Assistant: payload on "<base>/remote" -> (domain, service).
# Play and pause both toggle: many headphones always send "pause" while the Bluetooth link is up.
REMOTE_ACTIONS: dict[str, str] = {
    "next": "media_next_track",
    "previous": "media_previous_track",
    "play": "media_play_pause",
    "pause": "media_play_pause",
    "stop": "media_stop",
}

# Firmware updates (firmware.py, update.py)
FIRMWARE_REPO = "nuthand/esp_wifi2bt"        # GitHub repository with the releases
FIRMWARE_ASSET_PREFIX = "esp_wifi2bt"        # release asset / local file: esp_wifi2bt-<version>.bin
FIRMWARE_FOLDER = "esp_wifi2bt"              # <config>/esp_wifi2bt/ holds own builds
