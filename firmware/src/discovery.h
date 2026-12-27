// discovery.h -- MQTT discovery: the firmware announces its entities to Home Assistant, so no YAML is needed
// (docs/PROTOCOL.md, section 6). One retained config message per entity, all grouped in one device.
//
// The messages use the short key names that Home Assistant accepts (stat_t, cmd_t, ...) and "~" for the base
// topic, to stay far below the 768 byte MQTT buffer. They are published one per loop() pass by discoveryTick()
// in main.cpp, after every MQTT connect.
//
// Entity names are short: Home Assistant puts the device name in front, so a device called "Living room" gets
// sensor.living_room_bluetooth, number.living_room_volume, and so on.
//
// Include from main.cpp only, after config.h (everything is static).
#pragma once
#include <Arduino.h>
#include "config.h"

struct DiscEntity {
  const char* comp;      // Home Assistant platform
  const char* key;       // unique id suffix and last part of the config topic
  const char* name;      // entity name (the device name is put in front of it by Home Assistant)
  const char* extra;     // JSON members specific to this entity
  bool        avail;     // follow the "status" topic (online/offline)
};

static const DiscEntity DISC_ENTITIES[] = {
  // ---- main entities ----
  {"binary_sensor", "online",      "ESP online",        R"("stat_t":"~/status","pl_on":"online","pl_off":"offline","dev_cla":"connectivity")", false},
  {"sensor",        "bt",          "Bluetooth",         R"("stat_t":"~/bt","icon":"mdi:bluetooth")", true},
  {"sensor",        "stream",      "Stream",            R"("stat_t":"~/stream","icon":"mdi:radio")", true},
  {"sensor",        "info",        "Stream info",       R"("stat_t":"~/info")", true},
  {"sensor",        "peer",        "Speaker",           R"("stat_t":"~/peer","val_tpl":"{{ value_json.name or value_json.addr or 'none' }}","json_attr_t":"~/peer","icon":"mdi:speaker-bluetooth")", true},
  {"sensor",        "pairing",     "Pairing",           R"("stat_t":"~/pairing","icon":"mdi:bluetooth-audio")", true},
  {"number",        "volume",      "Volume",            R"("stat_t":"~/volume","cmd_t":"~/cmd","cmd_tpl":"volume {{ value | int }}","min":0,"max":100,"step":1,"mode":"slider","unit_of_meas":"%","icon":"mdi:volume-high")", true},
  {"switch",        "test_beep",   "Test beep",         R"("cmd_t":"~/cmd","pl_on":"tone_on","pl_off":"tone_off","opt":true,"icon":"mdi:music-note")", true},
  {"button",        "reconnect",   "Reconnect speaker", R"("cmd_t":"~/cmd","pl_prs":"reconnect","icon":"mdi:bluetooth-connect")", true},
  {"button",        "restart",     "Restart ESP",       R"("cmd_t":"~/cmd","pl_prs":"restart","dev_cla":"restart")", true},
  {"button",        "setup_portal","Open setup portal", R"("cmd_t":"~/cmd","pl_prs":"setup_portal","icon":"mdi:wifi-cog","ent_cat":"config")", true},
  {"button",        "pair",        "Pair new speaker",  R"("cmd_t":"~/cmd","pl_prs":"pair_scan","icon":"mdi:bluetooth-audio")", true},
  {"button",        "pair_cancel", "Cancel pairing",    R"("cmd_t":"~/cmd","pl_prs":"pair_cancel","icon":"mdi:bluetooth-off")", true},
  // Buttons on the speaker or headphones. Home Assistant offers each event type as a trigger in the automation editor
  // (Device, or Event entity). The firmware publishes {"event_type":"next"} on "remote_event" for it.
  {"event",         "remote",      "Remote",            R"("stat_t":"~/remote_event","event_types":["next","previous","play","pause","stop","volume_up","volume_down"],"icon":"mdi:remote")", true},
  // ---- diagnostics ----
  {"sensor",        "stream_error","Stream error",      R"("stat_t":"~/stream_error","ent_cat":"diagnostic")", true},
  {"sensor",        "buf_s",       "Buffer",            R"("stat_t":"~/stats","val_tpl":"{{ value_json.buf_s }}","unit_of_meas":"s","stat_cla":"measurement","exp_aft":60,"ent_cat":"diagnostic")", true},
  {"sensor",        "underruns",   "Underruns",         R"("stat_t":"~/stats","val_tpl":"{{ value_json.underruns }}","stat_cla":"measurement","exp_aft":60,"ent_cat":"diagnostic")", true},
  {"sensor",        "min_heap",    "Min free heap",     R"("stat_t":"~/stats","val_tpl":"{{ value_json.min_heap }}","unit_of_meas":"B","stat_cla":"measurement","exp_aft":60,"ent_cat":"diagnostic")", true},
  {"sensor",        "max_blk",     "Largest free block",R"("stat_t":"~/stats","val_tpl":"{{ value_json.max_blk }}","unit_of_meas":"B","stat_cla":"measurement","exp_aft":60,"ent_cat":"diagnostic")", true},
  {"sensor",        "stack_free_min","Stack free min",  R"("stat_t":"~/stats","val_tpl":"{{ value_json.stack_free_min }}","unit_of_meas":"B","stat_cla":"measurement","exp_aft":60,"ent_cat":"diagnostic")", true},
  {"sensor",        "rssi",        "RSSI",              R"("stat_t":"~/stats","val_tpl":"{{ value_json.rssi }}","unit_of_meas":"dBm","dev_cla":"signal_strength","stat_cla":"measurement","exp_aft":60,"ent_cat":"diagnostic")", true},
  {"sensor",        "bssid",       "WiFi access point", R"("stat_t":"~/stats","val_tpl":"{{ value_json.bssid }}","exp_aft":60,"ent_cat":"diagnostic")", true},
  {"sensor",        "up_s",        "Uptime",            R"("stat_t":"~/stats","val_tpl":"{{ value_json.up_s }}","unit_of_meas":"s","dev_cla":"duration","stat_cla":"measurement","exp_aft":60,"ent_cat":"diagnostic")", true},
  {"sensor",        "event",       "Last event",        R"("stat_t":"~/event","ent_cat":"diagnostic")", true},
  {"sensor",        "boot",        "Last boot reason",  R"("stat_t":"~/boot","ent_cat":"diagnostic")", true},
  {"sensor",        "fw",          "Firmware",          R"("stat_t":"~/version","val_tpl":"{{ value_json.fw }}","ent_cat":"diagnostic")", true},
};
#define DISC_ENTITY_COUNT  (sizeof(DISC_ENTITIES) / sizeof(DISC_ENTITIES[0]))

