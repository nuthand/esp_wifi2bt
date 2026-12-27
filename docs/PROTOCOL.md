# ESP Bluetooth Audio Streamer: MQTT contract

Protocol version 1. This is the interface between the firmware and the Home Assistant side (MQTT discovery plus the
`esp_wifi2bt` integration). Both sides are built against this document. You only need it to write your own
automations against the raw topics or to work on the code; the README covers normal use.

## 1. Principles

- The firmware is a dumb, reliable Bluetooth audio bridge. Everything else (library, queue, radio, UI) lives in Home Assistant and Music Assistant.
- MQTT is the only control channel. Plain text for scalars, JSON for structured data, UTF-8.
- Additive changes (new topics, new JSON fields) do not break the contract. Removing or changing the meaning of anything bumps `protocol` (section 8).
- Entities that are generic (sensors, buttons, volume) come from **MQTT discovery**, announced by the firmware. Entities that need logic come from the **custom component** (section 7). Neither side creates what the other owns.

## 2. Identity and topic layout

| Item | Value |
|---|---|
| `<id>` | `esp-wifi2bt-` plus the last 6 hex digits of the WiFi MAC, lowercase. Also used as hostname and Bluetooth source name |
| `<prefix>` | MQTT prefix, default `esp_wifi2bt`, configurable in setup |
| `<base>` | `<prefix>/<id>`, so several units can share one broker |

All topics below are relative to `<base>`.

## 3. State topics (firmware publishes)

Retained unless noted.

| Topic | Content |
|---|---|
| `status` | `online`, or `offline` by MQTT last will |
| `version` | JSON: `{"fw":"0.6.0","protocol":1,"board":"esp32","psram":true,"ota":true}`. `ota` (from 0.5.0) says the unit takes the `ota` command |
| `bt` | `connected`, `connecting`, `disconnecting`, `disconnected` |
| `audio` | A2DP audio state (`started`, `suspended`, `stopped`). A Bluetooth source almost never gets one, so it is rarely published; it is not announced as an entity |
| `stream` | `stopped`, `waiting_for_speaker`, `connecting`, `buffering`, `playing`, `retry`. `waiting_for_speaker`: a stream was asked for but the speaker is not connected (the connection and buffer are held). `retry`: the stream ended or the connection dropped, the buffer has been played out, and the unit asks for the stream again. After an HTTP 4xx (except 408 and 429), a bad address or an unsupported format the unit stops at once; other failures give up after 2 minutes; then `stopped` with the reason in `stream_error` |
| `stream_error` | last error text, empty when fine |
| `info` | for example `320 kbps, 44100 Hz, stereo` |
| `volume` | 0 to 100. Also follows volume changes made on the speaker itself (AVRCP absolute volume), so the slider in Home Assistant stays in step. The conversion between percent and the 0 to 127 Bluetooth scale rounds both ways, so a value survives the round trip exactly |
| `peer` | JSON of the stored speaker, `{"name":"...","addr":"aa:bb:cc:dd:ee:ff"}`, or `{"name":"","addr":""}` if there is none. The name is empty until it is known (learned from a scan or from the speaker after the first connection) |
| `known` | JSON array of the speakers paired before, most recent first, at most 6: `[{"name":"Headphones","addr":"00:1b:66:aa:bb:02"}]`. The current speaker is in it. Kept in the unit's flash; `forget` removes the current speaker from it |
| `pairing` | `idle`, `scanning`, `ready` (scan finished, list available, old speaker still held back), `connecting`, `paired`, `failed` |
| `pairing/devices` | JSON array of scan results (section 5), cleared when a new scan starts |
| `ota` | JSON `{"state":"idle","progress":0,"error":""}`. State `idle`, `downloading` (progress 0 to 100, in steps of about 5), `rebooting`, `failed` (with `error`), `trial` (a new image that has not proven itself yet, section 9) |

Not retained:

