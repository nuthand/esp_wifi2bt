// ota.h -- firmware update over the network, and the upload page of the setup portal.
//
// Over MQTT: Home Assistant (the esp_wifi2bt integration) downloads a release, checks it, offers it on a temporary plain
// HTTP address and sends "ota <url> <size> <sha256>". The unit stops the stream (heap), downloads the image into the
// spare app slot while computing its SHA-256, and only if size and checksum match does it switch the boot slot and
// restart. A failed or interrupted download never touches the running firmware. Progress is published on <base>/ota.
//
// Trial boots: the Arduino bootloader has no rollback of its own, so the firmware does it. The new image is on trial
// until it has run 60 s with an MQTT connection. If it does not get there within 5 minutes, or restarts three times
// before that (a crash), the unit switches back to the previous slot. The result is published as an event.
//
// Setup portal: /update takes a .bin file from the browser (recovery without USB). No trial there: the person is at the
// device, and the portal itself is the way back.
//
// Include from main.cpp only, after pub(), mqtt, parseUrl(), streamState and a declaration of cleanRestart().
// Written for Arduino core 2.0.x (ESP-IDF 4.4, mbedtls 2.28: the *_ret SHA-256 functions).
#pragma once
#include <Arduino.h>
#include <WiFi.h>
#include <Update.h>
#include <Preferences.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <mbedtls/sha256.h>
#include "ota_util.h"

enum OtaState : uint8_t { OTA_IDLE, OTA_DOWNLOADING, OTA_REBOOTING, OTA_FAILED };
static volatile OtaState g_otaState = OTA_IDLE;
static volatile uint8_t  g_otaProgress = 0;
static volatile bool     g_otaDirty = true;
static char     g_otaError[120] = "";
static char     g_otaUrl[400] = "";
static uint32_t g_otaSize = 0;
static uint8_t  g_otaSha[32];

static bool     g_trialActive = false;
static char     g_trialFrom[24] = "";
static char     g_otaEvent[160] = "";        // published once MQTT is up

static bool otaBusy() { return g_otaState == OTA_DOWNLOADING || g_otaState == OTA_REBOOTING; }

static const char* otaStateText() {
  switch (g_otaState) {
    case OTA_DOWNLOADING: return "downloading";
    case OTA_REBOOTING:   return "rebooting";
    case OTA_FAILED:      return "failed";
    default:              return g_trialActive ? "trial" : "idle";
  }
}

static void publishOta() {
  char b[200];
  snprintf(b, sizeof(b), "{\"state\":\"%s\",\"progress\":%u,\"error\":\"%s\"}", otaStateText(), (unsigned)g_otaProgress, g_otaError);
  pub("ota", b);
}

// ---- trial boots ----------------------------------------------------------------------------------------------------
static void otaClearTrial() {
  Preferences p; p.begin("w2bt_ota", false);
  if (p.isKey("boots")) p.remove("boots");
  if (p.isKey("prev"))  p.remove("prev");
  if (p.isKey("from"))  p.remove("from");
  p.end();
  g_trialActive = false;
}

// Called right before restarting into a freshly written image.
static void otaMarkTrial() {
  const esp_partition_t* run = esp_ota_get_running_partition();
  Preferences p; p.begin("w2bt_ota", false);
  p.putUChar("boots", 0);
  p.putString("prev", run ? run->label : "");
  p.putString("from", FW_VERSION);
  p.end();
}

static void otaRevert(const char* prev, const char* why) {
  const esp_partition_t* part = prev[0] ? esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, prev) : nullptr;
  otaClearTrial();
  if (!part || esp_ota_set_boot_partition(part) != ESP_OK) {
    Serial.printf("OTA: cannot go back to the previous firmware (%s), keeping this one\n", prev);
    return;
  }
  char m[160];
  snprintf(m, sizeof(m), "firmware %s went back to %s: %s", FW_VERSION, g_trialFrom[0] ? g_trialFrom : "the previous version", why);
  Preferences p; p.begin("w2bt_ota", false); p.putString("rev", m); p.end();   // the previous firmware reports it, if it knows how
  Serial.println(m);
  delay(200);
  ESP.restart();
}

// First thing in setup(): count trial boots, go back after too many.
static void otaBootCheck() {
  Preferences p; p.begin("w2bt_ota", false);
  if (p.isKey("rev")) {                                     // this firmware was restored by a failed update
    char m[160] = ""; p.getString("rev", m, sizeof(m)); p.remove("rev");
    snprintf(g_otaEvent, sizeof(g_otaEvent), "%s", m);
  }
  if (!p.isKey("boots")) { p.end(); return; }
  const uint8_t boots = p.getUChar("boots", 0);
  char prev[17] = "";
  p.getString("prev", prev, sizeof(prev));
  p.getString("from", g_trialFrom, sizeof(g_trialFrom));
  if (otaTrialRevert(boots)) { p.end(); otaRevert(prev, "it restarted three times without coming up"); return; }
  p.putUChar("boots", boots + 1);
  p.end();
  g_trialActive = true;
  Serial.printf("OTA: trial boot %u of firmware %s (was %s)\n", (unsigned)boots + 1, FW_VERSION, g_trialFrom);
}

