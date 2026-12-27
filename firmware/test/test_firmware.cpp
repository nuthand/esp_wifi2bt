// Host tests for the pure logic of the firmware headers: config.h, pairing.h, portal.h, discovery.h.
// Run with ./run.sh (needs only g++ and python3). Not a simulation of the hardware: the Arduino and ESP32 parts are
// stubbed in stubs/. "dump" mode prints all discovery messages for check_discovery.py.
#include "config.h"
#include "pairing.h"
#include "portal.h"
#include "discovery.h"
#include "ota_util.h"
#include <assert.h>

static esp_bt_gap_cb_param_t resp(const uint8_t bda[6], const char* name, uint32_t cod, int8_t rssi, esp_bt_gap_dev_prop_t* props) {
  esp_bt_gap_cb_param_t p; memcpy(p.disc_res.bda, bda, 6);
  static uint32_t codv; static int8_t rv; codv = cod; rv = rssi;
  int n = 0;
  props[n++] = { ESP_BT_GAP_DEV_PROP_COD, 4, &codv };
  props[n++] = { ESP_BT_GAP_DEV_PROP_RSSI, 1, &rv };
  if (name) props[n++] = { ESP_BT_GAP_DEV_PROP_BDNAME, (int)strlen(name), (void*)name };
  p.disc_res.num_prop = n; p.disc_res.prop = props;
  return p;
}

static void test_mac() {
  uint8_t m[6];
  assert(pairParseMac("00:1b:66:aa:bb:01", m) && m[0] == 0x00 && m[1] == 0x1b && m[5] == 0x01);
  assert(pairParseMac("00-1B-66-AA-BB-01", m));
  assert(!pairParseMac("00:1b:66:aa:bb", m) && !pairParseMac("zz:1b:66:aa:bb:01", m) && !pairParseMac("00:00:00:00:00:00", m));
  assert(!pairParseMac("00:1b:66:aa:bb:016", m) && !pairParseMac(nullptr, m) && !pairParseMac("00;1b:66:aa:bb:01", m));
  char as[18]; pairFormatMac(m, as); assert(!strcmp(as, "00:1b:66:aa:bb:01"));
}

static void test_scan_results() {
  pairHitsReset();
  esp_bt_gap_dev_prop_t pr[4];
  uint8_t a1[6] = {1,1,1,1,1,1}, a2[6] = {2,2,2,2,2,2}, a3[6] = {3,3,3,3,3,3}, a4[6] = {4,4,4,4,4,4};
  esp_bt_gap_cb_param_t r;
  r = resp(a1, "Living room speaker", 0x240418, -60, pr); pairHitsAdd(&r);
  r = resp(a2, "Phone", 0x5A020C, -30, pr);      pairHitsAdd(&r);                  // not audio
  r = resp(a3, "Headphones", 0x240404, -40, pr); pairHitsAdd(&r);
  r = resp(a1, nullptr, 0x240418, -47, pr);      pairHitsAdd(&r);                  // again: rssi refined, name kept
  r = resp(a4, nullptr, 0x240404, -90, pr);      pairHitsAdd(&r);                  // audio without a name
  assert(g_hits.n == 4 && g_hits.responses == 5 && g_hits.hit[0].rssi == -47);
  assert(pairHitName(a1) && !strcmp(pairHitName(a1), "Living room speaker") && !pairHitName(a4));
  char list[640]; size_t len = pairBuildList(list, sizeof(list));
  assert(len == strlen(list) && strstr(list, "Living room speaker") && strstr(list, "Headphones") && !strstr(list, "Phone"));
  assert(strstr(list, "Headphones") < strstr(list, "Living room speaker"));                 // strongest first
  pairHitsReset(); r = resp(a2, "Phone \"X\"\\", 0x240404, -30, pr); pairHitsAdd(&r);
  pairBuildList(list, sizeof(list)); assert(strstr(list, "Phone _X__"));          // JSON-safe
  pairHitsReset();
  for (int i = 0; i < 24; i++) { uint8_t a[6] = {9,9,9,9,9,(uint8_t)(i + 1)}; char nm[40]; snprintf(nm, sizeof(nm), "Speaker with a really long name %d", i); r = resp(a, nm, 0x240404, -40 - i, pr); pairHitsAdd(&r); }
  len = pairBuildList(list, sizeof(list));
  int objs = 0; for (size_t i = 0; i < len; i++) if (list[i] == '{') objs++;
  assert(objs == 8 && list[0] == '[' && list[len - 1] == ']' && len < 690);       // fits the 768 byte MQTT buffer
  char tiny[40]; size_t tl = pairBuildList(tiny, sizeof(tiny)); assert(tl == strlen(tiny) && tl < sizeof(tiny) && tiny[tl - 1] == ']');
}

