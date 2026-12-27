// ESP Bluetooth Audio Streamer (repository esp_wifi2bt): HTTP MP3 stream -> decode -> 44.1 kHz -> PCM buffer in PSRAM -> A2DP -> Bluetooth speaker
//
//   stream task (core 1):  HTTP GET -> minimp3 -> resample to 44.1 kHz -> PCM ring (PSRAM)
//   A2DP callback (BT):    PCM ring -> SBC encoder (inside the A2DP library) -> speaker
//   loop():                MQTT, watchdog, telemetry, serial console
//
// The stream runs while we WANT to play AND the speaker is connected. When the speaker drops, the
// connection and the buffered audio are held (up to HOLD_MS), so playback resumes exactly where it
// stopped; after that playback ends. Playback is always started from Home Assistant /
// Music Assistant: no URL is saved and nothing resumes after a reboot.
//
// MQTT, base "<prefix>/<id>" (prefix is a setting, id = esp-wifi2bt-<last 6 hex digits of the MAC>):
//   cmd:  play [url] | stop | volume <0-100> | tone_on | tone_off | reconnect | forget | restart
//         pair_scan [seconds] | pair_select <aa:bb:cc:dd:ee:ff> | pair_cancel | discovery_remove
//   state (retained):  status, version, bt, audio, stream, stream_error, info, volume,
//                      peer, pairing, pairing/devices
//   telemetry (not retained):  stats (every 5 s and on every stream state change), event, boot,
//                      remote (buttons on the speaker: play | pause | stop | next | previous), remote_event (the same as JSON)
//
// Home Assistant: the entities are announced by MQTT discovery (discovery.h), no YAML needed.
// Setup: without WiFi settings the device opens its own WiFi network with a setup page (portal.h).
// Hold the BOOT button for 10 s to open it again (or the "Open setup portal" button in Home Assistant, the MQTT
// command setup_portal, or "cfg setup" on the serial console, for boards without a BOOT button). Settings live in NVS (config.h); for development
// type "cfg" in the serial console. The speaker is chosen with pair_scan / pair_select.
// See docs/PROTOCOL.md for the MQTT contract.

#include <Arduino.h>
#include <WiFi.h>
#include <esp_wifi.h>
#include <esp_system.h>
#include <PubSubClient.h>
#include <Preferences.h>
#include "BluetoothA2DPSource.h"
#include "config.h"             // settings in NVS, device id, topic base
#include "pairing.h"            // scan results, MAC helpers, stored-speaker record
#include "discovery.h"          // MQTT discovery for Home Assistant
#include "portal.h"             // first-run setup portal

#define MINIMP3_ONLY_MP3
#define MINIMP3_IMPLEMENTATION
#include "pipeline.h"

// ---- compile-time config (user settings are in config.h / NVS) ---------------
// Plain HTTP on purpose: TLS needs ~40-50 KB of internal RAM, which the Bluetooth + WiFi
// stacks leave too little of (see the "SSL - Memory allocation failed" error in the log).
// Music Assistant hands the ESP32 plain-HTTP MP3 streams, so nothing needs TLS here.
static const uint8_t START_VOLUME_PCT = 40;           // 0..100, software volume on a fresh flash
static const uint32_t CONNECTABLE_AFTER_MS = 15000;   // only used when cfg.speakerInitiated is set

static const uint32_t RING_FRAMES      = 1u << 18;               // 262144 frames = 5.9 s, 1 MiB
static const uint32_t PREBUFFER_FRAMES = OUT_HZ * 2;              // start playing at 2.0 s
static const uint32_t REBUFFER_FRAMES  = OUT_HZ * 3 / 2;          // resume after underrun at 1.5 s
static const uint32_t REBUFFER_MAX_FRAMES = OUT_HZ * 4;           // ... but wait up to 4 s when the link keeps failing
static const uint32_t STREAM_STACK     = 24 * 1024;               // minimp3 needs ~12 KB of stack
// "play_hold" streams (used for Music Assistant): when the speaker drops, keep the HTTP
// connection and the buffered audio instead of reconnecting, so playback resumes exactly where
// it stopped. After this long without a speaker playback ends.
static const uint32_t HOLD_MS          = 120000;
// ---------------------------------------------------------------------------

// ---- A2DP source with a watchdog for two library state-machine problems -----
class ManagedSource : public BluetoothA2DPSource {
 public:
  void set_scan_mode_connectable_default() override {
    set_scan_mode_connectable(cfg.speakerInitiated);
  }
  // Link-level diagnostics: remember the HCI status/reason of the last ACL events
  volatile int aclConnStat = -1, aclDiscReason = -1;
  volatile bool aclConnDirty = false, aclDiscDirty = false;
  volatile uint32_t aclConnCount = 0;    // number of ACL connect results so far (pairing and the paging watchdog watch it)
  volatile uint32_t aclDiscCount = 0;    // number of ACL disconnects so far

  // ---- pairing support (needs the library's protected members) ----------------------------
  volatile bool scanOwned = false;      // our own inquiry is running
  volatile bool scanStopped = false;    // it ended, the main loop collects the result
  volatile bool nameDirty = false;      // a remote device name was read
  char remoteName[33] = "";

  // The library applies volume changes made on the speaker (AVRCP absolute volume) by calling
  // set_volume() itself. We watch it so the "volume" topic, and with it the slider in Home Assistant, follows.
  volatile uint8_t volRaw = 0;          // 0..127
  volatile bool volRawDirty = false;
  void set_volume(uint8_t v) override {
    BluetoothA2DPSource::set_volume(v);
    volRaw = v > 127 ? 127 : v;
    volRawDirty = true;
  }

  void app_gap_callback(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t* param) override {
    if (event == ESP_BT_GAP_ACL_CONN_CMPL_STAT_EVT) {
      aclConnStat = (int)param->acl_conn_cmpl_stat.stat; aclConnDirty = true; aclConnCount++;
    } else if (event == ESP_BT_GAP_ACL_DISCONN_CMPL_STAT_EVT) {
      aclDiscReason = (int)param->acl_disconn_cmpl_stat.reason; aclDiscDirty = true; aclDiscCount++;
    } else if (event == ESP_BT_GAP_READ_REMOTE_NAME_EVT) {
      if (param->read_rmt_name.stat == ESP_BT_STATUS_SUCCESS) {
        strncpy(remoteName, (const char*)param->read_rmt_name.rmt_name, sizeof(remoteName) - 1);
        remoteName[sizeof(remoteName) - 1] = 0;
        nameDirty = true;
      }
    }
    // Scanning is ours. The library would connect to any match and restart its scan by itself
    // (seen in testing), so it never gets to see the results.
    if (event == ESP_BT_GAP_DISC_RES_EVT) {
      if (scanOwned) pairHitsAdd(param);
      return;
    }
    if (event == ESP_BT_GAP_DISC_STATE_CHANGED_EVT) {
      if (param->disc_st_chg.state == ESP_BT_GAP_DISCOVERY_STARTED) {
        if (!scanOwned) esp_bt_gap_cancel_discovery();        // the library's own scan at boot without a speaker: not wanted
        BluetoothA2DPSource::app_gap_callback(event, param);
        return;
      }
      is_end = true;                                          // "stopped": keep the library from restarting its scan
      BluetoothA2DPSource::app_gap_callback(event, param);
      is_end = false;
      if (s_a2d_state == APP_AV_STATE_DISCOVERING) s_a2d_state = APP_AV_STATE_UNCONNECTED;
      if (scanOwned) { scanOwned = false; scanStopped = true; }
      return;
    }
    BluetoothA2DPSource::app_gap_callback(event, param);     // library keeps doing its job
  }

  bool reconnectPaused = false, savedAuto = false;
  void pauseReconnect() {                                    // call before disconnect(), which also switches it off
    if (!reconnectPaused) { savedAuto = is_autoreconnect_allowed; reconnectPaused = true; }
    is_autoreconnect_allowed = false;
  }
  void resumeReconnect() {
    if (reconnectPaused) { is_autoreconnect_allowed = savedAuto; reconnectPaused = false; }
  }
  bool pagingExpected() {                                    // the library should be paging a stored speaker right now
    return has_last_connection() && is_autoreconnect_allowed &&
           (s_a2d_state == APP_AV_STATE_UNCONNECTED || s_a2d_state == APP_AV_STATE_CONNECTING || s_a2d_state == APP_AV_STATE_CONNECTED);
  }
  // The library's reconnect() switches reconnect_status from AutoReconnect to IsReconnecting, a one-shot mode with a
  // timeout that nothing switches back: afterwards the library never pages the stored speaker again (found in testing, the
  // paging watchdog restarted the device 2 minutes after a cancelled pairing). So we page with connect_to() ourselves,
  // and put the status right if anything has changed it.
  bool pageNow() {
    if (!has_last_connection()) return false;
    is_autoreconnect_allowed = true;
    return connect_to(last_connection);
  }
  void repairReconnectStatus() {
    if (reconnect_status == IsReconnecting) reconnect_status = AutoReconnect;
  }
  bool libUnconnected() { return s_a2d_state == APP_AV_STATE_UNCONNECTED; }
  void resetGhost() {                                        // the library believes it is connected, the link is not (see watchdog())
    if (!is_connected() && s_a2d_state == APP_AV_STATE_CONNECTED) { s_connecting_heatbeat_count = 0; s_a2d_state = APP_AV_STATE_UNCONNECTED; }
  }
  bool linkSettled() { return s_a2d_state != APP_AV_STATE_CONNECTING && s_a2d_state != APP_AV_STATE_DISCONNECTING; }
  const uint8_t* peerAddr() { return has_last_connection() ? &last_connection[0] : nullptr; }
  bool connectTo(const uint8_t* addr) {
    esp_bd_addr_t a; memcpy(a, addr, 6);
    memcpy(peer_bd_addr, addr, 6);
    return connect_to(a);                                    // the library moves to its CONNECTING state itself
  }
  void commitPeer(const uint8_t* addr) {                     // remember the speaker (NVS) and reconnect to it from now on
    esp_bd_addr_t a; memcpy(a, addr, 6);
    set_last_connection(a);
    is_autoreconnect_allowed = true;
    reconnectPaused = false;
  }
  const char* watchdog() {
    const uint32_t now = millis();
    const bool real = is_connected();
    const bool libSaysConnected = (s_a2d_state == APP_AV_STATE_CONNECTED);
    if (real && s_a2d_state == APP_AV_STATE_UNCONNECTED) {
      if (!since) since = now;
      if (now - since > 2000) {
        since = 0; s_media_state = 0; s_a2d_state = APP_AV_STATE_CONNECTED;
        return "adopted speaker-initiated connection";
      }
    } else if (!real && libSaysConnected) {
      if (!since) since = now;
      if (now - since > 30000) {
        since = 0; s_connecting_heatbeat_count = 0; s_a2d_state = APP_AV_STATE_UNCONNECTED;
        return "ghost-connected state reset";
      }
    } else {
      since = 0;
    }
    return nullptr;
  }
 private:
  uint32_t since = 0;
};