| Topic | Content |
|---|---|
| `stats` | JSON every 5 s, and **immediately on every stream state change** (so the position is fresh at transitions). Fields: `buf_s`, `underruns`, `heap`, `min_heap`, `max_blk`, `stack_free_min`, `psram`, `rssi`, `ch`, `bssid`, `up_s`, `played_s` |
| `event` | watchdog actions, ACL link status and reasons |
| `boot` | reset reason, once after each boot |
| `remote` | A button pressed on the speaker or headphones (AVRCP passthrough): `play`, `pause`, `stop`, `next`, `previous`, `volume_up`, `volume_down`. Once per press, nothing on release. Home Assistant decides what it does: the integration shows the presses in the event entity "Remote" and can pass next, previous, play, pause and stop to a Music Assistant player (its options). Needs the speaker to send AVRCP commands, which headphones do and many receivers do not |
| `remote_event` | The same button press as JSON, `{"event_type":"next"}`, for the "Remote" event entity (section 6). Home Assistant requires a JSON object with `event_type` there, which is why `remote` stays plain text for YAML automations |

Removed compared to the current firmware: `url` (no saved radio URL any more).

## 4. Commands (HA publishes plain text to `cmd`)

| Command | Behaviour |
|---|---|
| `play <url>` | Play an HTTP MP3 stream. **Hold is the default**: when the speaker is lost, the connection and buffered audio are kept (up to 2 minutes) so playback resumes where it stopped. Not saved, no autoplay after reboot. With Music Assistant radio, after a short outage the audio resumes where it stopped, so a live station is then behind live by about the outage length. After 2 minutes without a speaker playback ends: `stopped`, with "no speaker for 2 minutes, playback stopped" in `stream_error`. The same goes for a `play` while no speaker is connected. Only `http://` addresses are accepted |
| `play` (no URL) | Start again with the last URL played since boot. Kept in RAM only, so it is lost on a reboot (then `play <url>` is needed). This is what Home Assistant's `media_play` sends after a pause |
| `stop` | Stop the stream and flush the buffer |

A stream that cannot be opened is retried, but not for ever: at once given up on a permanent error (HTTP 4xx except 408 and 429, bad URL, unsupported codec), otherwise after 2 minutes of failures. The unit then reports `stopped`, sets `stream_error` ("stream refused (HTTP 404): the URL is no longer valid, start playback again") and forgets the intent to play, so Music Assistant sees the end of playback instead of a player that retries a dead URL for ever (found after a restart of Home Assistant).

When the server closes the stream, the unit first plays what is still buffered (up to 6 seconds; `stream` stays `playing`) and then asks for the stream once more. A 404 or 410 at that point is the normal end of the music: `stopped`, with an empty `stream_error`.

| `volume <0-100>` | Software volume, stored in NVS |
| `reconnect` | Speaker connected: drop the link cleanly, then page it again (audio holds for about 10 to 15 s and resumes). Not connected: page it now instead of waiting for the next 10 s attempt. Ignored while pairing is busy |
| `restart` | Clean Bluetooth disconnect, then reboot |
| `forget` | Delete the paired speaker, then restart. Not exposed as a plain button |
| `tone_on` / `tone_off` | Test tone |
| `pair_scan [seconds]` | Start an inquiry scan, default 20 s. Only audio sinks are listed. Streaming stops during a scan |
| `pair_select <addr>` | Pair with and store the speaker at this address. Works after a scan, during one (it ends the scan) and without one. The address must look like `aa:bb:cc:dd:ee:ff` |
| `pair_cancel` | Abort a scan, or leave the `ready` state. The old speaker reconnects |
| `setup_portal` | Restart into the setup portal (for boards without a BOOT button); it closes by itself after 10 minutes |
| `discovery_remove` | Delete the announced entities in Home Assistant and switch discovery off |
| `ota <url> <size> <sha256>` | Firmware update: download the image from a plain `http://` address, check size and SHA-256, switch to it and restart (section 9). While it runs every other command except `restart` is ignored (with an `event`) |

Limits: URL up to 383 characters; the MQTT buffer is 768 bytes.

## 5. Pairing flow

