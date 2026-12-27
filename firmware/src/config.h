// config.h -- user settings, stored in NVS (namespace "w2bt_cfg"), plus the device identity.
//
// Settings are entered in the setup portal (portal.h), which opens by itself while no WiFi settings
// exist. For development there is also a serial console: "cfg" shows the settings,
// "cfg <key> <value>" changes one, "cfg setup" reopens the portal, "cfg erase" starts over.
//
// Include from main.cpp only (everything is static).
#pragma once
#include <Arduino.h>
#include <Preferences.h>

#define FW_VERSION        "0.6.0-beta.3"

// Test switch, only for the rollback test (see "Testing a rollback" in the README). 1 = this build never connects to MQTT, so when it
// is installed as an update it fails its trial and the unit goes back to the previous firmware after 5 minutes.
// Install such a build only as an update from Home Assistant, never over USB (then there is nothing to go back to,
// and it stays offline until it is flashed again), and never release one.
#define TEST_NO_MQTT      0
#if TEST_NO_MQTT
#warning "TEST_NO_MQTT is on: this build never connects to MQTT (rollback test only)"
#endif
#define PROTOCOL_VERSION  1               // see docs/PROTOCOL.md, section 8

struct Config {
  char     wifiSsid[33];
  char     wifiPass[65];
  char     mqttHost[64];
  uint16_t mqttPort;
  char     mqttUser[33];
  char     mqttPass[65];
  char     prefix[32];                    // MQTT prefix, topics are "<prefix>/<devId>/..."
  char     name[33];                      // name of the device in Home Assistant ("" = "Audio Streamer <id>")
  bool     discovery;                     // announce the entities to Home Assistant (MQTT discovery)
  bool     speakerInitiated;              // also stay connectable so the speaker may connect to us
};

static Config cfg;
static char   devId[24];                  // "esp-wifi2bt-a1b2c3": hostname, Bluetooth name, MQTT client id
static char   baseTopic[64];              // "<prefix>/<devId>"

enum CfgResult { CFG_IGNORED = 0, CFG_DONE = 1, CFG_RESTART = 2 };

static void cfgCopy(char* dst, size_t n, const char* src) {
  strncpy(dst, src ? src : "", n - 1);
  dst[n - 1] = 0;
}

static void cfgDefaults() {
  memset(&cfg, 0, sizeof(cfg));
  cfg.mqttPort = 1883;
  cfgCopy(cfg.prefix, sizeof(cfg.prefix), "esp_wifi2bt");
  cfg.discovery = true;
  cfg.speakerInitiated = false;
}

static void cfgSave() {
  Preferences p;
  p.begin("w2bt_cfg", false);
  p.putUChar("init", 1);
  p.putString("ssid",   cfg.wifiSsid);
  p.putString("wpass",  cfg.wifiPass);
  p.putString("mhost",  cfg.mqttHost);
  p.putUShort("mport",  cfg.mqttPort);
  p.putString("muser",  cfg.mqttUser);
  p.putString("mpass",  cfg.mqttPass);
  p.putString("prefix", cfg.prefix);
  p.putString("name",   cfg.name);
  p.putBool("disc",     cfg.discovery);
  p.putBool("spkinit",  cfg.speakerInitiated);
  p.end();
}

// Small flags kept next to the settings:
//   "wifiok"  1 = the WiFi settings are known to work (also the default, so settings made by an older
//             firmware stay trusted), 0 = entered, not verified yet: if the device cannot connect within
//             30 s of the next boot it reopens the setup portal
//   "portal"  1 = start the setup portal on the next boot (cleared when it starts)
//   "mqttok"  like "wifiok", for the MQTT settings: 0 = changed and not verified yet; if the broker is not reached
//             within about 2.5 minutes of the boot the setup portal reopens (only then: a broker that is down
//             later never opens the portal)
//   "perr"    1 = the last WiFi attempt failed, 2 = the MQTT broker was not reached; the portal shows a hint
static uint8_t cfgFlag(const char* key, uint8_t def) {
  Preferences p; p.begin("w2bt_cfg", false);
  uint8_t v = p.getUChar(key, def);
  p.end();
  return v;
}
static void cfgSetFlag(const char* key, uint8_t v) {
  Preferences p; p.begin("w2bt_cfg", false);
  p.putUChar(key, v);
  p.end();
}