// The setup portal opened: someone is at the device, the new firmware runs well enough.
static void otaTrialAcceptQuietly() { if (g_trialActive) otaClearTrial(); }

// From loop(): end the trial one way or the other.
static void otaTrialTick() {
  if (!g_trialActive) return;
  if (mqtt.connected() && millis() > 60000) {
    snprintf(g_otaEvent, sizeof(g_otaEvent), "firmware updated from %s to %s", g_trialFrom[0] ? g_trialFrom : "?", FW_VERSION);
    otaClearTrial();
    g_otaDirty = true;
  } else if (millis() > 300000UL) {
    Preferences p; p.begin("w2bt_ota", false);
    char prev[17] = ""; p.getString("prev", prev, sizeof(prev)); p.end();
    otaRevert(prev, "no MQTT connection within 5 minutes");
  }
}

// ---- download -------------------------------------------------------------------------------------------------------
static String otaDownload() {
  Url u;
  if (!parseUrl(String(g_otaUrl), u) || u.tls) return "needs an http:// address";

  WiFiClient c;
  c.setTimeout(10);
  if (!c.connect(u.host.c_str(), u.port, 10000)) return "cannot connect to " + u.host + ":" + String(u.port);
  c.printf("GET %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: esp-wifi2bt/" FW_VERSION "\r\nConnection: close\r\n\r\n",
           u.path.c_str(), u.host.c_str());
  String line = c.readStringUntil('\n');
  if (!line.startsWith("HTTP/1.")) return "no HTTP answer";
  const int code = line.substring(9, 12).toInt();
  if (code != 200) return "HTTP " + String(code);
  long contentLen = -1;
  for (;;) {
    line = c.readStringUntil('\n');
    line.trim();
    if (line.length() == 0) break;
    String low = line; low.toLowerCase();
    if (low.startsWith("content-length:")) contentLen = low.substring(15).toInt();
  }
  if (contentLen >= 0 && (uint32_t)contentLen != g_otaSize)
    return "size is " + String(contentLen) + " bytes, expected " + String(g_otaSize);

  if (!Update.begin(g_otaSize, U_FLASH)) return String("cannot start: ") + Update.errorString();
  mbedtls_sha256_context sh;
  mbedtls_sha256_init(&sh);
  mbedtls_sha256_starts_ret(&sh, 0);
  uint8_t* buf = (uint8_t*)malloc(1460);
  if (!buf) { Update.abort(); mbedtls_sha256_free(&sh); return "no memory"; }

  String err;
  uint32_t got = 0, lastData = millis(), lastPump = 0;
  uint8_t lastPub = 0;
  while (got < g_otaSize) {
    if (millis() - lastPump > 100) {                          // runs in loop(): keep MQTT alive, report progress
      lastPump = millis();
      mqtt.loop();
      if (g_otaProgress >= lastPub + 5) { lastPub = g_otaProgress; publishOta(); }
    }
    const int avail = c.available();
    if (avail <= 0) {
      if (!c.connected()) break;
      if (millis() - lastData > 20000) { err = "no data for 20 s"; break; }
      delay(5);
      continue;
    }
    uint32_t want = g_otaSize - got;
    if (want > 1460) want = 1460;
    if ((uint32_t)avail < want) want = (uint32_t)avail;
    const int n = c.read(buf, want);
    if (n <= 0) continue;
    lastData = millis();
    if (Update.write(buf, (size_t)n) != (size_t)n) { err = String("flash write failed: ") + Update.errorString(); break; }
    mbedtls_sha256_update_ret(&sh, buf, (size_t)n);
    got += (uint32_t)n;
    g_otaProgress = (uint8_t)((uint64_t)got * 100 / g_otaSize);
  }
  free(buf);
  c.stop();
  uint8_t dig[32];
  mbedtls_sha256_finish_ret(&sh, dig);
  mbedtls_sha256_free(&sh);

  if (!err.length() && got != g_otaSize) err = "download ended at " + String(got) + " of " + String(g_otaSize) + " bytes";
  if (!err.length() && memcmp(dig, g_otaSha, 32) != 0) err = "checksum does not match";
  if (err.length()) { Update.abort(); return err; }
  if (!Update.end()) return String("image rejected: ") + Update.errorString();   // checks the image, sets the boot slot
  return "";
}