// Entities that earlier firmware announced and that are gone: their old retained messages are removed (empty payload)
// after every connect, so Home Assistant drops them and nothing stale is left on the broker.
//  - device_automation remote_*: the speaker buttons as device triggers (0.3.0 to 0.3.5), replaced by the "Remote" event
//  - sensor audio: the A2DP audio state; a Bluetooth source almost never gets one, so it was "unknown" nearly always
struct DiscLegacy { const char* comp; const char* key; };
static const DiscLegacy DISC_LEGACY[] = {
  {"device_automation", "remote_next"}, {"device_automation", "remote_previous"}, {"device_automation", "remote_play"},
  {"device_automation", "remote_pause"}, {"device_automation", "remote_stop"}, {"sensor", "audio"},
};
#define DISC_LEGACY_COUNT  (sizeof(DISC_LEGACY) / sizeof(DISC_LEGACY[0]))

#define DISC_TOTAL         (DISC_ENTITY_COUNT + DISC_LEGACY_COUNT)
static bool discIsCleanup(size_t idx) { return idx >= DISC_ENTITY_COUNT && idx < DISC_TOTAL; }

// "Audio Streamer a1b2c3", or the name the user chose
static void discDeviceName(char* out, size_t n) {
  if (cfg.name[0]) cfgCopy(out, n, cfg.name);
  else             snprintf(out, n, "Audio Streamer %s", devId + 12);     // devId is "esp-wifi2bt-" plus 6 hex digits
}

static void discMac(char out[18]) {
  const uint64_t m = ESP.getEfuseMac();
  snprintf(out, 18, "%02x:%02x:%02x:%02x:%02x:%02x", (unsigned)(m & 0xFF), (unsigned)((m >> 8) & 0xFF),
           (unsigned)((m >> 16) & 0xFF), (unsigned)((m >> 24) & 0xFF), (unsigned)((m >> 32) & 0xFF),
           (unsigned)((m >> 40) & 0xFF));
}

// The "dev" object that ties all entities to one device.
static size_t discDevice(char* out, size_t n) {
  char name[40], mac[18];
  discDeviceName(name, sizeof(name));
  discMac(mac);
  int w = snprintf(out, n, "{\"ids\":[\"%s\"],\"cns\":[[\"mac\",\"%s\"]],\"name\":\"%s\","
                   "\"mf\":\"ESP Bluetooth Audio Streamer\",\"mdl\":\"ESP32 with PSRAM\",\"sw\":\"%s\"}",
                   devId, mac, name, FW_VERSION);
  return (w > 0 && (size_t)w < n) ? (size_t)w : 0;
}

// Builds config message number idx (0 .. DISC_TOTAL-1): its topic and its JSON payload.
// Returns the payload length, or 0 if idx is out of range or the buffers are too small. For a clean-up message
// (discIsCleanup) it returns 1 with an empty payload: only the topic matters, the caller publishes nothing.
static size_t discBuild(size_t idx, char* topic, size_t topicLen, char* payload, size_t payloadLen) {
  char dev[256];
  if (discDevice(dev, sizeof(dev)) == 0) return 0;
  int w;
  if (idx < DISC_ENTITY_COUNT) {
    const DiscEntity& e = DISC_ENTITIES[idx];
    snprintf(topic, topicLen, "homeassistant/%s/%s/%s/config", e.comp, devId, e.key);
    w = snprintf(payload, payloadLen, "{\"~\":\"%s\",\"name\":\"%s\",\"uniq_id\":\"%s_%s\"%s,%s,\"dev\":%s}",
                 baseTopic, e.name, devId, e.key,
                 e.avail ? ",\"avty_t\":\"~/status\",\"pl_avail\":\"online\",\"pl_not_avail\":\"offline\"" : "",
                 e.extra, dev);
  } else if (idx < DISC_TOTAL) {
    const DiscLegacy& l = DISC_LEGACY[idx - DISC_ENTITY_COUNT];
    snprintf(topic, topicLen, "homeassistant/%s/%s/%s/config", l.comp, devId, l.key);
    if (payloadLen) payload[0] = 0;
    return 1;
  } else {
    return 0;
  }
  return (w > 0 && (size_t)w < payloadLen) ? (size_t)w : 0;
}