ManagedSource a2dp;
WiFiClient wifi;
PubSubClient mqtt(wifi);
Preferences prefs;
TaskHandle_t streamHandle = nullptr;

PcmRing ring;
Mp3Pump* pump = nullptr;

// ---- shared state ------------------------------------------------------------
int               volumePct = START_VOLUME_PCT;   // 0..100, saved in NVS
volatile bool     toneOn   = false;     // test beep instead of the stream
volatile bool     wantPlay = false;
volatile uint32_t cmdGen   = 0;         // bumped on play/stop so the stream task reconnects
char              curUrl[384];
SemaphoreHandle_t urlMux;

enum StreamState { ST_STOPPED, ST_WAIT_BT, ST_CONNECTING, ST_STREAMING, ST_RETRY };
volatile StreamState streamState = ST_STOPPED;
char lastError[120] = "";
volatile uint32_t underruns = 0;
volatile uint32_t rebufFrames = REBUFFER_FRAMES;       // audio needed before resuming after an underrun (grows on a bad link)
volatile uint32_t lastUnderMs = 0;
volatile bool     consumerPlaying = false;
volatile bool     draining = false;                    // the stream has ended, the rest of the buffer is being played
// Audio actually handed to the speaker since this stream was opened (whole seconds + frames).
// This is the true playback position, which Music Assistant needs to keep its progress in sync.
volatile uint32_t playedSec = 0, playedSub = 0, lastConsumedMs = 0;

float playedSeconds() {
  uint32_t s1, sub, s2;
  do { s1 = playedSec; sub = playedSub; s2 = playedSec; } while (s1 != s2);   // avoid a torn read
  return (float)s1 + (float)sub / (float)OUT_HZ;
}

volatile int  btState = -1, audioState = -1;
volatile bool btDirty = false, audioDirty = false;

const char* stateText(StreamState s) {
  switch (s) {
    case ST_STOPPED:    return "stopped";
    case ST_WAIT_BT:    return "waiting_for_speaker";
    case ST_CONNECTING: return "connecting";
    case ST_STREAMING:  return consumerPlaying ? "playing" : "buffering";
    case ST_RETRY:      return "retry";
  }
  return "?";
}

// ---- A2DP data callback (runs in the Bluetooth task: keep it short, never block) -----
int32_t getFrames(Frame* frames, int32_t count) {
  static_assert(sizeof(Frame) == 4, "Frame must be 2 x int16");
  if (toneOn) {                                         // 440 Hz beep, 0.3 s every 2 s
    static float phase = 0; static uint32_t n = 0;
    const float inc = 2.0f * PI * 440.0f / 44100.0f;
    for (int i = 0; i < count; i++, n++) {
      int16_t s = ((n % 88200) < 13230) ? (int16_t)(sinf(phase) * 8000) : 0;
      frames[i].channel1 = s; frames[i].channel2 = s;
      phase += inc; if (phase >= 2.0f * PI) phase -= 2.0f * PI;
    }
    return count;
  }
  const bool lastPart = draining;                       // read once: the stream task may clear it while we are in here
  uint32_t avail = ring.avail();
  if (rebufFrames != REBUFFER_FRAMES && millis() - lastUnderMs > 60000) rebufFrames = REBUFFER_FRAMES;   // link recovered
  if (!consumerPlaying) {
    if (avail >= PREBUFFER_FRAMES || (underruns > 0 && avail >= rebufFrames) || (lastPart && avail > 0)) consumerPlaying = true;
  }
  if (!consumerPlaying) { memset(frames, 0, (size_t)count * 4); return count; }
  uint32_t got = ring.read((int16_t*)frames, (uint32_t)count);
  if (got) {
    lastConsumedMs = millis();
    uint32_t sub = playedSub + got;
    playedSec = playedSec + sub / OUT_HZ;
    playedSub = sub % OUT_HZ;
  }
  if (got < (uint32_t)count) {                          // underrun: pad with silence, re-buffer
    memset(((uint8_t*)frames) + (size_t)got * 4, 0, (size_t)(count - got) * 4);
    if (lastPart) { consumerPlaying = false; return count; }   // the end of the music, not a bad link
    underruns = underruns + 1;
    consumerPlaying = false;
    // Underruns in quick succession mean a bad link: wait for more audio before resuming, so there are a few longer
    // pauses instead of a stutter every two seconds.
    const uint32_t nowMs = millis();
    if (nowMs - lastUnderMs < 30000) { uint32_t n = rebufFrames + OUT_HZ; rebufFrames = n > REBUFFER_MAX_FRAMES ? REBUFFER_MAX_FRAMES : n; }
    lastUnderMs = nowMs;
  }
  return count;
}

// ---- BT callbacks ----------------------------------------------------------------
void onConnState(esp_a2d_connection_state_t state, void*) { btState = (int)state; btDirty = true; }
void onAudioState(esp_a2d_audio_state_t state, void*)     { audioState = (int)state; audioDirty = true; }

const char* connText(int s) {
  switch (s) {
    case ESP_A2D_CONNECTION_STATE_DISCONNECTED:  return "disconnected";
    case ESP_A2D_CONNECTION_STATE_CONNECTING:    return "connecting";
    case ESP_A2D_CONNECTION_STATE_CONNECTED:     return "connected";
    case ESP_A2D_CONNECTION_STATE_DISCONNECTING: return "disconnecting";
    default: return "unknown";
  }
}
const char* audioText(int s) {
  switch (s) {
    case ESP_A2D_AUDIO_STATE_STARTED:        return "started";
    case ESP_A2D_AUDIO_STATE_REMOTE_SUSPEND: return "suspended";
    case ESP_A2D_AUDIO_STATE_STOPPED:        return "stopped";
    default: return "unknown";
  }
}

const char* hciText(int c) {
  if (c >= 0x100) c -= 0x100;            // ESP-IDF adds 0x100 to HCI status/reason codes
  switch (c) {
    case 0x00: return "success";
    case 0x04: return "page timeout (speaker not answering)";
    case 0x05: return "authentication failure";
    case 0x08: return "connection timeout (link lost / out of range)";
    case 0x09: return "connection limit exceeded";
    case 0x0D: return "rejected: limited resources";
    case 0x0F: return "rejected: unacceptable address";
    case 0x10: return "connection accept timeout";
    case 0x13: return "remote user terminated";
    case 0x14: return "remote: low resources";
    case 0x15: return "remote: powering off";
    case 0x16: return "terminated by local host";
    case 0x22: return "LMP response timeout";
    case 0x3E: return "connection failed to be established";
    default:   return "other";
  }
}

const char* resetText(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON:   return "power-on";
    case ESP_RST_EXT:       return "external reset";
    case ESP_RST_SW:        return "software restart";
    case ESP_RST_PANIC:     return "CRASH (panic/exception)";
    case ESP_RST_INT_WDT:   return "CRASH (interrupt watchdog)";
    case ESP_RST_TASK_WDT:  return "CRASH (task watchdog)";
    case ESP_RST_WDT:       return "CRASH (other watchdog)";
    case ESP_RST_DEEPSLEEP: return "deep sleep wake";
    case ESP_RST_BROWNOUT:  return "BROWNOUT (power supply dipped)";
    default:                return "unknown";
  }
}

// ---- HTTP stream client (no HTTPS: too little internal RAM next to Bluetooth) -----------------------------------------------------
struct Url { bool tls; String host; uint16_t port; String path; };

bool parseUrl(const String& u, Url& o) {
  String s = u; s.trim();
  if (s.startsWith("https://"))     { o.tls = true;  s.remove(0, 8); o.port = 443; }
  else if (s.startsWith("http://")) { o.tls = false; s.remove(0, 7); o.port = 80; }
  else return false;
  int slash = s.indexOf('/');
  String hostport = slash < 0 ? s : s.substring(0, slash);
  o.path = slash < 0 ? "/" : s.substring(slash);
  int colon = hostport.indexOf(':');
  if (colon >= 0) { o.port = (uint16_t)hostport.substring(colon + 1).toInt(); hostport = hostport.substring(0, colon); }
  o.host = hostport;
  return o.host.length() > 0;
}