1. HA sends `pair_scan`. `pairing` goes `scanning`. The device closes the stream connection (the intent to play is kept: the player reports `waiting_for_speaker`, which Home Assistant shows as paused), **disconnects the current speaker and pauses auto-reconnect** (with the link up, scans found nothing in tests, and paging shares the radio with the scan) and scans for the given time (default 20 s). It handles the scan events itself, because the A2DP library otherwise connects to a match and restarts its scan on its own. For the same reason the library's own scan after boot, which it starts when no speaker is stored, is cancelled: a device without a speaker idles until it is told to pair.
2. When the scan ends, the results are published in `pairing/devices`, a retained JSON array (cleared when a scan starts): `[{"name":"Living room speaker","addr":"aa:bb:cc:dd:ee:ff","rssi":-52}]`. Audio sinks only, at most 8, names cut to 24 characters and cleaned for JSON, strongest first. 8 entries are about 600 bytes, which fits the 768-byte MQTT buffer.
3. `pairing` goes to `ready`. The old speaker stays disconnected while the user chooses. After 120 s without `pair_select` or `pair_cancel`, `pairing` returns to `idle` and auto-reconnect to the old speaker resumes.
4. HA sends `pair_select <addr>`. `pairing` goes `connecting`. On success the speaker is stored (the A2DP library keeps the address, the firmware keeps the name), auto-reconnect is on, `peer` is updated and `pairing` goes `paired`. On failure (the speaker does not accept within a few seconds, or 30 s timeout) `pairing` goes `failed`, the reason is in `stream_error`, and auto-reconnect to the old speaker resumes.
5. The speaker must be in pairing mode for it to appear in a scan and to accept a **first** connection. A speaker in `known` can be chosen without a scan and without pairing mode: `pair_select <addr>` connects by address, and the Bluetooth stack still holds the pairing keys, so it works as long as the speaker is on, free, and still knows this unit.
6. `pairing` stays `paired` or `failed` until the next pairing command. `pair_cancel` returns it to `idle`.
7. Playback that was running before `pair_scan` or `pair_select` resumes by itself when pairing ends, on whichever speaker is connected then: the new speaker after a successful pairing (playback moves over), the old one after a failure, a cancel or the 120 s timeout. Music Assistant sees paused and then playing again, as with a speaker outage. The stream is reopened, so it continues live at Music Assistant's own position, not at the exact spot it was closed.

## 6. Discovery (owned by the firmware)

Published retained, one message per entity, under the standard `homeassistant/` prefix, as
`homeassistant/<component>/<id>/<key>/config`. All entities belong to **one device**
(`ids: [<id>]`, the MAC as a connection, `sw` = firmware version). `unique_id` is `<id>_<key>`. The messages use Home
Assistant's short key names and `~` for the base topic, so each is about 550 bytes and fits the 768-byte MQTT buffer.
They are sent one per loop pass after every MQTT connect (32 messages, about 0.6 s: 26 entities and 6 clean-up messages). Availability for every entity is
`status`, except the "ESP online" sensor itself.

The device name is the setting `name` (default `Audio Streamer <last 6 hex digits>`). It names the place, not the speaker (`Study`, `Living room`): the speaker can be swapped, the ESP32 and its entities stay. The connected speaker is only data, in the "Speaker" sensor. Home Assistant puts it in front of
the entity names, so **a device named `Living room` gets `sensor.living_room_bluetooth`, `number.living_room_volume`, ...**.
Home Assistant fixes these ids when the device is first announced; a later rename only changes the displayed names. Setting `discovery` to 0 (portal checkbox, or `cfg discovery 0`) stops the announcements.
The command `discovery_remove` publishes empty retained messages, which makes Home Assistant delete the entities, and
switches `discovery` off.

