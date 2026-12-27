# ESP Bluetooth Audio Streamer

Stream audio from Home Assistant and Music Assistant to your Bluetooth speaker with an ESP32. Music Assistant streams to the ESP32 over WiFi; the ESP32 plays it on any Bluetooth speaker, receiver or pair of headphones. Everything is set up and controlled from Home Assistant.

![How the parts connect: Music Assistant streams MP3 over HTTP to the ESP32, which plays it over Bluetooth; Home Assistant controls it through MQTT and delivers firmware updates](docs/architecture.svg)

This is a challenge for an ESP32. WiFi and Bluetooth share the chip's single 2.4 GHz radio, and streaming keeps both busy at once: WiFi receives the music while Bluetooth sends it on without a break. The two radio stacks also claim most of the internal RAM, so while streaming only about 16 KB stays free at the lowest point, too little for HTTPS. Everything large therefore lives in the external PSRAM: the MP3 decoder and a 6-second audio buffer.

## Contents

- [What you need](#what-you-need)
- [Installation](#installation)
- [Using it](#using-it)
- [Firmware updates](#firmware-updates)
- [Changing settings later](#changing-settings-later)
- [Troubleshooting](#troubleshooting)
- [Limits](#limits)
- [Development](#development)

## What you need

- **An original ESP32 with at least 2 MB of PSRAM** (about 1 MB is used) and 4 MB of flash. Tested on an ESP32-WROVER-B
  with 4 MB of flash and 8 MB of PSRAM. Check for WROVER in the name: most WROOM boards have no PSRAM. Boards without
  PSRAM, and the ESP32-S2, -S3, -C3 and -C6, do not work: classic Bluetooth audio needs the original ESP32, and the audio
  buffer lives in PSRAM.
- **Home Assistant** with an MQTT broker (for example the Mosquitto add-on) and the MQTT integration set up.
- **Music Assistant**, connected to Home Assistant.
- **A Bluetooth speaker, receiver or headphones** that play audio from a phone (A2DP sink). The SBC codec is used,
  which every A2DP device supports.
- For the first installation: a USB cable and Chrome or Edge on a computer.

## Installation

### 1. Flash the firmware

**With the web flasher (easiest).** Open the [web flasher](https://nuthand.github.io/esp_wifi2bt/) in Chrome or Edge,
connect the ESP32 by USB, press **Connect** and pick its serial port. If no port shows up, install the USB driver for
your board (often CP210x or CH340) and try again. Some boards need the BOOT button held while the flasher connects.
On a board that already runs this firmware, leave "Erase device" off to keep the settings.

**With PlatformIO.** Open the `firmware` folder in VS Code with the PlatformIO extension, or on the command line:

```
cd firmware
pio run -t upload
pio device monitor
```

### 2. Set up WiFi and MQTT

On first start the ESP32 opens its own open WiFi network, `esp-wifi2bt-<six characters>`. Join it with a phone or laptop:
the setup page opens by itself, or go to `http://192.168.4.1`. Finish the setup on screen in one go: this
network is open and not encrypted, so someone within WiFi range could listen in or change settings while it is up.

| Field | What to enter |
| --- | --- |
| WiFi network, password | Your network. **2.4 GHz only**: the ESP32 cannot use 5 or 6 GHz. |
| MQTT host, port | Your broker, for example `homeassistant.local` or its IP address, port `1883`. |
| MQTT user, password | The MQTT login. |
| Device name | **Name the place, not the speaker**: `Living room`, `Study`. The entity ids are made from this name. |
| Announce entities | Leave on: Home Assistant then finds all entities by itself. |
| Topic prefix | Leave `esp_wifi2bt` unless you know you need another one. |

After saving, the ESP32 restarts and joins your network. If it cannot connect within about 30 seconds, or cannot reach
the MQTT broker within about 2 minutes, the setup network comes back with a hint about what failed.

### 3. Install the Home Assistant integration

**With the Marketplace** (Home Assistant 2026.11 and later): Settings → Marketplace → **Add from link**, enter
`https://github.com/nuthand/esp_wifi2bt` as an *Integration*, then install **ESP Bluetooth Audio Streamer**.
Before 2026.11 the Marketplace was HACS, installed separately: HACS → ⋮ → Custom repositories, same
address, type *Integration*, then download it and restart Home Assistant.

**By hand:** copy the folder `custom_components/esp_wifi2bt` from this repository to `/config/custom_components/` and
restart Home Assistant.

The unit then shows up under Settings → Devices & services as a discovered device. Add it. If it does not appear (for
example with another topic prefix), add the integration by hand and enter the unit's base topic,
`<prefix>/esp-wifi2bt-<six characters>`. Do the same after changing the prefix of a unit that is already set up: it
then moves to the new topic.

### 4. Pair a speaker

1. Put the speaker in **pairing mode**. Only devices in pairing mode show up in a scan.
2. On the device page in Home Assistant (MQTT), press **Pair new speaker**. The scan takes about 20 seconds.
3. Pick the speaker in **Choose speaker**.

The unit remembers up to 6 speakers. Switching back to one of them through **Choose speaker** needs no scan, as long
as that speaker is on and still remembers the unit.

### 5. Add the player to Music Assistant

In Music Assistant, make sure the Home Assistant player provider is enabled, and add the unit's **Audio link** player.
Music Assistant then creates its own player for it; that is the one to use in dashboards and to play music on. In the
player's settings in Music Assistant:

- output format **MP3**, sample rate **44.1 kHz**
- **ICY metadata off**
- HTTP profile **2**

### 6. Speaker buttons (optional)

Buttons on the speaker or headphones (next, previous, play, pause, stop) can control Music Assistant: Settings →
Devices & services → ESP Bluetooth Audio Streamer → Configure → **Speaker buttons**, and choose **Music Assistant's
own player** for this speaker. Only speakers that send these commands (AVRCP) can do this: most headphones do.

## Using it

The device page in Home Assistant holds everything:

| Entity | What it is for |
| --- | --- |
| Audio link | The connection Music Assistant plays to. Use Music Assistant's own player for everyday control. |
| Choose speaker | Remembered speakers and the results of the last scan. |
| Pair new speaker, Cancel pairing, Reconnect speaker | Pairing and reconnecting. |
| Volume | Volume of the Bluetooth link (0 to 100). |
| Bluetooth, Speaker, Stream, Stream info, Pairing | What the unit is doing. |
| Remote | Event entity: a press of a button on the speaker. Use it as a trigger in automations. |
| Firmware | Firmware updates (see below). |
| Restart ESP | Restarts the unit. |
| Open setup portal | Under Configuration: change WiFi, MQTT or the name. |
| Buffer, Underruns, RSSI, WiFi access point, Min free heap, ... | Under Diagnostic, for troubleshooting. |

**Dashboard:** [`examples/dashboard-card.yaml`](examples/dashboard-card.yaml) is a ready-made card with the music
player, volume, speaker choice, pairing and the device status. Paste it as a manual card and adjust the entity ids as
described at the top of the file.

When the speaker is switched off or out of range, the stream is held and continues where it stopped if the speaker is
back within about 30 seconds. After that Music Assistant stops the player, so the music does not start by itself when you
switch the speaker on hours later. The unit still reconnects to the speaker by itself; start the music again from Music
Assistant. To allow a longer break, raise "Stop a paused player after (seconds)" in Music Assistant's settings; the unit
itself holds the stream for at most 2 minutes.

Pairing results, firmware updates, WiFi changes and restarts appear in the Logbook and on the device page.

## Firmware updates

The **Firmware** entity shows when a newer firmware is available, from the
[releases of this repository](https://github.com/nuthand/esp_wifi2bt/releases). Nothing installs by itself: press
**Install** when it suits you. The music stops during the update (about a minute); start it again afterwards.

- **Safety net:** the new firmware has to connect to MQTT within 5 minutes, or the unit goes back to the previous
  firmware by itself. A download that is interrupted (power cut, lost WiFi) never touches the running firmware.
- **Own builds:** copy `firmware.bin` from `firmware/.pio/build/esp32/` to `/config/esp_wifi2bt/esp_wifi2bt-<version>.bin`
  on Home Assistant. `<version>` must be the `FW_VERSION` of that build (in `firmware/src/config.h`). The entity looks
  every 5 minutes, or at once with the action `homeassistant.update_entity`.
- **How it is delivered:** the ESP32 cannot use HTTPS next to Bluetooth, so Home Assistant downloads and checks the
  firmware and offers it to the unit over plain HTTP on **port 8098** of the Home Assistant host. The port can be
  changed under Configure → **Firmware updates**.
- **Without Home Assistant:** the setup portal (see below) has a page to upload a `firmware.bin` from the browser.

## Changing settings later

To change the WiFi network, the MQTT broker or the name, open the setup portal again:

- press **Open setup portal** on the device page (under Configuration), or
- hold the **BOOT** button (GPIO0) for 10 seconds while the unit runs. Many boards have only a reset (EN) button
  within reach; pressing that just restarts the unit.
- or type `cfg setup` in the serial monitor.

The page shows the current settings. Empty password fields keep the saved passwords. Enter the WiFi password again
when you choose another network, and the MQTT password when you change the host, port or user name. The portal closes by itself after 10 minutes without saving.

Changing the name later changes the names Home Assistant shows, not the entity ids: Home Assistant fixes those when the
device first appears.

### Serial console

With the unit on USB (115200 baud), these commands work at any time:

| Command | Effect |
| --- | --- |
| `cfg` | Show the settings (passwords hidden) |
| `cfg wifi_ssid <name>`, `cfg wifi_pass <password>` | WiFi |
| `cfg mqtt_host <host>`, `cfg mqtt_port <port>`, `cfg mqtt_user <user>`, `cfg mqtt_pass <password>` | MQTT |
| `cfg name <name>` | Device name |
| `cfg setup` | Restart into the setup portal |
| `cfg restart` | Restart (needed after changes) |
| `cfg erase` | Erase all settings; after `cfg restart` the setup portal opens |

## Troubleshooting

| Symptom | What to check |
| --- | --- |
| The speaker does not appear in the scan | It must be in pairing mode, and not connected to a phone. |
| "pairing failed: page timeout" | The speaker was off, out of range or no longer in pairing mode. |
| A remembered speaker does not connect | It may have forgotten the unit, or be connected elsewhere. Put it in pairing mode and pair again. |
| Music never starts, `STREAM: connect failed` in the log | The unit cannot reach Music Assistant on port 8097: check your network config/firewall. |
| The speaker drops out and does not come back, although it is on | Known problem, seen once so far: press **Reconnect speaker**; if that does not help, **Restart ESP**. A serial log from the minutes after the drop is very welcome in an issue. |
| The music stutters | Weak WiFi. Check the RSSI sensor: below about -70 dBm the stream cannot keep up. Move the unit or the access point. The unit moves to a clearly stronger access point of the same network by itself when the stream keeps running dry. |
| It joins a far access point after a restart | It moves to the strongest one about 45 seconds after the start, when nothing is playing. |
| The setup network keeps coming back | The WiFi or MQTT settings did not work: the page says which. |
| A firmware update fails with "cannot connect" | Port 8098 from the unit to Home Assistant is blocked. |

A serial log helps with every report: connect USB, open a serial monitor at 115200 baud and copy what the unit prints.

## Limits

- Original ESP32 with PSRAM only; classic Bluetooth with the SBC codec; one speaker at a time.
- Plain `http://` MP3 streams only (Music Assistant converts everything to that). No HTTPS: there is not enough memory
  next to Bluetooth.
- 2.4 GHz WiFi only.
- The internal memory of the ESP32 is tight while streaming (about 16 KB free at the lowest point). New features must
  be measured.

## Development

```
firmware/                PlatformIO project (src/, test/)
custom_components/       the Home Assistant integration
tests/                   tests for the integration
docs/PROTOCOL.md         the MQTT contract between firmware and integration
examples/                a dashboard card to start with
```

- **Firmware:** `pio run` in `firmware/`. The library versions are pinned in `platformio.ini`; the pairing code relies
  on internals of ESP32-A2DP, so test before you change that version.
- **Firmware host tests** (logic that needs no hardware): `sh firmware/test/run.sh`, needs `g++` and `python3`.
- **Integration tests:** `pip install -r requirements_test.txt`, then `pytest` in the repository root
  (Home Assistant 2025.1, Python 3.12). `requirements_test_current.txt` does the same on a current Home Assistant and
  needs Python 3.14; CI runs both.
- **Testing a rollback:** set `TEST_NO_MQTT` to 1 in `firmware/src/config.h`, raise `FW_VERSION`, build, and install it
  as an update from Home Assistant (never over USB). After 5 minutes the unit should go back to the previous firmware.
- **Releases:** set the same version in `firmware/src/config.h` (`FW_VERSION`) and
  `custom_components/esp_wifi2bt/manifest.json`, add it to `CHANGELOG.md`, then push a tag `v<version>`. The release
  workflow builds the firmware, attaches `esp_wifi2bt-<version>.bin` with its checksum and
  `esp_wifi2bt-full-<version>.bin` (everything in one image, for flashing by hand at offset 0; it wipes the settings), and
  updates the web flasher.

## License

MIT, see [LICENSE](LICENSE). The firmware uses ESP32-A2DP, PubSubClient and minimp3; see
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

Bluetooth® is a registered trademark of the Bluetooth SIG, Inc. ESP32 is a trademark of Espressif Systems. This project
is not affiliated with either.