bool readLine(WiFiClient* c, String& line, uint32_t timeoutMs) {
  line = "";
  uint32_t t0 = millis();
  while (millis() - t0 < timeoutMs) {
    if (c->available()) {
      char ch = (char)c->read();
      if (ch == '\n') { line.trim(); return true; }
      line += ch;
      if (line.length() > 600) return false;
    } else if (!c->connected()) {
      return false;
    } else {
      vTaskDelay(pdMS_TO_TICKS(5));
    }
  }
  return false;
}

// The connection of one stream.
struct Conn {
  WiFiClient* plain = nullptr;
  WiFiClient* io() { return plain; }
  void close() { if (plain) { plain->stop(); delete plain; plain = nullptr; } }
};

// Opens the stream (following up to 4 redirects). On success `conn` is connected and
// positioned at the first byte of the audio body.
bool openStream(const String& startUrl, Conn& conn, String& err) {
  String url = startUrl;
  for (int hop = 0; hop < 5; hop++) {
    Url u;
    if (!parseUrl(url, u)) { err = "bad URL"; return false; }
    conn.close();
    if (u.tls) { err = "https is not supported"; return false; }      // reached through a redirect
    Serial.printf("HTTP: connecting %s:%u%s\n", u.host.c_str(), u.port, u.path.c_str());
    Serial.printf("HTTP: internal heap free %u, largest block %u\n", (unsigned)ESP.getFreeHeap(),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    conn.plain = new WiFiClient();
    if (!conn.plain->connect(u.host.c_str(), u.port, 8000)) { err = "connect failed"; conn.close(); return false; }
    WiFiClient* c = conn.io();
    c->print(String("GET ") + u.path + " HTTP/1.0\r\nHost: " + u.host +
             "\r\nUser-Agent: esp-wifi2bt/" FW_VERSION "\r\nAccept: audio/mpeg\r\nConnection: close\r\n\r\n");

    String line;
    if (!readLine(c, line, 8000)) { err = "no HTTP response"; conn.close(); return false; }
    int code = line.indexOf(' ') > 0 ? line.substring(line.indexOf(' ') + 1).toInt() : 0;
    String location, ctype; int icyMeta = 0;
    while (readLine(c, line, 8000) && line.length() > 0) {
      String low = line; low.toLowerCase();
      if (low.startsWith("location:"))     { location = line.substring(9); location.trim(); }
      if (low.startsWith("content-type:")) { ctype = low.substring(13); ctype.trim(); }
      if (low.startsWith("icy-metaint:"))  icyMeta = line.substring(12).toInt();
      if (low.startsWith("icy-br:"))       Serial.printf("HTTP: server says %s\n", line.c_str());
    }
    if (code >= 300 && code < 400 && location.length()) {
      conn.close();
      if (location.startsWith("/")) location = String("http://") + u.host + ":" + String(u.port) + location;
      Serial.printf("HTTP: redirect -> %s\n", location.c_str());
      url = location;
      continue;
    }
    if (code != 200) { err = String("HTTP ") + code; conn.close(); return false; }
    Serial.printf("HTTP: 200 OK, content-type '%s'\n", ctype.c_str());
    if (ctype.indexOf("aac") >= 0 || ctype.indexOf("ogg") >= 0 || ctype.indexOf("mp4") >= 0) {
      err = "unsupported codec (" + ctype + "): only MP3 for now"; conn.close(); return false;
    }
    if (icyMeta > 0) { err = "server sends ICY metadata unexpectedly"; conn.close(); return false; }
    return true;
  }
  conn.close();
  err = "too many redirects";
  return false;
}

// ---- stream task ----------------------------------------------------------------
void setErr(const String& e) { strncpy(lastError, e.c_str(), sizeof(lastError) - 1); lastError[sizeof(lastError) - 1] = 0; if (lastError[0]) Serial.printf("STREAM: %s\n", lastError); }

// While pairing is busy the stream stays closed (heap, and no stalled connection), but wantPlay is kept:
// the player reports "waiting_for_speaker" (paused) and playback resumes by itself on whichever speaker is
// connected when pairing ends: the new one after a successful pairing, the old one after a failure or cancel.
volatile bool pairingHold = false;
bool wantRun() { return wantPlay && !pairingHold && WiFi.status() == WL_CONNECTED && a2dp.is_connected(); }

// sleep up to ms, return early (false) if we should stop waiting
bool waitWhile(uint32_t ms, uint32_t gen) {
  for (uint32_t t = 0; t < ms; t += 100) {
    if (!wantRun() || gen != cmdGen) return false;
    vTaskDelay(pdMS_TO_TICKS(100));
  }
  return true;
}

// A stream that cannot be opened is retried, but not for ever: after a restart of Music Assistant (or Home Assistant)
// the URL it handed out is gone, and retrying it for ever kept the player "playing" in Music Assistant's eyes.
// A permanent error (HTTP 4xx, bad URL, wrong codec) stops at once, anything else after RETRY_GIVE_UP_MS. The player
// then reports "stopped" (idle) and Music Assistant sees that playback has ended.
static const uint32_t RETRY_GIVE_UP_MS = 120000;
static bool permanentStreamError(const String& e) {
  if (e.startsWith("HTTP 4")) return !(e.startsWith("HTTP 408") || e.startsWith("HTTP 429"));
  return e.startsWith("bad URL") || e.startsWith("https is not") || e.startsWith("unsupported codec") || e.startsWith("server sends ICY");
}
static void giveUpStream(const String& err, uint32_t gen) {
  if (gen != cmdGen) return;                              // a new play or stop came in meanwhile: that one counts
  if (permanentStreamError(err)) setErr("stream refused (" + err + "): the URL is no longer valid, start playback again");
  else                           setErr("stream unavailable for 2 minutes (" + err + "), giving up");
  wantPlay = false; cmdGen++;
  streamState = ST_STOPPED;
}

// After the last song Music Assistant closes the stream, and asking for it again gives "not found". When everything that
// was received has been played, that is a normal end and not an error.
static bool endOfStreamError(const String& e) { return e == "HTTP 404" || e == "HTTP 410"; }

void streamTask(void*) {
  bool     playedOut = false;                             // the previous stream ended by itself and was played to its end
  uint32_t playedOutGen = 0;
  uint32_t failingSince = 0, lastGen = 0;                 // consecutive failures, see RETRY_GIVE_UP_MS
  bool     away = false;                                  // playback is wanted, but the speaker is not there
  uint32_t awaySince = 0, awayGen = 0;
  for (;;) {
    if (!wantRun()) {
      streamState = wantPlay ? ST_WAIT_BT : ST_STOPPED;
      ring.flush();
      consumerPlaying = false;
      // Without a speaker the wish to play ends after HOLD_MS. Otherwise the music would start by itself when the
      // speaker is switched on hours later.
      if (wantPlay && !pairingHold && !a2dp.is_connected()) {
        if (!away || awayGen != cmdGen) { away = true; awayGen = cmdGen; awaySince = millis(); }
        else if (millis() - awaySince > HOLD_MS) {
          setErr("no speaker for 2 minutes, playback stopped");
          wantPlay = false; cmdGen++;
          away = false;
          streamState = ST_STOPPED;
        }
      } else away = false;
      vTaskDelay(pdMS_TO_TICKS(200));
      continue;
    }
    away = false;
    uint32_t gen = cmdGen;
    if (gen != lastGen) { lastGen = gen; failingSince = 0; }      // a new command starts afresh
    char url[384];
    xSemaphoreTake(urlMux, portMAX_DELAY); strncpy(url, curUrl, sizeof(url)); url[sizeof(url) - 1] = 0; xSemaphoreGive(urlMux);

    streamState = ST_CONNECTING;
    String err;
    Conn conn;
    const uint32_t openedAt = millis();
    const bool opened = openStream(String(url), conn, err);
    const bool afterEnd = playedOut && playedOutGen == gen;
    playedOut = false;
    if (!opened) {
      if (gen != cmdGen) continue;                        // a new play or stop came in while this one was failing
      if (afterEnd && endOfStreamError(err)) {
        Serial.println("STREAM: finished, nothing more to play");
        lastError[0] = 0;
        wantPlay = false; cmdGen++;
        streamState = ST_STOPPED;
        failingSince = 0;
        continue;
      }
      setErr(err);
      if (!failingSince) failingSince = millis();
      if (permanentStreamError(err) || millis() - failingSince > RETRY_GIVE_UP_MS) { giveUpStream(err, gen); failingSince = 0; continue; }
      streamState = ST_RETRY;
      waitWhile(5000, gen);
      continue;
    }

    lastError[0] = 0;
    pump->reset();
    ring.flush();
    consumerPlaying = false;
    underruns = 0;
    rebufFrames = REBUFFER_FRAMES;
    playedSec = 0; playedSub = 0;                        // position restarts with every new stream
    streamState = ST_STREAMING;
    Serial.printf("STREAM: receiving, heap %u, stack free %u\n", ESP.getFreeHeap(), (unsigned)uxTaskGetStackHighWaterMark(nullptr));

    bool btLost = false;
    uint32_t btLostAt = 0;
    auto keepGoing = [&]() {
      if (!wantPlay || gen != cmdGen || WiFi.status() != WL_CONNECTED) return false;
      if (a2dp.is_connected()) {
        // Link is back but the library needs a few more seconds to restart the audio. Until frames
        // are really being played again, keep reporting "waiting" so Music Assistant's clock stays frozen.
        if (btLost && millis() - btLostAt < HOLD_MS && millis() - lastConsumedMs > 1000) {
          streamState = ST_WAIT_BT;
          return true;
        }
        btLost = false; streamState = ST_STREAMING; return true;
      }
      if (!btLost) { btLost = true; btLostAt = millis(); Serial.println("STREAM: speaker lost, holding the stream"); }
      streamState = ST_WAIT_BT;                          // shows as "paused" in Home Assistant
      return millis() - btLostAt < HOLD_MS;
    };
    uint32_t lastData = millis();
    // Waiting for room in the ring (buffer full, or speaker away while holding) is not starvation,
    // so it restarts the "no data" clock. Only a stream that stays silent while we WANT data trips it.
    auto waitSpace = [&]() { vTaskDelay(pdMS_TO_TICKS(10)); lastData = millis(); return keepGoing(); };
    WiFiClient* c = conn.io();

    while (keepGoing() && (c->connected() || c->available())) {
      size_t sp = pump->space();
      int av = c->available();
      if (sp > 0 && av > 0) {
        int n = c->read(pump->wptr(), std::min<size_t>(sp, (size_t)av));
        if (n > 0) { pump->commit((size_t)n); lastData = millis(); }
      }
      size_t got = pump->pump(ring, waitSpace);
      if (got == 0 && c->available() == 0) vTaskDelay(pdMS_TO_TICKS(5));
      if (millis() - lastData > 15000) { setErr("no data for 15 s"); break; }
    }
    conn.close();
    const uint32_t closedAt = millis();
    if (keepGoing() && !lastError[0]) {                  // ended on its own: play what is still buffered (up to 6 s)
      Serial.printf("STREAM: ended by the server, playing the last %.1f s\n", ring.avail() / (float)OUT_HZ);
      pump->pump(ring, waitSpace, true);                 // decode the last bytes too
      draining = true;
      uint32_t moving = millis();                        // last time the audio was seen moving, or the speaker was away
      while (keepGoing() && ring.avail() > 0) {
        if (streamState != ST_STREAMING || millis() - lastConsumedMs < 1000) moving = millis();
        else if (millis() - moving > 5000) break;        // connected, but nothing takes the audio: do not wait for ever
        vTaskDelay(pdMS_TO_TICKS(20));
      }
      if (ring.avail() == 0) { consumerPlaying = false; playedOut = true; playedOutGen = gen; }
      draining = false;
    }
    Serial.printf("STREAM: closed, stack high-water free %u bytes\n", (unsigned)uxTaskGetStackHighWaterMark(nullptr));
    if (btLost && !a2dp.is_connected()) { away = true; awayGen = gen; awaySince = btLostAt; }   // the 2 minutes began when it left
    if (keepGoing()) {                                   // ended on its own: reconnect
      if (closedAt - openedAt < 30000) { if (!failingSince) failingSince = millis(); } else failingSince = 0;   // 30 s of playing was fine
      if (failingSince && millis() - failingSince > RETRY_GIVE_UP_MS) { giveUpStream("stream keeps ending", gen); failingSince = 0; continue; }
      streamState = ST_RETRY;
      const uint32_t since = millis() - closedAt;        // at least 3 s between two connections
      if (since < 3000) waitWhile(3000 - since, gen);
    }
  }
}

// ---- MQTT -----------------------------------------------------------------------
String topic(const char* leaf) { return String(baseTopic) + "/" + leaf; }
void pub(const char* leaf, const char* val, bool retain = true) {
  if (mqtt.connected()) mqtt.publish(topic(leaf).c_str(), val, retain);
}
void publishBt()     { pub("bt", a2dp.is_connected() ? "connected" : connText(btState < 0 ? 0 : btState)); }
void publishStream() { pub("stream", stateText(streamState)); pub("stream_error", lastError); }
void publishInfo() {
  char b[64];
  if (pump && pump->statHz) snprintf(b, sizeof(b), "%u kbps, %u Hz, %s", (unsigned)pump->statKbps, (unsigned)pump->statHz, pump->statCh == 1 ? "mono" : "stereo");
  else snprintf(b, sizeof(b), "-");
  pub("info", b);
}
void cleanRestart();    // defined below
#include "ota.h"            // firmware update over MQTT, trial boots, portal upload (needs pub, mqtt, parseUrl)
void publishVolume();   // defined below
void publishPairing();  // defined below
static void wifiReportOnce();   // defined below, called from mqttEnsure()
void publishPeer();     // defined below
void publishKnown();    // defined below
void publishVersion() {
  char b[128];
  snprintf(b, sizeof(b), "{\"fw\":\"%s\",\"protocol\":%d,\"board\":\"esp32\",\"psram\":%s,\"ota\":true}",
           FW_VERSION, PROTOCOL_VERSION, psramFound() ? "true" : "false");
  pub("version", b);
}
void publishAll() {
  pub("status", "online");
  publishVersion();
  static bool listCleared = false;                       // forget a list left over from before the reboot
  if (!listCleared) { listCleared = true; pub("pairing/devices", "[]"); }
  publishPairing();
  publishPeer();
  publishKnown();
  publishBt();
  if (audioState >= 0) pub("audio", audioText(audioState));
  publishStream();
  publishInfo();
  publishVolume();
  g_otaDirty = true;                                     // ota state, from otaTick()
}

void cleanRestart() {
  Serial.println("Clean restart: closing Bluetooth link first");
  pub("status", "offline");
  wantPlay = false; cmdGen++;
  if (a2dp.is_connected()) {
    a2dp.disconnect();
    uint32_t t0 = millis();
    while (a2dp.is_connected() && millis() - t0 < 4000) delay(50);
    Serial.printf("Link %s after %lu ms\n", a2dp.is_connected() ? "still up" : "closed", (unsigned long)(millis() - t0));
    delay(1000);
  }
  mqtt.loop();
  mqtt.disconnect();
  delay(100);
  // Restart without leaving the WiFi network: normally the WiFi driver says goodbye to the access point on a restart
  // (ASSOC_LEAVE), and some access points then ignored the unit for some seconds, so it joined a far weaker one.
  // The CPU reset resets the radio anyway; the access point just sees the unit come back.
  esp_unregister_shutdown_handler((shutdown_handler_t)esp_wifi_stop);
  ESP.restart();
}

void publishVolume() { char b[8]; snprintf(b, sizeof(b), "%d", volumePct); pub("volume", b); }

void setVolumePct(int pct, bool save = true) {
  pct = constrain(pct, 0, 100);
  volumePct = pct;
  a2dp.set_volume((uint8_t)((pct * 127 + 50) / 100));   // rounded, so that percent -> 0..127 -> percent is exact
  if (save) prefs.putUChar("vol", (uint8_t)pct);       // survives reboots
  publishVolume();
}

// ---- pairing (docs/PROTOCOL.md section 5) ---------------------------------------------
// pair_scan:   stop the stream, disconnect the old speaker, pause auto-reconnect, scan, publish the list.
// pair_select: stop the stream, disconnect the old speaker, connect to the chosen address and remember it.
// Everything is driven from pairingTick() in loop(), so nothing blocks the MQTT callback.
enum PairState { PS_IDLE, PS_STOPPING, PS_SCANNING, PS_READY, PS_CONNECTING, PS_PAIRED, PS_FAILED };
enum PairNext  { PN_SCAN, PN_CONNECT };
static PairState pairState = PS_IDLE;
static PairNext  pairNext  = PN_SCAN;
static uint8_t   pairTarget[6];
static uint32_t  pairSeconds = 20, pairT0 = 0, pairAclSeq = 0, pairDiscSeq = 0;
static bool      pairWaitAcl = false;     // a disconnect was started: wait until the old link has really closed
static bool      pairCancelled = false, pairDirty = true, peerDirty = true, pairNameAsked = false, knownDirty = true;
static char      peerName[33] = "";       // name of the stored speaker ("" = not known yet)
static char      peerNameAddr[18] = "";   // the address that name belongs to

const char* pairText() {
  switch (pairState) {
    case PS_IDLE:       return "idle";
    case PS_STOPPING:   return pairNext == PN_SCAN ? "scanning" : "connecting";
    case PS_SCANNING:   return "scanning";
    case PS_READY:      return "ready";
    case PS_CONNECTING: return "connecting";
    case PS_PAIRED:     return "paired";
    default:            return "failed";
  }
}
void pairSet(PairState st) {
  const char* before = pairText();
  pairState = st; pairT0 = millis();
  pairingHold = (st == PS_STOPPING || st == PS_SCANNING || st == PS_READY || st == PS_CONNECTING);
  if (strcmp(before, pairText()) != 0) { pairDirty = true; Serial.printf("Pairing: %s\n", pairText()); }   // "stopping" and "scanning" read the same
}

void publishPairing() { pub("pairing", pairText()); }
void publishPeer() {
  const uint8_t* a = a2dp.peerAddr();
  if (!a) { pub("peer", "{\"name\":\"\",\"addr\":\"\"}"); return; }
  char as[18]; pairFormatMac(a, as);
  char nm[33] = "";
  if (!strcmp(as, peerNameAddr)) pairClean(peerName, nm, sizeof(nm));
  char b[96]; snprintf(b, sizeof(b), "{\"name\":\"%s\",\"addr\":\"%s\"}", nm, as);
  pub("peer", b);
}

void publishKnown() { char b[560]; pairKnownJson(b, sizeof(b)); pub("known", b); }

static void pairFail(const char* why) {
  char b[140]; snprintf(b, sizeof(b), "pairing failed: %s", why);
  setErr(b); publishStream();
  Serial.println(b); pub("event", b, false);
  a2dp.resetGhost();                                        // do not wait 30 s for the watchdog
  a2dp.resumeReconnect();                                   // the old speaker, if there was one, comes back
  pairSet(PS_FAILED);
}
static void pairBeginStop(PairNext next) {
  pairNext = next; pairCancelled = false;
  pairingHold = true; toneOn = false; cmdGen++;             // the stream closes now; wantPlay is kept, see pairingHold
  a2dp.pauseReconnect();                                    // before disconnect(), which also switches it off
  a2dp.resetGhost();
  pairWaitAcl = a2dp.is_connected();
  pairDiscSeq = a2dp.aclDiscCount;
  if (pairWaitAcl) a2dp.disconnect();
  pairSet(PS_STOPPING);
}
static void pairStartScan() {
  pairHitsReset();
  pub("pairing/devices", "[]");
  a2dp.scanStopped = false; a2dp.scanOwned = true;
  uint8_t len = (uint8_t)((pairSeconds * 100 + 127) / 128); // inquiry length in units of 1.28 s
  esp_err_t err = esp_bt_gap_start_discovery(ESP_BT_INQ_MODE_GENERAL_INQUIRY, len, 0);
  if (err != ESP_OK) {
    a2dp.scanOwned = false;
    char b[40]; snprintf(b, sizeof(b), "the scan could not start (error %d)", (int)err);
    pairFail(b);
    return;
  }
  pairSet(PS_SCANNING);
}
static void pairStartConnect() {
  pairSet(PS_CONNECTING);
  pairAclSeq = a2dp.aclConnCount;                           // only a result after this point counts
  if (!a2dp.connectTo(pairTarget)) pairFail("could not start connecting");
}
static void pairOk() {
  char as[18]; pairFormatMac(pairTarget, as);
  a2dp.commitPeer(pairTarget);
  const char* nm = pairHitName(pairTarget);                 // known from the scan, if it was in it
  strncpy(peerName, nm ? nm : "", sizeof(peerName) - 1); peerName[sizeof(peerName) - 1] = 0;
  strcpy(peerNameAddr, as);
  pairPeerSave(as, peerName);
  if (pairKnownAdd(as, peerName)) knownDirty = true;        // remembered, so it can be chosen again without a scan
  peerDirty = true; pairNameAsked = false;
  setErr(""); publishStream();
  { char b[100]; snprintf(b, sizeof(b), "paired with %s (%s)", peerName[0] ? peerName : "a new speaker", as); Serial.println(b); pub("event", b, false); }
  pairSet(PS_PAIRED);
}

void pairingRequestScan(uint32_t secs) {
  if (pairState == PS_STOPPING || pairState == PS_SCANNING || pairState == PS_CONNECTING) return;   // busy
  pairSeconds = secs < 2 ? 2 : (secs > 61 ? 61 : secs);
  pairBeginStop(PN_SCAN);
}
void pairingRequestSelect(const uint8_t* addr) {
  if (pairState == PS_STOPPING || pairState == PS_CONNECTING) return;
  memcpy(pairTarget, addr, 6);
  if (pairState == PS_SCANNING) { pairNext = PN_CONNECT; esp_bt_gap_cancel_discovery(); return; }   // continues when the scan has stopped
  pairBeginStop(PN_CONNECT);
}
void pairingRequestCancel() {
  if (pairState == PS_SCANNING)      { pairCancelled = true; esp_bt_gap_cancel_discovery(); }
  else if (pairState == PS_READY)    { a2dp.resumeReconnect(); pairSet(PS_IDLE); }
  else if (pairState == PS_PAIRED || pairState == PS_FAILED) pairSet(PS_IDLE);
}

void pairingTick() {
  const uint32_t now = millis();
  switch (pairState) {
    case PS_STOPPING: {
      // Starting a connection while the old link is still closing wedges the Bluetooth stack (seen in testing):
      // the old link's "disconnected" event is taken for the new attempt failing, and nothing is paged
      // afterwards. So wait until the library is unconnected and the ACL link has really closed.
      const bool down = a2dp.libUnconnected() && !a2dp.is_connected() && (!pairWaitAcl || a2dp.aclDiscCount != pairDiscSeq);
      if (down || now - pairT0 > 8000) {
        if (!down) Serial.println("Pairing: the old link did not close in 8 s, going on anyway");
        if (pairNext == PN_SCAN) pairStartScan(); else pairStartConnect();
      }
      break;
    }
    case PS_SCANNING:
      if (a2dp.scanStopped) {
        a2dp.scanStopped = false;
        if (pairNext == PN_CONNECT)  pairStartConnect();
        else if (pairCancelled)      { a2dp.resumeReconnect(); pairSet(PS_IDLE); }
        else {
          char list[640]; pairBuildList(list, sizeof(list));
          pub("pairing/devices", list);
          Serial.printf("Pairing: scan done, %d devices, %u responses\n", (int)g_hits.n, (unsigned)g_hits.responses);
          pairSet(PS_READY);
        }
      } else if (now - pairT0 > pairSeconds * 1000UL + 15000UL) {      // the controller never said "stopped"
        esp_bt_gap_cancel_discovery();
        a2dp.scanOwned = false; a2dp.scanStopped = true;
      }
      break;
    case PS_READY:                                                      // the old speaker stays away while the user chooses
      if (now - pairT0 > 120000UL) { a2dp.resumeReconnect(); pairSet(PS_IDLE); }
      break;
    case PS_CONNECTING:
      if (a2dp.is_connected()) pairOk();
      else if (a2dp.aclConnCount != pairAclSeq && (a2dp.aclConnStat & 0xFF) != 0) {    // the controller says no (page timeout, authentication, ...)
        char why[100]; snprintf(why, sizeof(why), "%s. Is the speaker on and in pairing mode?", hciText(a2dp.aclConnStat));
        pairFail(why);
      }
      else if (now - pairT0 > 6000 && a2dp.libUnconnected()) pairFail("the speaker did not accept the connection. Is it in pairing mode?");
      else if (now - pairT0 > 20000)                         pairFail("no answer within 20 s");
      break;
    default: break;
  }

  // learn the name of the stored speaker if it is not known (for example after an update from an older firmware)
  const uint8_t* pa = a2dp.peerAddr();
  if (pa && a2dp.is_connected() && !pairNameAsked) {
    char as[18]; pairFormatMac(pa, as);
    if (strcmp(as, peerNameAddr) != 0 || !peerName[0]) {
      esp_bd_addr_t a; memcpy(a, pa, 6);
      esp_bt_gap_read_remote_name(a);
    }
    pairNameAsked = true;
  }
  if (a2dp.nameDirty && pa) {
    a2dp.nameDirty = false;
    char as[18]; pairFormatMac(pa, as);
    strncpy(peerName, a2dp.remoteName, sizeof(peerName) - 1); peerName[sizeof(peerName) - 1] = 0;
    strcpy(peerNameAddr, as);
    pairPeerSave(as, peerName);
    if (pairKnownAdd(as, peerName)) knownDirty = true;
    peerDirty = true;
  }
  if (pairDirty) { pairDirty = false; publishPairing(); }
  if (peerDirty) { peerDirty = false; publishPeer(); }
  if (knownDirty) { knownDirty = false; publishKnown(); }
}

// ---- buttons and volume on the speaker or headphones (AVRCP) ---------------------------
// Button presses arrive in the Bluetooth task: they are only queued there, and published from loop()
// on "<base>/remote" (play | pause | stop | next | previous | volume_up | volume_down). Home Assistant
// decides what they do: they show up in the event entity "Remote", and the integration can pass them to a
// Music Assistant player (its options).
static volatile uint8_t remoteKeys[8];
static volatile uint8_t remoteHead = 0, remoteTail = 0;

void onRemoteKey(uint8_t key, bool released) {
  if (released) return;                                  // act on the press only
  uint8_t next = (remoteHead + 1) & 7;
  if (next == remoteTail) return;                        // queue full: drop
  remoteKeys[remoteHead] = key;
  remoteHead = next;
}

static const char* remoteKeyName(uint8_t key) {
  switch (key) {
    case ESP_AVRC_PT_CMD_PLAY:     return "play";
    case ESP_AVRC_PT_CMD_PAUSE:    return "pause";
    case ESP_AVRC_PT_CMD_STOP:     return "stop";
    case ESP_AVRC_PT_CMD_FORWARD:  return "next";
    case ESP_AVRC_PT_CMD_BACKWARD: return "previous";
    case ESP_AVRC_PT_CMD_VOL_UP:   return "volume_up";
    case ESP_AVRC_PT_CMD_VOL_DOWN: return "volume_down";
    default:                       return nullptr;
  }
}

void remoteTick() {
  static uint8_t lastKey = 0; static uint32_t lastAt = 0;
  while (remoteTail != remoteHead) {
    uint8_t key = remoteKeys[remoteTail];
    remoteTail = (remoteTail + 1) & 7;
    const char* name = remoteKeyName(key);
    if (!name) { Serial.printf("Remote key 0x%02x ignored\n", key); continue; }
    if (key == lastKey && millis() - lastAt < 300) continue;      // some devices send a key twice
    lastKey = key; lastAt = millis();
    Serial.printf("Remote key: %s\n", name);
    pub("remote", name, false);                              // plain text, for YAML automations
    char ev[48]; snprintf(ev, sizeof(ev), "{\"event_type\":\"%s\"}", name);
    pub("remote_event", ev, false);                          // JSON, for the "Remote" event entity
  }
}

// A volume change made on the speaker: follow it. The publish waits 150 ms so that a held button does not
// flood MQTT, and the flash write waits until the changes stop (flash wears out).
static void volumeTick() {
  static uint32_t pubAt = 0, saveAt = 0;
  if (a2dp.volRawDirty) {
    a2dp.volRawDirty = false;
    int p = ((int)a2dp.volRaw * 100 + 63) / 127;
    if (p != volumePct) { volumePct = p; pubAt = millis() + 150; saveAt = millis() + 5000; Serial.printf("Volume on the speaker: %d%%\n", p); }
  }
  if (pubAt && (int32_t)(millis() - pubAt) >= 0)   { pubAt = 0;  publishVolume(); }
  if (saveAt && (int32_t)(millis() - saveAt) >= 0) { saveAt = 0; prefs.putUChar("vol", (uint8_t)volumePct); }
}

// ---- reconnect command (docs/PROTOCOL.md section 4) ------------------------------------
// Connected: drop the link cleanly and page the speaker again (the stream holds and resumes, as in an outage).
// Not connected: page now instead of waiting for the next 10 s heartbeat. The library cannot be asked to connect
// to a speaker it is already connected to: its state machine gets confused (seen in testing) until the watchdog
// puts it right.
static bool     refreshing = false;
static uint32_t refreshT0 = 0, refreshDiscSeq = 0;

void startRefresh() {
  if (refreshing) return;
  a2dp.pauseReconnect();                                    // before disconnect(), which also switches it off
  refreshDiscSeq = a2dp.aclDiscCount;
  a2dp.disconnect();
  refreshing = true; refreshT0 = millis();
  pub("event", "reconnect: dropping the link, then paging the speaker again", false);
}

void refreshTick() {
  if (!refreshing) return;
  const bool down = a2dp.libUnconnected() && !a2dp.is_connected() && a2dp.aclDiscCount != refreshDiscSeq;
  if (down || millis() - refreshT0 > 8000) {
    refreshing = false;
    a2dp.resumeReconnect();
    a2dp.pageNow();                                         // page now, not at the next heartbeat
  }
}

// ---- MQTT discovery (discovery.h) ---------------------------------------------------------
// After every MQTT connect the config messages are published one per loop() pass (retained), so the loop is
// never blocked for long. discovery_remove publishes empty retained messages instead: Home Assistant then
// deletes the entities. It also switches discovery off in the settings, otherwise the next connect would
// announce them again.
static size_t discIdx = 0;
static bool   discActive = false, discRemoving = false;

void discoveryStart(bool remove) { discIdx = 0; discActive = true; discRemoving = remove; }

void discoveryTick() {
  if (!discActive || !mqtt.connected()) return;
  static uint32_t lastAt = 0;
  if (millis() - lastAt < 20) return;                       // about 50 messages per second at most
  lastAt = millis();
  if (discIdx >= DISC_TOTAL) {
    discActive = false;
    Serial.printf("Discovery: %u messages %s\n", (unsigned)DISC_TOTAL, discRemoving ? "removed" : "published");
    return;
  }
  char topic[96], payload[720];
  size_t n = discBuild(discIdx, topic, sizeof(topic), payload, sizeof(payload));
  if (n == 0) Serial.printf("Discovery: message %u does not fit, skipped\n", (unsigned)discIdx);
  else if (!mqtt.publish(topic, (discRemoving || discIsCleanup(discIdx)) ? "" : payload, true)) Serial.printf("Discovery: publish of message %u failed\n", (unsigned)discIdx);
  discIdx++;
}

void onMqtt(char* t, byte* payload, unsigned int len) {
  String cmd; for (unsigned int i = 0; i < len; i++) cmd += (char)payload[i];
  cmd.trim();
  Serial.printf("MQTT cmd: %s\n", cmd.c_str());

  if (otaBusy() && cmd != "restart") { pub("event", "busy with a firmware update, command ignored", false); return; }
  if (cmd.startsWith("ota ")) {
    if (const char* e = otaStart(cmd.c_str() + 4)) { snprintf(g_otaError, sizeof(g_otaError), "%s", e); g_otaState = OTA_FAILED; g_otaDirty = true; }
    return;
  }

  if (cmd == "play" || cmd.startsWith("play ")) {
    String arg = cmd.substring(4); arg.trim();
    if (arg.length() > 0) {
      Url u;
      if (!parseUrl(arg, u) || u.tls || arg.length() >= sizeof(curUrl)) {
        setErr("play: needs a valid http:// URL (max 383 characters)"); publishStream(); return;
      }
      xSemaphoreTake(urlMux, portMAX_DELAY); strncpy(curUrl, arg.c_str(), sizeof(curUrl) - 1); curUrl[sizeof(curUrl) - 1] = 0; xSemaphoreGive(urlMux);
    } else if (!curUrl[0]) {                             // a bare "play" resumes the last URL since boot (RAM only)
      setErr("play: no URL yet since boot, use play <url>"); publishStream(); return;
    }
    toneOn = false;
    wantPlay = true; cmdGen++;                           // Music Assistant URLs are session-bound: never saved
  }
  else if (cmd.startsWith("play_hold")) { setErr("play_hold was removed: use play <url> (it always holds)"); publishStream(); }
  else if (cmd == "stop")     { wantPlay = false; cmdGen++; }
  else if (cmd.startsWith("volume")) { setVolumePct(cmd.substring(6).toInt()); }
  else if (cmd == "tone_on")  { toneOn = true; }
  else if (cmd == "tone_off") { toneOn = false; }
  else if (cmd == "reconnect") {
    const bool pairingBusy = pairState == PS_STOPPING || pairState == PS_SCANNING || pairState == PS_READY || pairState == PS_CONNECTING;
    if (pairingBusy)               { setErr("reconnect: not while pairing is busy"); publishStream(); }
    else if (a2dp.is_connected())  startRefresh();
    else                           a2dp.pageNow();
  }
  else if (cmd == "forget") {
    if (const uint8_t* fa = a2dp.peerAddr()) { char fs[18]; pairFormatMac(fa, fs); pairKnownRemove(fs); }   // forgotten for good
    a2dp.disconnect(); delay(1500); a2dp.clean_last_connection(); pairPeerClear(); cleanRestart();
  }
  else if (cmd == "restart")  { cleanRestart(); }
  else if (cmd == "setup_portal") {                        // for boards without a BOOT button
    Serial.println("MQTT: restarting into the setup portal");
    pub("event", "restarting into the setup portal (closes by itself after 10 minutes)", false);
    cfgSetFlag("portal", 1);
    cleanRestart();
  }
  else if (cmd == "pair_scan" || cmd.startsWith("pair_scan ")) {
    String a = cmd.substring(9); a.trim();
    long secs = a.length() ? a.toInt() : 20; if (secs <= 0) secs = 20;
    pairingRequestScan((uint32_t)secs);
  }
  else if (cmd == "pair_select" || cmd.startsWith("pair_select ")) {
    String a = cmd.substring(11); a.trim();
    uint8_t m[6];
    if (!pairParseMac(a.c_str(), m)) { setErr("pair_select: needs an address like aa:bb:cc:dd:ee:ff"); publishStream(); }
    else pairingRequestSelect(m);
  }
  else if (cmd == "pair_cancel") { pairingRequestCancel(); }
  else if (cmd == "discovery_remove") {
    discoveryStart(true);
    cfg.discovery = false; cfgSave();                      // stay removed after the next connect; "cfg discovery 1" turns it on again
    pub("event", "discovery removed and switched off", false);
  }
}

static bool g_mqttUnverified = false;   // MQTT settings changed and not yet seen working (flag "mqttok" = 0)

// New MQTT settings that never reached the broker: reopen the setup portal after 2.5 minutes, with a hint.
static void mqttVerifyTick() {
  if (!g_mqttUnverified || mqtt.connected() || millis() < 150000UL) return;
  Serial.println("MQTT: the new settings did not reach the broker, reopening the setup portal");
  cfgSetFlag("portal", 1); cfgSetFlag("perr", 2);
  cleanRestart();
}

void mqttEnsure() {
  static uint32_t last = 0;
#if TEST_NO_MQTT
  static bool told = false;
  if (!told) { told = true; Serial.println("TEST_NO_MQTT: this build does not connect to MQTT (rollback test)"); }
  return;
#endif
  if (!cfg.mqttHost[0] || mqtt.connected() || WiFi.status() != WL_CONNECTED) return;
  if (millis() - last < 5000) return;
  last = millis();
  String lwt = topic("status");
  const bool auth = cfg.mqttUser[0] != 0;
  if (mqtt.connect(devId, auth ? cfg.mqttUser : nullptr, auth ? cfg.mqttPass : nullptr, lwt.c_str(), 0, true, "offline")) {
    Serial.println("MQTT connected");
    if (g_mqttUnverified) { g_mqttUnverified = false; cfgSetFlag("mqttok", 1); cfgSetFlag("perr", 0); Serial.println("MQTT: the settings are verified"); }
    mqtt.subscribe(topic("cmd").c_str());
    publishAll();
    if (cfg.discovery) discoveryStart(false);
    wifiReportOnce();
    static bool bootReported = false;
    if (!bootReported) { bootReported = true; pub("boot", resetText(esp_reset_reason()), false); }
  } else {
    Serial.printf("MQTT failed, rc=%d\n", mqtt.state());
  }
}

// ---- telemetry --------------------------------------------------------------------
static uint32_t lastStatsMs = 0;
void publishStats() {
  lastStatsMs = millis();
  char b[384];
  snprintf(b, sizeof(b), "{\"buf_s\":%.1f,\"underruns\":%u,\"heap\":%u,\"min_heap\":%u,\"max_blk\":%u,\"stack_free_min\":%u,\"psram\":%u,\"rssi\":%d,\"ch\":%d,\"bssid\":\"%s\",\"up_s\":%lu,\"played_s\":%.2f}",
           ring.avail() / (float)OUT_HZ, (unsigned)underruns, ESP.getFreeHeap(), ESP.getMinFreeHeap(),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
           streamHandle ? (unsigned)uxTaskGetStackHighWaterMark(streamHandle) : 0u, ESP.getFreePsram(), WiFi.RSSI(), WiFi.channel(), WiFi.BSSIDstr().c_str(), (unsigned long)(millis() / 1000), playedSeconds());
  pub("stats", b, false);
  if (streamState == ST_STREAMING) Serial.printf("stats %s\n", b);
}

// ---- WiFi: which access points are around (log only) ----------------------------------------------
// Done once at boot, before Bluetooth starts, so it cannot disturb the audio link. The connection itself is the plain
// WiFi.begin(): the ESP32 picks the strongest access point that answers. An active and a passive scan are both logged
// because the ESP32's probe requests go out at 1 Mbit/s, which some access points ignore.
struct ApInfo { uint8_t bssid[6]; int ch; int rssi; bool active; bool passive; };
static ApInfo g_aps[12];
static int    g_apN = 0;

static void wifiScanOnce(bool passive) {
  int n = WiFi.scanNetworks(false, false, passive, passive ? 250 : 120);
  for (int i = 0; i < n; i++) {
    if (WiFi.SSID(i) != cfg.wifiSsid) continue;
    const uint8_t* b = WiFi.BSSID(i);
    int at = -1;
    for (int k = 0; k < g_apN; k++) if (!memcmp(g_aps[k].bssid, b, 6)) at = k;
    if (at < 0) {
      if (g_apN >= 12) continue;
      at = g_apN++;
      memcpy(g_aps[at].bssid, b, 6); g_aps[at].ch = WiFi.channel(i); g_aps[at].rssi = WiFi.RSSI(i);
      g_aps[at].active = g_aps[at].passive = false;
    }
    if (WiFi.RSSI(i) > g_aps[at].rssi) g_aps[at].rssi = WiFi.RSSI(i);
    (passive ? g_aps[at].passive : g_aps[at].active) = true;
  }
  WiFi.scanDelete();
}

// Returns the index of the strongest access point of our network in g_aps, or -1 if none was seen.
static int wifiScanAps(bool alsoActive = true) {
  g_apN = 0;
  if (alsoActive) wifiScanOnce(false);
  wifiScanOnce(true);
  int best = -1;
  for (int i = 0; i < g_apN; i++) {
    char as[18]; pairFormatMac(g_aps[i].bssid, as);
    Serial.printf("WiFi: \"%s\" %s ch%d %d dBm%s\n", cfg.wifiSsid, as, g_aps[i].ch, g_aps[i].rssi,
                  (g_aps[i].active || !alsoActive) ? "" : " (seen by the passive scan only)");
    if (best < 0 || g_aps[i].rssi > g_aps[best].rssi) best = i;
  }
  if (g_apN == 0) Serial.printf("WiFi: no access point named \"%s\" seen, letting the ESP32 try\n", cfg.wifiSsid);
  return best;
}

// Once, after the first MQTT connect: which access point we use and which others were visible (an event, so it ends up in
// the Logbook). Helps when a unit sits on a weak access point although a strong one is near.
static bool wifiReportSent = false;
static void wifiReportOnce() {
  if (wifiReportSent || WiFi.status() != WL_CONNECTED) return;
  wifiReportSent = true;
  String mine = WiFi.BSSIDstr();
  char b[300];
  int n = snprintf(b, sizeof(b), "WiFi: connected to %s ch%d %d dBm", mine.c_str(), (int)WiFi.channel(), (int)WiFi.RSSI());
  int shown = 0;
  for (int i = 0; i < g_apN && shown < 4 && n < (int)sizeof(b) - 72; i++) {
    char as[18]; pairFormatMac(g_aps[i].bssid, as);
    if (!strcasecmp(as, mine.c_str())) continue;
    n += snprintf(b + n, sizeof(b) - n, "%s %s ch%d %d dBm%s", shown ? "," : "; also visible:", as, g_aps[i].ch,
                  g_aps[i].rssi, g_aps[i].active ? "" : " (passive scan only)");
    shown++;
  }
  Serial.println(b);
  pub("event", b, false);
}



// ---- WiFi: move to the strongest access point of the boot scan ------------------------------------------------------
// Seen with some WiFi 7 access points: right after a restart the strongest access point does not answer the ESP32's join,
// so it ends up on a far weaker one; a join later on does reach the strong one. No scan is done while the unit runs (it
// shares the radio with Bluetooth): the access points and their signal come from the scan at boot. A move is made
//  - once per boot, 45 s after start, if the unit sits on an access point at least 15 dB weaker than the best one and no
//    audio is playing (while audio plays it waits, checked every 30 s, given up 5 minutes after boot);
//  - while playing, when the stream keeps running dry (3 underruns within a minute) and an access point at least 10 dB
//    stronger was seen; the audio breaks up anyway, and the stream picks up again after the move. At most once per
//    10 minutes.
// An access point that does not take the unit is left alone for 15 minutes; the unit then goes back to any access point.
static bool     g_settleDone = false;
static uint32_t g_settleNext = 45000;
static uint32_t g_lastMoveMs = 0;
static char     g_moveMsg[160] = "";
static uint8_t  g_badAp[6] = {0};
static uint32_t g_badApUntil = 0;

static bool wifiWaitConnected(uint32_t ms) {
  const uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < ms) delay(100);
  return WiFi.status() == WL_CONNECTED;
}