static void test_peer_and_known_speakers() {
  Preferences clean; clean.begin("x", false); clean.clear(); clean.end();
  pairPeerSave("00:1b:66:aa:bb:01", "Living room speaker");
  char ad[18], nm[33]; pairPeerLoad(ad, nm); assert(!strcmp(ad, "00:1b:66:aa:bb:01") && !strcmp(nm, "Living room speaker"));

  g_knownN = 0; pairKnownLoad(); assert(g_knownN == 0);
  assert(pairKnownAdd("00:1b:66:aa:bb:01", "Living room speaker") && g_knownN == 1);
  assert(pairKnownAdd("00:1b:66:aa:bb:02", "Headphones") && g_knownN == 2);
  assert(!strcmp(g_known[0].addr, "00:1b:66:aa:bb:02") && !strcmp(g_known[1].addr, "00:1b:66:aa:bb:01"));     // newest first
  assert(pairKnownAdd("00:1b:66:aa:bb:01", "") && !strcmp(g_known[0].addr, "00:1b:66:aa:bb:01") && !strcmp(g_known[0].name, "Living room speaker"));  // moved up, name kept
  assert(!pairKnownAdd("00:1b:66:aa:bb:01", "") && !pairKnownAdd("00:1B:66:AA:BB:01", "Living room speaker"));                    // nothing new
  assert(pairKnownAdd("00:1b:66:aa:bb:01", "Living room speaker (new name)") && !strcmp(g_known[0].name, "Living room speaker (new name)"));
  assert(pairKnownAdd("", "x") == false && pairKnownAdd(nullptr, "x") == false);

  // it survives a reboot, and forgetting the current speaker does not wipe the list
  g_knownN = 0; memset(g_known, 0, sizeof(g_known)); pairKnownLoad();
  assert(g_knownN == 2 && !strcmp(g_known[0].name, "Living room speaker (new name)") && !strcmp(g_known[1].name, "Headphones"));
  pairPeerClear(); pairPeerLoad(ad, nm); assert(!ad[0] && !nm[0]);
  g_knownN = 0; pairKnownLoad(); assert(g_knownN == 2);

  char json[560]; size_t len = pairKnownJson(json, sizeof(json));
  assert(len == strlen(json) && json[0] == '[' && json[len - 1] == ']');
  assert(strstr(json, "{\"name\":\"Headphones\",\"addr\":\"00:1b:66:aa:bb:02\"}"));

  // a full list drops the oldest, removal closes the gap
  for (int i = 0; i < 8; i++) { char a[18]; snprintf(a, sizeof(a), "00:00:00:00:00:%02x", i + 1); pairKnownAdd(a, "Speaker"); }
  assert(g_knownN == PAIR_KNOWN_MAX && !strcmp(g_known[0].addr, "00:00:00:00:00:08"));
  assert(pairKnownFind("00:1b:66:aa:bb:02") < 0);                                  // the headphones fell off
  assert(pairKnownRemove("00:00:00:00:00:08") && g_knownN == PAIR_KNOWN_MAX - 1 && !strcmp(g_known[0].addr, "00:00:00:00:00:07"));
  assert(!pairKnownRemove("aa:aa:aa:aa:aa:aa"));
  len = pairKnownJson(json, sizeof(json)); assert(len < 560 && json[len - 1] == ']');
  char tiny[30]; size_t tl = pairKnownJson(tiny, sizeof(tiny)); assert(tl == strlen(tiny) && tiny[tl - 1] == ']');
  g_knownN = 0; pairKnownLoad(); assert(g_knownN == PAIR_KNOWN_MAX - 1);          // saved after every change
}