static void cfgMakeIds() {
  const uint64_t m = ESP.getEfuseMac();                              // byte 0 of the MAC is the lowest byte
  snprintf(devId, sizeof(devId), "esp-wifi2bt-%02x%02x%02x",
           (unsigned)((m >> 24) & 0xFF), (unsigned)((m >> 32) & 0xFF), (unsigned)((m >> 40) & 0xFF));
  snprintf(baseTopic, sizeof(baseTopic), "%s/%s", cfg.prefix, devId);
}

static void cfgLoad() {
  Preferences p;
  p.begin("w2bt_cfg", false);
  const bool seeded = p.getUChar("init", 0) == 1;
  cfgDefaults();
  if (seeded) {
    p.getString("ssid",   cfg.wifiSsid, sizeof(cfg.wifiSsid));
    p.getString("wpass",  cfg.wifiPass, sizeof(cfg.wifiPass));
    p.getString("mhost",  cfg.mqttHost, sizeof(cfg.mqttHost));
    cfg.mqttPort = p.getUShort("mport", cfg.mqttPort);
    p.getString("muser",  cfg.mqttUser, sizeof(cfg.mqttUser));
    p.getString("mpass",  cfg.mqttPass, sizeof(cfg.mqttPass));
    p.getString("prefix", cfg.prefix,   sizeof(cfg.prefix));
    p.getString("name",   cfg.name,     sizeof(cfg.name));
    // Settings made by an older firmware have no "disc" key: discovery stays OFF until it is asked for. Home Assistant
    // fixes an entity id when the entity is first created, so a device must not announce itself under a default name
    // before the owner could choose one ("cfg name", then "cfg discovery 1"). New devices start with discovery on.
    cfg.discovery = p.getBool("disc", false);
    cfg.speakerInitiated = p.getBool("spkinit", cfg.speakerInitiated);
  }
  p.end();
  if (!seeded) {
    cfgSave();
    Serial.println("Config: no settings yet");
  }
  cfgMakeIds();
}

// ---- serial console ---------------------------------------------------------------------------
static void cfgPrint() {
  Serial.println("Config (NVS):");
  Serial.printf("  wifi_ssid          %s\n", cfg.wifiSsid[0] ? cfg.wifiSsid : "(empty)");
  Serial.printf("  wifi_pass          %s\n", cfg.wifiPass[0] ? "(set)" : "(empty)");
  Serial.printf("  mqtt_host          %s\n", cfg.mqttHost[0] ? cfg.mqttHost : "(empty)");
  Serial.printf("  mqtt_port          %u\n", (unsigned)cfg.mqttPort);
  Serial.printf("  mqtt_user          %s\n", cfg.mqttUser[0] ? cfg.mqttUser : "(empty)");
  Serial.printf("  mqtt_pass          %s\n", cfg.mqttPass[0] ? "(set)" : "(empty)");
  Serial.printf("  prefix             %s\n", cfg.prefix);
  Serial.printf("  name               %s\n", cfg.name[0] ? cfg.name : "(empty: Audio Streamer <id>)");
  Serial.printf("  discovery          %d\n", cfg.discovery ? 1 : 0);
  Serial.printf("  speaker_initiated  %d\n", cfg.speakerInitiated ? 1 : 0);
  Serial.printf("Device id %s, MQTT base %s\n", devId, baseTopic);
  Serial.println("Change: cfg <key> <value>   Apply: cfg restart   Setup portal: cfg setup   Reset: cfg erase");
}

// The device name ends up in JSON and in entity ids: letters, digits, space, - _ . only.
static bool cfgNameOk(const char* s) {
  size_t n = strlen(s);
  if (n >= sizeof(cfg.name)) return false;
  for (size_t i = 0; i < n; i++) {
    char c = s[i];
    if (!(isalnum((unsigned char)c) || c == ' ' || c == '-' || c == '_' || c == '.')) return false;
  }
  return true;
}

static bool cfgPrefixOk(const char* s) {
  size_t n = strlen(s);
  if (n == 0 || n >= sizeof(cfg.prefix)) return false;
  if (s[0] == '/' || s[n - 1] == '/') return false;
  for (size_t i = 0; i < n; i++) {
    char c = s[i];
    if (!(isalnum((unsigned char)c) || c == '_' || c == '-' || c == '/')) return false;
  }
  return true;
}