// The strongest access point of the boot scan that is not the current one (and not refused lately), or -1.
static int wifiBestOther() {
  const uint8_t* mine = WiFi.BSSID();
  const bool badActive = (int32_t)(g_badApUntil - millis()) > 0;
  int best = -1;
  for (int i = 0; i < g_apN; i++) {
    if (mine && !memcmp(g_aps[i].bssid, mine, 6)) continue;
    if (badActive && !memcmp(g_aps[i].bssid, g_badAp, 6)) continue;
    if (best < 0 || g_aps[i].rssi > g_aps[best].rssi) best = i;
  }
  return best;
}

static void wifiMoveTo(int best, const char* why) {
  const int cur = WiFi.RSSI();
  char fromS[18] = "?", toS[18];
  const uint8_t* mine = WiFi.BSSID();
  if (mine) pairFormatMac(mine, fromS);
  pairFormatMac(g_aps[best].bssid, toS);
  Serial.printf("WiFi: on %s (%d dBm) while %s was seen at %d dBm (%s), moving there\n", fromS, cur, toS, g_aps[best].rssi, why);
  g_lastMoveMs = millis();
  WiFi.disconnect();
  delay(200);
  WiFi.begin(cfg.wifiSsid, cfg.wifiPass, g_aps[best].ch, g_aps[best].bssid);
  if (wifiWaitConnected(10000)) {
    snprintf(g_moveMsg, sizeof(g_moveMsg), "WiFi: moved from %s (%d dBm) to %s (%d dBm), %s", fromS, cur, toS, (int)WiFi.RSSI(), why);
  } else {
    memcpy(g_badAp, g_aps[best].bssid, 6);
    g_badApUntil = millis() + 900000UL;
    WiFi.disconnect();
    delay(200);
    WiFi.begin(cfg.wifiSsid, cfg.wifiPass);
    wifiWaitConnected(15000);
    snprintf(g_moveMsg, sizeof(g_moveMsg), "WiFi: %s did not answer (%s), now on %s (%d dBm)", toS, why,
             WiFi.BSSIDstr().c_str(), (int)WiFi.RSSI());
  }
  Serial.println(g_moveMsg);
}

