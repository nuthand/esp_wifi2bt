# Changelog

## 0.6.0

The first official release. It works the same as 0.6.0-beta.3.

- Plays music from Music Assistant on any Bluetooth speaker, receiver or pair of headphones, through an ESP32 with PSRAM.
- Installation from the browser with the web flasher, then a setup page for WiFi, MQTT and the device name.
- Pairing, volume, speaker choice and status in Home Assistant, without YAML. Up to 6 speakers are remembered.
- Buttons on the speaker or headphones can control Music Assistant.
- Firmware updates from Home Assistant, with an automatic return to the previous version when a new one does not work.

Known problem: once, the Bluetooth connection was lost and only came back after a restart of the ESP32. See Troubleshooting in the README.

## 0.6.0-beta.3

- The last song in the queue plays to its end. The last 3 seconds or so used to be cut off.
- The end of the queue is no longer reported as an error (HTTP 404) in Home Assistant.
- Setup portal: a Show/Hide button for the passwords while you type them, and a progress bar for the firmware upload.

## 0.6.0-beta.2

- Web flasher: keeps the settings when you do not erase the device. It used to wipe them always.
- Setup portal: the saved MQTT password is only used for the host, port and user it was entered for.
- Playback ends when the speaker stays away, instead of starting again whenever it comes back: after 30 seconds by Music
  Assistant's default setting, after 2 minutes at most by the unit itself.
- A new song is no longer lost when the previous stream address fails at that moment.
- Moving to a stronger access point also works after pairing or switching speakers.
- The Firmware entity stays available when firmware and integration do not match, so that you can update.
- Adding a unit again with another MQTT prefix moves it to that prefix.
- Removed the unused HTTPS code: the firmware is about 120 KB smaller.
- Tests also run on a current Home Assistant (2026.10).

## 0.6.0-beta.1

First public beta.

- Firmware: HTTP MP3 stream from Music Assistant to a Bluetooth speaker or headphones (A2DP, SBC), with a PSRAM buffer
  that holds the stream while the speaker is off for up to 2 minutes.
- Setup portal on first start: WiFi, MQTT, device name. Reopens by itself when new WiFi or MQTT settings do not work.
- Pairing from Home Assistant, up to 6 remembered speakers, switching without a new scan.
- MQTT discovery: 26 entities, no YAML. Speaker buttons and volume follow into Home Assistant.
- Home Assistant integration: finds units by itself, "Audio link" media player for Music Assistant, "Choose speaker",
  Logbook entries, firmware updates from GitHub releases or own builds, with automatic rollback.
- Web flasher for the first installation.