// Returns an error text, or nullptr when the value was accepted and saved.
static const char* cfgSet(const char* key, const char* val) {
  bool wifiChanged = false, mqttChanged = false;
  if      (!strcmp(key, "wifi_ssid")) { if (strlen(val) >= sizeof(cfg.wifiSsid)) return "too long (max 32)";  cfgCopy(cfg.wifiSsid, sizeof(cfg.wifiSsid), val); wifiChanged = true; }
  else if (!strcmp(key, "wifi_pass")) { if (strlen(val) >= sizeof(cfg.wifiPass)) return "too long (max 64)";  cfgCopy(cfg.wifiPass, sizeof(cfg.wifiPass), val); wifiChanged = true; }
  else if (!strcmp(key, "mqtt_host")) { mqttChanged = true; if (strlen(val) >= sizeof(cfg.mqttHost)) return "too long (max 63)";  cfgCopy(cfg.mqttHost, sizeof(cfg.mqttHost), val); }
  else if (!strcmp(key, "mqtt_user")) { mqttChanged = true; if (strlen(val) >= sizeof(cfg.mqttUser)) return "too long (max 32)";  cfgCopy(cfg.mqttUser, sizeof(cfg.mqttUser), val); }
  else if (!strcmp(key, "mqtt_pass")) { mqttChanged = true; if (strlen(val) >= sizeof(cfg.mqttPass)) return "too long (max 64)";  cfgCopy(cfg.mqttPass, sizeof(cfg.mqttPass), val); }
  else if (!strcmp(key, "mqtt_port")) {
    mqttChanged = true;
    long v = atol(val);
    if (v < 1 || v > 65535) return "must be 1 to 65535";
    cfg.mqttPort = (uint16_t)v;
  }
  else if (!strcmp(key, "prefix")) {
    if (!cfgPrefixOk(val)) return "letters, digits, _ - and / only, no leading or trailing /, max 31";
    cfgCopy(cfg.prefix, sizeof(cfg.prefix), val);
  }
  else if (!strcmp(key, "name")) {
    if (!cfgNameOk(val)) return "letters, digits, space, - _ . only, max 32";
    cfgCopy(cfg.name, sizeof(cfg.name), val);
  }
  else if (!strcmp(key, "discovery")) {
    if (strcmp(val, "0") && strcmp(val, "1")) return "must be 0 or 1";
    cfg.discovery = (val[0] == '1');
  }
  else if (!strcmp(key, "speaker_initiated")) {
    if (strcmp(val, "0") && strcmp(val, "1")) return "must be 0 or 1";
    cfg.speakerInitiated = (val[0] == '1');
  }
  else return "unknown key (type cfg for the list)";
  cfgSave();
  if (wifiChanged) cfgSetFlag("wifiok", 0);                          // verified on the next boot
  if (mqttChanged) cfgSetFlag("mqttok", 0);                          // verified by the first MQTT connection
  return nullptr;
}

// Handles one console line. Lines that do not start with "cfg" are ignored.
static CfgResult cfgShell(const char* line) {
  while (*line == ' ') line++;
  if (strncmp(line, "cfg", 3) != 0 || (line[3] != 0 && line[3] != ' ')) return CFG_IGNORED;
  line += 3;
  while (*line == ' ') line++;

  if (*line == 0 || !strcmp(line, "show") || !strcmp(line, "help")) { cfgPrint(); return CFG_DONE; }
  if (!strcmp(line, "restart")) return CFG_RESTART;
  if (!strcmp(line, "setup")) {
    cfgSetFlag("portal", 1);
    Serial.println("Restarting into the setup portal.");
    return CFG_RESTART;
  }
  if (!strcmp(line, "erase")) {
    Preferences p; p.begin("w2bt_cfg", false); p.clear(); p.end();
    Serial.println("Config erased. The setup portal opens after \"cfg restart\".");
    return CFG_DONE;
  }

  char key[24]; size_t k = 0;
  while (*line && *line != ' ' && k < sizeof(key) - 1) key[k++] = *line++;
  key[k] = 0;
  while (*line == ' ') line++;
  char val[96]; cfgCopy(val, sizeof(val), line);
  for (int i = (int)strlen(val) - 1; i >= 0 && (val[i] == ' ' || val[i] == '\t'); i--) val[i] = 0;   // trim the end

  if (*line == 0 && strcmp(key, "mqtt_user") != 0 && strcmp(key, "mqtt_pass") != 0 && strcmp(key, "wifi_pass") != 0 && strcmp(key, "name") != 0) {
    Serial.println("cfg: a value is needed (only wifi_pass, mqtt_user, mqtt_pass and name can be emptied by giving none)");
    return CFG_DONE;
  }
  const char* err = cfgSet(key, val);
  if (err) Serial.printf("cfg: %s: %s\n", key, err);
  else     Serial.printf("cfg: %s saved. Type \"cfg restart\" to apply.\n", key);
  return CFG_DONE;
}