static void wifiMoveTick() {
  if (g_moveMsg[0] && mqtt.connected()) { pub("event", g_moveMsg, false); g_moveMsg[0] = 0; }
  if (WiFi.status() != WL_CONNECTED || pairingHold || otaBusy()) return;   // pairingHold: pairing is busy ("paired" and "failed" are not)
  const uint32_t now = millis();

  // the stream keeps running dry: 3 underruns within a minute
  static uint32_t winStart = 0, winCount = 0;
  const uint32_t u = underruns;
  if (streamState != ST_STREAMING || u < winCount || now - winStart > 60000) { winStart = now; winCount = u; }
  else if (u - winCount >= 3 && (g_lastMoveMs == 0 || now - g_lastMoveMs > 600000UL)) {
    winStart = now; winCount = u;
    const int best = wifiBestOther();
    if (best >= 0 && g_aps[best].rssi >= WiFi.RSSI() + 10) { wifiMoveTo(best, "the stream kept running dry"); return; }
  }

  // once after boot, while no audio plays
  if (g_settleDone || (int32_t)(now - g_settleNext) < 0) return;
  g_settleNext = now + 30000;
  if (now > 300000UL) { g_settleDone = true; return; }
  const int best = wifiBestOther();
  if (best < 0 || g_aps[best].rssi < WiFi.RSSI() + 15) { g_settleDone = true; return; }   // already on a good one
  if (streamState == ST_STREAMING || streamState == ST_CONNECTING) return;              // try later
  g_settleDone = true;
  wifiMoveTo(best, "after boot");
}