| Entity (name) | Kind | Source |
|---|---|---|
| ESP online | binary_sensor (connectivity) | `status` |
| Bluetooth, Stream, Stream info, Pairing | sensor | `bt`, `stream`, `info`, `pairing` |
| Speaker | sensor, name from `peer`, address as attribute | `peer` |
| Volume | number 0 to 100 | `volume` / `cmd` |
| Test beep | switch (optimistic) | `cmd` |
| Reconnect speaker, Restart ESP, Pair new speaker, Cancel pairing; Open setup portal (`entity_category: config`) | button | `cmd` |
| Stream error, Buffer, Underruns, Min free heap, Largest free block, Stack free min, RSSI, WiFi access point, Uptime, Last event, Last boot reason, Firmware | sensor, `entity_category: diagnostic` | `stream_error`, `stats`, `event`, `boot`, `version` |
| Remote | event entity, event types next, previous, play, pause, stop, volume_up, volume_down. Home Assistant offers every type as a trigger in the automation editor (Device or Event entity) | `remote_event` |

Numeric sensors from `stats` carry `state_class: measurement` (long-term statistics) and `expire_after` 60 s.
Messages of entities that are gone are cleared (empty payload) after every connect: the speaker buttons as MQTT device triggers and an "Audio" sensor, both from development versions before the first release.
Not announced on purpose: `forget` (it erases the stored speaker), and the choice of a speaker after a scan, which needs a
list and is done by the custom component.

## 7. Owned by the custom component (`esp_wifi2bt`), not discovery

| Part | What it does |
|---|---|
| Config flow | Units are found by themselves: the retained `version` topic (`esp_wifi2bt/+/version`) starts a "Discovered" card. A unit with another prefix is added by hand with its base topic. The title is the name MQTT discovery gave the device |
| `media_player` "Audio link" | the link Music Assistant plays to: `play_media`, true `media_position` and `media_position_updated_at`, volume. Attaches to the same device as the discovered entities |
| `select` "Choose speaker" | lists the speakers paired before (`known`, minus the one in use) and the ones the last scan found (`pairing/devices`); choosing one sends `pair_select`. Together with the discovered "Pair new speaker" button this pairs a new speaker from a dashboard, and switching back to a known one needs no scan |
| Options: Speaker buttons | a Music Assistant player entity; the buttons on the speaker (`remote`) then act on it (next, previous, play and pause toggle, stop) |
| Options: Forget the stored speaker | confirmation step, then `forget` |
| Logbook | `event` and `boot` messages become `esp_wifi2bt_event` events, described by the integration's `logbook` platform and tied to the device and the player entity, so they show in the Logbook and on the device page |
| Version check | compares `version.protocol` with the supported range (1 to 1) and raises a Repairs issue on a mismatch; the player is unavailable meanwhile |
| `update` "Firmware" | installed version from `version.fw`; the newest of the latest GitHub release and the files in `<config>/esp_wifi2bt/`; Install hands the image to the unit (section 9). Notify only, nothing installs by itself |

The component's entities (an "Audio link" media player and "Choose speaker") belong to the **same device** as the discovered
entities. They do not describe a device themselves: since Home Assistant 2026.8 identifiers are unique per integration, so
joining another integration's device by the identifier `("mqtt", <id>)` no longer works and gives a second device with the
same name. Instead the integration points the entity registry entries at the MQTT device (looked up with
`async_get_device_by_identifier` where it exists), as soon as that device exists, and removes an empty device of its own
left by version 0.1.0.
The integration is tested with the Home Assistant test framework (`tests/` in the repository).

## 8. Versioning

- `version.protocol` is an integer, currently 1. It changes only on a breaking change.
- The component declares the protocol range it supports. Outside it, the media player stays unavailable and a Repairs issue explains which side to update.
- `version.fw` is informational and feeds the `update` entity.

## 9. Firmware update

The ESP32 cannot do TLS next to Bluetooth, so it never talks to GitHub.

1. **Source.** The component looks at the latest GitHub release of the repository (asset `esp_wifi2bt-<version>.bin`
   plus `esp_wifi2bt-<version>.bin.sha256`, checked every 6 hours) and at files `esp_wifi2bt-<version>.bin` in the
   folder `<config>/esp_wifi2bt/` (own builds, checked every 5 minutes or with `homeassistant.update_entity`; a
   `.sha256` next to the file is checked when present). The newest version wins; on a tie the GitHub release.