static void test_config() {
  Preferences clean; clean.begin("x", false); clean.clear(); clean.end();
  cfgLoad();
  assert(!cfg.wifiSsid[0] && cfg.mqttPort == 1883 && !strcmp(cfg.prefix, "esp_wifi2bt") && cfg.discovery && !cfg.name[0]);
  assert(!strcmp(devId, "esp-wifi2bt-d3e2f1") && !strcmp(baseTopic, "esp_wifi2bt/esp-wifi2bt-d3e2f1"));
  assert(cfgShell("hello") == CFG_IGNORED && cfgShell("cfgx") == CFG_IGNORED);
  assert(cfgFlag("wifiok", 1) == 1);
  assert(cfgShell("cfg wifi_ssid My Home Net  ") == CFG_DONE && !strcmp(cfg.wifiSsid, "My Home Net") && cfgFlag("wifiok", 1) == 0);
  cfgSetFlag("wifiok", 1);
  assert(cfgShell("cfg mqtt_host broker.local") == CFG_DONE && cfgFlag("wifiok", 1) == 1);
  assert(cfgShell("cfg prefix home/audio") == CFG_DONE && !strcmp(cfg.prefix, "home/audio"));
  assert(cfgShell("cfg prefix /bad") == CFG_DONE && cfgShell("cfg prefix has space") == CFG_DONE && !strcmp(cfg.prefix, "home/audio"));
  assert(cfgShell("cfg mqtt_port 99999") == CFG_DONE && cfg.mqttPort == 1883);
  assert(cfgShell("cfg mqtt_port 1884") == CFG_DONE && cfg.mqttPort == 1884);
  assert(cfgShell("cfg wifi_pass") == CFG_DONE && !cfg.wifiPass[0]);                // an open network
  assert(cfgShell("cfg setup") == CFG_RESTART && cfgFlag("portal", 0) == 1);
  assert(cfgShell("cfg bt_match Speaker") == CFG_DONE);                                // gone: reported as unknown key
  assert(cfgShell("cfg name Living room.2") == CFG_DONE && !strcmp(cfg.name, "Living room.2"));
  assert(cfgShell("cfg name bad\"name") == CFG_DONE && !strcmp(cfg.name, "Living room.2"));
  assert(cfgShell("cfg name 0123456789012345678901234567890123") == CFG_DONE && !strcmp(cfg.name, "Living room.2"));
  assert(cfgShell("cfg name") == CFG_DONE && !cfg.name[0]);
  assert(cfgShell("cfg discovery 0") == CFG_DONE && !cfg.discovery);
  assert(cfgShell("cfg discovery 2") == CFG_DONE && !cfg.discovery);
  cfgSet("name", "Living room"); cfgSet("discovery", "1"); cfgLoad();                   // survives a reload
  assert(!strcmp(cfg.name, "Living room") && cfg.discovery && !strcmp(cfg.prefix, "home/audio") && !strcmp(baseTopic, "home/audio/esp-wifi2bt-d3e2f1"));
  // an update from older settings must not start announcing itself under a default name
  { Preferences q; q.begin("x", false); q.clear(); q.putUChar("init", 1); q.putString("ssid", "OldNet"); q.putString("mhost", "broker"); q.putUShort("mport", 1883); q.end(); }
  cfgLoad(); assert(!strcmp(cfg.wifiSsid, "OldNet") && !cfg.discovery);
  cfgSet("discovery", "1"); cfgLoad(); assert(cfg.discovery);
  { Preferences q; q.begin("x", false); q.clear(); q.end(); }
  cfgLoad(); assert(cfg.discovery);                                                   // a brand-new device: on
}

