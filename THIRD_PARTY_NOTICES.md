# Third-party software

The firmware is built with these libraries. Their licenses apply to their code; the MIT license in `LICENSE` covers the
rest of this repository.

| Component | Where | License |
| --- | --- | --- |
| [minimp3](https://github.com/lieff/minimp3) by lieff | `firmware/src/minimp3.h` (included in this repository) | CC0 1.0 (public domain dedication) |
| [ESP32-A2DP](https://github.com/pschatzmann/ESP32-A2DP) by Phil Schatzmann | downloaded at build time (`firmware/platformio.ini`) | Apache License 2.0 |
| [PubSubClient](https://github.com/knolleary/pubsubclient) by Nicholas O'Leary | downloaded at build time | MIT |
| [Arduino core for the ESP32](https://github.com/espressif/arduino-esp32) and ESP-IDF by Espressif | downloaded at build time | LGPL 2.1 (Arduino core), Apache License 2.0 (ESP-IDF) |

The prebuilt firmware images attached to releases contain these libraries in compiled form. The Apache License 2.0 and
the other licenses are available at the links above. No changes were made to the downloaded libraries; the firmware
extends ESP32-A2DP's `BluetoothA2DPSource` class in its own code.

The web flasher page loads [ESP Web Tools](https://github.com/esphome/esp-web-tools) (Apache License 2.0) from a CDN.