// The download runs in loop() itself, not in a task of its own: while audio plays the largest free block of internal
// RAM is about 13 KB and changes all the time, so a task stack could not be had reliably ("no memory for the update
// task" in the first test). loop() keeps MQTT alive during the download.
static bool     g_otaRun = false;
static uint32_t g_otaAskedAt = 0;

static void otaRunNow() {
  publishOta();
  const String err = otaDownload();
  if (err.length()) {
    snprintf(g_otaError, sizeof(g_otaError), "%s", err.c_str());
    Serial.printf("OTA: failed: %s\n", g_otaError);
    g_otaState = OTA_FAILED;
  } else {
    otaMarkTrial();
    g_otaProgress = 100;
    Serial.println("OTA: image written and checked, restarting into it");
    g_otaState = OTA_REBOOTING;
  }
  g_otaDirty = true;
}

// "ota <url> <size> <sha256>"; returns an error text, or nullptr when the update started.
static const char* otaStart(const char* args) {
  if (otaBusy()) return "ota: an update is already running";
  if (!otaParseCmd(args, g_otaUrl, sizeof(g_otaUrl), &g_otaSize, g_otaSha)) return "ota: needs <http://url> <size> <sha256>";
  g_otaError[0] = 0;
  g_otaProgress = 0;
  g_otaState = OTA_DOWNLOADING;
  g_otaDirty = true;
  wantPlay = false; cmdGen++;                                // stop the stream: its heap is needed
  Serial.printf("OTA: downloading %u bytes from %s\n", (unsigned)g_otaSize, g_otaUrl);
  g_otaRun = true;                                           // otaTick() starts once the stream has closed
  g_otaAskedAt = millis();
  return nullptr;
}

// From loop(): publish the state, restart when the image is ready, send the events.
static void otaTick() {
  static uint8_t lastProg = 255;
  if (g_otaEvent[0] && mqtt.connected()) { Serial.println(g_otaEvent); pub("event", g_otaEvent, false); g_otaEvent[0] = 0; }
  if (g_otaRun && (streamState == ST_STOPPED || millis() - g_otaAskedAt > 5000)) {   // stream closed: its heap is free
    g_otaRun = false;
    otaRunNow();                                             // blocks for the download (about 40 s), MQTT kept alive
  }
  const uint8_t prog = g_otaProgress;
  if (g_otaDirty || (g_otaState == OTA_DOWNLOADING && (prog >= lastProg + 5 || prog < lastProg))) {
    g_otaDirty = false;
    lastProg = prog;
    publishOta();
  }
  if (g_otaState == OTA_REBOOTING) {
    mqtt.loop();
    delay(300);
    cleanRestart();
  }
  otaTrialTick();
}

// ---- setup portal: firmware upload ---------------------------------------------------------------------------------
static bool g_upOk = false;
static String g_upErr;

static void otaPortalRoutes() {
  g_web->on("/update", HTTP_GET, []() { g_web->send(200, "text/html", portalUpdateForm()); });
  g_web->on("/update", HTTP_POST,
    []() {                                                   // after the upload
      String h = portalHead();
      if (g_upOk) {
        h += F("<p class=msg>The new firmware is in place. The device restarts now.</p></body></html>");
        g_done = true;
        g_doneAt = millis();
      } else {
        h += "<p class=msg>The update failed: " + htmlEsc(g_upErr.c_str()) + ". The old firmware stays.</p>"
             "<p><a href=/update>Try again</a> &middot; <a href=/>Back to the settings</a></p></body></html>";
      }
      g_web->send(g_upOk ? 200 : 400, "text/html", h);
    },
    []() {                                                   // the upload, in pieces
      HTTPUpload& up = g_web->upload();
      if (up.status == UPLOAD_FILE_START) {
        g_upOk = false; g_upErr = "";
        Serial.printf("Setup portal: firmware upload %s\n", up.filename.c_str());
        if (!Update.begin(UPDATE_SIZE_UNKNOWN)) g_upErr = Update.errorString();
      } else if (up.status == UPLOAD_FILE_WRITE) {
        if (!g_upErr.length() && Update.write(up.buf, up.currentSize) != up.currentSize) g_upErr = Update.errorString();
      } else if (up.status == UPLOAD_FILE_END) {
        if (g_upErr.length()) Update.abort();
        else if (Update.end(true)) { g_upOk = true; Serial.printf("Setup portal: firmware written, %u bytes\n", (unsigned)up.totalSize); }
        else g_upErr = Update.errorString();
      } else if (up.status == UPLOAD_FILE_ABORTED) {
        Update.abort(); g_upErr = "the upload was interrupted";
      }
    });
}