static void test_portal() {
  assert(std::string(htmlEsc("<>&\"'")) == "&lt;&gt;&amp;&quot;&#39;");
  cfgSet("wifi_ssid", "MyNet"); cfgSet("wifi_pass", "secret-password-123"); cfgSet("mqtt_pass", "mqtt-secret-456"); cfgSet("discovery", "1");
  g_msg = ""; String page = portalForm();
  assert(page.find("name=ssid") != std::string::npos && page.find("name=mhost") != std::string::npos && page.find("name=name") != std::string::npos);
  assert(page.find("MyNet") != std::string::npos && page.find("checked") != std::string::npos);
  assert(page.find("secret-password-123") == std::string::npos && page.find("mqtt-secret-456") == std::string::npos);   // saved secrets never reach the page
  assert(page.find("Name the place, not the speaker") != std::string::npos);
  cfgSet("wifi_pass", "s3cret-wifi"); cfgSet("mqtt_pass", "s3cret-mqtt"); page = portalForm();
  assert(page.find("s3cret") == std::string::npos);                                 // saved passwords never reach the page
  assert(page.find(PORTAL_PW_JS) != std::string::npos);                             // Show/Hide buttons
  String up = portalUpdateForm();
  assert(up.find("method=post action=/update enctype=multipart/form-data") != std::string::npos);   // works without JavaScript too
  assert(up.find("<progress") != std::string::npos);
  cfgSet("discovery", "0"); page = portalForm(); assert(page.find("checked") == std::string::npos);
}

// The saved MQTT password must never go to a broker other than the one it was entered for.
static void test_portal_password() {
  WebServer web(80); g_web = &web;
  cfgSet("wifi_ssid", "MyNet"); cfgSet("wifi_pass", "wifi-secret"); cfgSet("mqtt_host", "broker"); cfgSet("mqtt_port", "1883");
  cfgSet("mqtt_user", "ha"); cfgSet("mqtt_pass", "mqtt-secret");
  auto save = [](const char* ssid, const char* host, const char* port, const char* user, const char* pass) {
    stubArgs = {{"ssid", ssid}, {"mhost", host}, {"mport", port}, {"muser", user}, {"mpass", pass}, {"wpass", ""}, {"name", ""}, {"prefix", ""}};
    portalSave(); return stubLastCode;
  };
  assert(save("MyNet", "broker", "1883", "ha", "") == 200 && !strcmp(cfg.mqttPass, "mqtt-secret") && !strcmp(cfg.wifiPass, "wifi-secret"));
  assert(save("MyNet", "evil.example", "1883", "ha", "") == 400 && !strcmp(cfg.mqttHost, "broker"));     // another host
  assert(save("MyNet", "broker", "1884", "ha", "") == 400 && cfg.mqttPort == 1883);                       // another port
  assert(save("MyNet", "broker", "1883", "other", "") == 400 && !strcmp(cfg.mqttUser, "ha"));            // another user
  assert(save("MyNet", "new", "1883", "ha", "typed-again") == 200 && !strcmp(cfg.mqttHost, "new") && !strcmp(cfg.mqttPass, "typed-again"));
  assert(save("OtherNet", "open", "1883", "", "") == 200 && !cfg.mqttPass[0] && !cfg.wifiPass[0]);        // no login: nothing is kept
  g_web = nullptr; g_msg = "";
  puts("portal keeps the MQTT password only for the same broker and user ok");
}

static void test_discovery_counts() {
  cfgLoad();
  assert(DISC_ENTITY_COUNT == 26 && DISC_LEGACY_COUNT == 6 && DISC_TOTAL == 32);
  for (size_t i = 0; i < DISC_ENTITY_COUNT; i++) assert(strcmp(DISC_ENTITIES[i].key, "audio") != 0);     // the audio sensor is gone
  char topic[96], payload[720];
  bool sawAudioCleanup = false;
  for (size_t i = DISC_ENTITY_COUNT; i < DISC_TOTAL; i++) {
    assert(discIsCleanup(i) && discBuild(i, topic, sizeof(topic), payload, sizeof(payload)) == 1 && payload[0] == 0);
    if (strstr(topic, "/sensor/") && strstr(topic, "/audio/config")) sawAudioCleanup = true;
  }
  assert(sawAudioCleanup && !discIsCleanup(0) && discBuild(DISC_TOTAL, topic, sizeof(topic), payload, sizeof(payload)) == 0);
}