// ---- serial console ("cfg ..." lines, see config.h) ---------------------------------
static CfgResult serialPoll() {
  static String line;
  CfgResult result = CFG_IGNORED;
  while (Serial.available()) {
    char ch = (char)Serial.read();
    if (ch == '\r') continue;
    if (ch != '\n') { if (line.length() < 160) line += ch; continue; }
    CfgResult r = cfgShell(line.c_str());
    line = "";
    if (r == CFG_RESTART) result = CFG_RESTART;
  }
  return result;
}
void portalIdle() { if (serialPoll() == CFG_RESTART) ESP.restart(); }

// ---- setup / loop -----------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  delay(200);
  cfgLoad();
  otaBootCheck();                                         // a new firmware on trial: count the boot, go back after too many
  Serial.printf("\nESP Bluetooth Audio Streamer %s, device %s, MQTT base %s\n", FW_VERSION, devId, baseTopic);
  Serial.printf("PSRAM: %s, size %u, free %u; heap free %u\n", psramFound() ? "yes" : "NO", ESP.getPsramSize(), ESP.getFreePsram(), ESP.getFreeHeap());

  pinMode(0, INPUT_PULLUP);                               // BOOT button: hold 10 s to reopen the setup portal

  // Setup portal: no WiFi or MQTT settings yet, or asked for (BOOT button, "cfg setup", or a failed connection).
  // It runs before the buffers and Bluetooth exist, so it has the whole heap.
  if (!cfg.wifiSsid[0] || !cfg.mqttHost[0] || cfgFlag("portal", 0)) {
    cfgSetFlag("portal", 0);                              // a power cycle leaves the portal
    otaTrialAcceptQuietly();                              // someone is at the device: a new firmware needs no trial
    g_portalRoutes = otaPortalRoutes;                     // firmware upload page
    portalRun(portalIdle);                                // never returns
  }

  if (!ring.init(RING_FRAMES)) { Serial.println("FATAL: cannot allocate PCM ring (is PSRAM enabled?)"); while (true) delay(1000); }
  pump = new Mp3Pump();
  if (!pump->init()) { Serial.println("FATAL: cannot allocate decoder buffers"); while (true) delay(1000); }

  urlMux = xSemaphoreCreateMutex();
  prefs.begin("w2bt", false);                              // volume
  curUrl[0] = 0;
  wantPlay = false;                                       // playback always starts from Home Assistant

  WiFi.mode(WIFI_STA);
  WiFi.setHostname(devId);
  WiFi.setAutoReconnect(true);
  WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);              // default is "first AP found", not the strongest
  WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
  wifiScanAps();                                          // only for the log; Bluetooth is not running yet, so this cannot disturb it
  WiFi.begin(cfg.wifiSsid, cfg.wifiPass);                 // the ESP32 picks the strongest access point it gets an answer from
  g_mqttUnverified = !cfgFlag("mqttok", 1);
  if (!cfgFlag("wifiok", 1)) {                            // new settings that have not worked yet
    Serial.printf("WiFi: checking the new settings for \"%s\"\n", cfg.wifiSsid);
    const uint32_t t0 = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - t0 < 30000) delay(200);
    if (WiFi.status() == WL_CONNECTED) {
      cfgSetFlag("wifiok", 1); cfgSetFlag("perr", 0);
      Serial.println("WiFi: connected, the settings are verified");
    } else {
      cfgSetFlag("portal", 1); cfgSetFlag("perr", 1);
      Serial.println("WiFi: could not connect, reopening the setup portal");
      delay(200);
      ESP.restart();
    }
  }

  mqtt.setBufferSize(768);                                // play <url> can be long
  mqtt.setServer(cfg.mqttHost, cfg.mqttPort);
  mqtt.setCallback(onMqtt);

  a2dp.set_on_connection_state_changed(onConnState);
  a2dp.set_on_audio_state_changed_post(onAudioState);
  a2dp.set_data_callback_in_frames(getFrames);
  a2dp.set_avrc_passthru_command_callback(onRemoteKey);   // must come before start(): enables the AVRCP target
  a2dp.set_local_name(devId);
  a2dp.set_auto_reconnect(true, 1000000);
  setVolumePct(prefs.getUChar("vol", START_VOLUME_PCT), false);
  a2dp.start();
  pairPeerLoad(peerNameAddr, peerName);                   // the name of the stored speaker, kept from last time
  pairKnownLoad();
  if (const uint8_t* pa = a2dp.peerAddr()) {              // an update: the stored speaker joins the list of known ones
    char as[18]; pairFormatMac(pa, as);
    pairKnownAdd(as, strcmp(as, peerNameAddr) ? "" : peerName);
  }

  xTaskCreatePinnedToCore(streamTask, "stream", STREAM_STACK, nullptr, 2, &streamHandle, 1);
}