2. **Check in Home Assistant.** Size (at most 4 MB), the ESP32 image header byte `0xE9` (so a merged/factory image is
   refused) and the checksum.
3. **Hand-over.** A temporary aiohttp server on the Home Assistant host serves the image at
   `http://<host>:<port>/ota/<random token>.bin`, on port 8098 by default (option "Firmware updates"; 0 = any free
   port), so a firewall between the unit and Home Assistant needs one rule (TCP 8098 from the unit to Home Assistant).
   The host address is Home Assistant's own LAN address. The component
   sends `ota <url> <size> <sha256>`. The server stops when the update ends or fails, at the latest after 10 minutes.
4. **On the unit.** The stream stops (heap), the image goes into the spare app slot while its SHA-256 is computed. Only
   if the size and the checksum match and the image is valid does the boot slot change; then a clean restart. A failed
   or interrupted download leaves the running firmware alone. Progress and errors go out on `ota`.
5. **Trial boot.** The Arduino bootloader has no rollback, so the firmware does it: the new image is on trial until it
   has run 60 s with an MQTT connection (then an `event` "firmware updated from X to Y"). If it does not get there
   within 5 minutes, or it boots three times without getting there (a crash loop), it switches back to the previous
   slot. Opening the setup portal ends the trial (someone is at the device).
6. **Integrity, not authenticity.** The checksum protects against a broken download. Anyone who may publish on the
   unit's `cmd` topic can also flash it, as they can already control everything else; the MQTT login is the boundary.
   Signed images are a possible later addition.

If the unit comes back with its old version (the new image failed its trial), the install ends with an error.

The update entity offers Install only when `version.ota` is true; units with older firmware show the new version and
a note to flash once over USB.

## 10. Setup (not MQTT)

- With no WiFi or MQTT settings the device opens its own open WiFi network `esp-wifi2bt-<id>` with a captive setup page (WiFi, MQTT host, port, user, password, topic prefix). Saved passwords are never sent back to the page, and the saved MQTT password is only kept while host, port and user stay the same.
- New WiFi settings are saved as unverified. If the device cannot connect within 30 s of the next boot, it reopens the portal with a hint, and keeps the old values as defaults.
- New MQTT settings are saved as unverified too (flag `mqttok`). If the broker is not reached within 2.5 minutes of the boot, the portal reopens with a hint. Once they have worked, a broker that is down later never opens the portal.
- Holding the BOOT button (GPIO0) for 10 s, the "Open setup portal" button in Home Assistant (command `setup_portal`), or `cfg setup` on the serial console reopens the portal on a configured device. Many boards have no BOOT button within reach, only reset (EN). It closes by itself after 10 minutes.
- The portal also asks for the device name and whether to announce the entities (discovery). Both can be set on the serial console too (`cfg name`, `cfg discovery`).
- At boot, before Bluetooth starts, the unit scans for its WiFi network (normal and passive) and logs every access point of the network; then a plain connect (the ESP32 chooses). After the first MQTT connect it publishes one `event` naming the access point in use and the others it saw. No scan is done while the unit runs. With the access points of the boot scan it moves (with an `event`): once, 45 s after boot and while nothing plays, when it sits on one at least 15 dB weaker than the best; and while playing when the stream runs dry three times within a minute and one at least 10 dB stronger was seen (at most once per 10 minutes). An access point that does not take the unit is skipped for 15 minutes.
- The portal has a page `/update` that takes a `.bin` file from the browser (recovery without USB; no trial boot there).
- For development the serial console edits single settings (`cfg`, `cfg <key> <value>`, `cfg restart`, `cfg erase`).

## 11. Open points

1. MQTT buffer size: one scan result is about 61 bytes, so the 8-entry list should fit the 768-byte buffer; not yet seen with 8 real entries.
2. Signed firmware images (now: checksum only, see section 9).