static void test_ota_cmd() {
  char url[400]; uint32_t size = 0; uint8_t sha[32];
  const char* h = "9f86d081884c7d659a2feaa0c55ad015a3bf4f1b2b0b822cd15d6c15b0f00a08";
  char cmd[600];
  snprintf(cmd, sizeof(cmd), "http://192.168.1.10:41234/ota/abc.bin 1234567 %s", h);
  assert(otaParseCmd(cmd, url, sizeof(url), &size, sha));
  assert(!strcmp(url, "http://192.168.1.10:41234/ota/abc.bin") && size == 1234567 && sha[0] == 0x9f && sha[31] == 0x08);
  snprintf(cmd, sizeof(cmd), "  http://h/x.bin   10   %s  ", h);                       // extra spaces are fine
  assert(otaParseCmd(cmd, url, sizeof(url), &size, sha) && size == 10);
  snprintf(cmd, sizeof(cmd), "https://h/x.bin 10 %s", h);  assert(!otaParseCmd(cmd, url, sizeof(url), &size, sha));   // no TLS
  snprintf(cmd, sizeof(cmd), "http://h/x.bin 0 %s", h);    assert(!otaParseCmd(cmd, url, sizeof(url), &size, sha));   // size 0
  snprintf(cmd, sizeof(cmd), "http://h/x.bin 99999999 %s", h); assert(!otaParseCmd(cmd, url, sizeof(url), &size, sha)); // too big
  snprintf(cmd, sizeof(cmd), "http://h/x.bin 1x %s", h);   assert(!otaParseCmd(cmd, url, sizeof(url), &size, sha));
  assert(!otaParseCmd("http://h/x.bin 10 abcd", url, sizeof(url), &size, sha));                                    // short checksum
  snprintf(cmd, sizeof(cmd), "http://h/x.bin 10 %.63sg", h); assert(!otaParseCmd(cmd, url, sizeof(url), &size, sha)); // not hex
  snprintf(cmd, sizeof(cmd), "http://h/x.bin 10 %s extra", h); assert(!otaParseCmd(cmd, url, sizeof(url), &size, sha));
  assert(!otaParseCmd("", url, sizeof(url), &size, sha));
  char small[10];
  snprintf(cmd, sizeof(cmd), "http://hostname/x.bin 10 %s", h); assert(!otaParseCmd(cmd, small, sizeof(small), &size, sha));
  assert(!otaTrialRevert(0) && !otaTrialRevert(2) && otaTrialRevert(3));
  puts("ota command parsing and trial rule ok");
}

int main(int argc, char** argv) {
  if (argc > 1 && !strcmp(argv[1], "dump")) {            // all discovery messages, for check_discovery.py
    cfgLoad();
    if (argc > 2) cfgSet("name", argv[2]);
    for (size_t i = 0; i < DISC_TOTAL; i++) {
      char topic[96], payload[720];
      size_t n = discBuild(i, topic, sizeof(topic), payload, sizeof(payload));
      printf("%s\t%zu\t%s\n", topic, n, payload);
    }
    return 0;
  }
  if (argc > 2 && !strcmp(argv[1], "page")) {            // a page of the setup portal, to look at in a browser
    cfgLoad(); cfgSet("mqtt_user", "music"); cfgSet("mqtt_pass", "s3cret");
    printf("%s", (!strcmp(argv[2], "update") ? portalUpdateForm() : portalForm()).c_str());
    return 0;
  }
  test_mac(); test_scan_results(); test_peer_and_known_speakers(); test_config(); test_portal(); test_portal_password(); test_discovery_counts(); test_ota_cmd();
  puts("ALL FIRMWARE HOST TESTS PASSED");
  return 0;
}