void loop() {
  static bool madeConnectable = false;
  if (cfg.speakerInitiated && !madeConnectable && millis() > CONNECTABLE_AFTER_MS) {
    a2dp.set_discoverability(ESP_BT_NON_DISCOVERABLE);
    a2dp.set_connectable(true);
    madeConnectable = true;
  }

  if (const char* w = a2dp.watchdog()) { Serial.printf("WATCHDOG: %s\n", w); pub("event", w, false); }

  mqttEnsure();
  mqtt.loop();

  if (a2dp.aclDiscDirty) {
    a2dp.aclDiscDirty = false;
    char b[96]; snprintf(b, sizeof(b), "ACL disconnect reason 0x%02X: %s", a2dp.aclDiscReason, hciText(a2dp.aclDiscReason));
    Serial.println(b); pub("event", b, false);
  }
  if (a2dp.aclConnDirty) {
    a2dp.aclConnDirty = false;
    char b[96]; snprintf(b, sizeof(b), "ACL connect status 0x%02X: %s", a2dp.aclConnStat, hciText(a2dp.aclConnStat));
    Serial.println(b);
    const int hci = a2dp.aclConnStat >= 0x100 ? a2dp.aclConnStat - 0x100 : a2dp.aclConnStat;   // ESP-IDF adds 0x100
    if (hci != 0x00 && hci != 0x04) pub("event", b, false);   // success and page timeouts are routine
  }
  if (btDirty)    { btDirty = false;    Serial.printf("BT state: %s\n", connText(btState)); publishBt(); }
  if (audioDirty) { audioDirty = false; Serial.printf("Audio state: %s\n", audioText(audioState)); pub("audio", audioText(audioState)); }

  // stream state / info on change
  static StreamState lastSt = (StreamState)-1; static bool lastPlaying = false; static uint32_t lastKbps = 0, lastHz = 0;
  if (streamState != lastSt || consumerPlaying != lastPlaying) {
    lastSt = streamState; lastPlaying = consumerPlaying;
    Serial.printf("Stream: %s\n", stateText(streamState));
    publishStream();
    publishStats();                                      // fresh position at every transition
  }
  if (pump && (pump->statKbps != lastKbps || pump->statHz != lastHz)) {
    lastKbps = pump->statKbps; lastHz = pump->statHz; publishInfo();
    Serial.printf("Decoding: %u kbps, %u Hz, %s -> 44100 Hz stereo\n", (unsigned)lastKbps, (unsigned)lastHz, pump->statCh == 1 ? "mono" : "stereo");
  }

  if (millis() - lastStatsMs > 5000) publishStats();      // telemetry every 5 s (and on every stream state change)

  a2dp.repairReconnectStatus();
  pairingTick();
  refreshTick();
  discoveryTick();
  wifiMoveTick();
  otaTick();
  mqttVerifyTick();

  // Paging watchdog: the library keeps paging the stored speaker but the controller reports no result at all
  // (neither success nor a page timeout) for 2 minutes. That is a wedged Bluetooth connect machinery, a restart clears it.
  static uint32_t aclSeen = 0, aclSeenAt = 0;
  const bool pairingBusy = pairState == PS_STOPPING || pairState == PS_SCANNING || pairState == PS_READY || pairState == PS_CONNECTING;
  if (a2dp.aclConnCount != aclSeen || a2dp.is_connected() || pairingBusy || !a2dp.pagingExpected()) {
    aclSeen = a2dp.aclConnCount; aclSeenAt = millis();
  } else if (millis() - aclSeenAt > 120000UL) {
    const char* m = "WATCHDOG: Bluetooth paging reports nothing for 2 minutes, restarting";
    Serial.println(m); pub("event", m, false);
    cleanRestart();
  }
  remoteTick();
  volumeTick();

  // BOOT button held for 10 s: reopen the setup portal
  static uint32_t bootLowSince = 0;
  if (digitalRead(0) == LOW) {
    if (!bootLowSince) bootLowSince = millis();
    else if (millis() - bootLowSince > 10000) {
      Serial.println("BOOT button held: restarting into the setup portal");
      pub("event", "BOOT button held, restarting into the setup portal", false);
      cfgSetFlag("portal", 1);
      cleanRestart();
    }
  } else bootLowSince = 0;

  if (serialPoll() == CFG_RESTART) cleanRestart();
  delay(10);
}
