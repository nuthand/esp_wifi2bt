// pairing.h -- helpers for the pairing flow (docs/PROTOCOL.md, section 5): scan results, MAC
// addresses, the JSON device list and the record of the stored speaker. The state machine itself
// lives in main.cpp because it needs the A2DP object.
//
// Include from main.cpp only (everything is static).
#pragma once
#include <Arduino.h>
#include <Preferences.h>
#include <esp_gap_bt_api.h>

#define PAIR_MAX_HITS   24          // devices remembered during one scan
#define PAIR_LIST_MAX   8           // devices published in the list
#define PAIR_NAME_MAX   24          // longest name published

struct PairHit {
  char     name[33];
  uint8_t  addr[6];
  int8_t   rssi;
  uint32_t cod;
  bool     audio;                   // class of device says rendering or audio service
};
struct PairHits {
  PairHit           hit[PAIR_MAX_HITS];
  volatile int      n = 0;
  volatile uint32_t responses = 0;  // all inquiry responses, duplicates included
};
static PairHits g_hits;

static void pairHitsReset() { g_hits.n = 0; g_hits.responses = 0; }

// Called from the Bluetooth task for every inquiry response: light work only, no printing.
static void pairHitsAdd(esp_bt_gap_cb_param_t* param) {
  g_hits.responses++;
  uint32_t cod = 0; int rssi = -129; uint8_t* eir = nullptr;
  char name[33] = "";
  for (int i = 0; i < param->disc_res.num_prop; i++) {
    esp_bt_gap_dev_prop_t* p = param->disc_res.prop + i;
    switch (p->type) {
      case ESP_BT_GAP_DEV_PROP_COD:    cod  = *(uint32_t*)p->val; break;
      case ESP_BT_GAP_DEV_PROP_RSSI:   rssi = *(int8_t*)p->val;   break;
      case ESP_BT_GAP_DEV_PROP_EIR:    eir  = (uint8_t*)p->val;   break;
      case ESP_BT_GAP_DEV_PROP_BDNAME: { int n = p->len; if (n > 32) n = 32; memcpy(name, p->val, n); name[n] = 0; break; }
      default: break;
    }
  }
  if (!name[0] && eir) {
    uint8_t len = 0;
    uint8_t* d = esp_bt_gap_resolve_eir_data(eir, ESP_BT_EIR_TYPE_CMPL_LOCAL_NAME, &len);
    if (!d) d = esp_bt_gap_resolve_eir_data(eir, ESP_BT_EIR_TYPE_SHORT_LOCAL_NAME, &len);
    if (d) { if (len > 32) len = 32; memcpy(name, d, len); name[len] = 0; }
  }

  int n = g_hits.n;                                  // one entry per address; later responses refine it
  for (int i = 0; i < n; i++) {
    if (memcmp(g_hits.hit[i].addr, param->disc_res.bda, 6) == 0) {
      if (rssi != -129) g_hits.hit[i].rssi = (int8_t)rssi;
      if (!g_hits.hit[i].name[0] && name[0]) strcpy(g_hits.hit[i].name, name);
      return;
    }
  }
  if (n >= PAIR_MAX_HITS) return;
  PairHit& h = g_hits.hit[n];
  memcpy(h.addr, param->disc_res.bda, 6);
  strcpy(h.name, name);
  h.rssi = (int8_t)(rssi == -129 ? -128 : rssi);
  h.cod = cod;
  h.audio = esp_bt_gap_is_valid_cod(cod) &&
            (esp_bt_gap_get_cod_srvc(cod) & (ESP_BT_COD_SRVC_RENDERING | ESP_BT_COD_SRVC_AUDIO));
  g_hits.n = n + 1;                                  // publish the entry last
}

// Name of a device found in the last scan, or nullptr.
static const char* pairHitName(const uint8_t addr[6]) {
  int n = g_hits.n;
  for (int i = 0; i < n; i++)
    if (memcmp(g_hits.hit[i].addr, addr, 6) == 0 && g_hits.hit[i].name[0]) return g_hits.hit[i].name;
  return nullptr;
}

// ---- addresses --------------------------------------------------------------------------------
static void pairFormatMac(const uint8_t a[6], char out[18]) {
  snprintf(out, 18, "%02x:%02x:%02x:%02x:%02x:%02x", a[0], a[1], a[2], a[3], a[4], a[5]);
}

static int pairHexVal(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

// "aa:bb:cc:dd:ee:ff" (also with - as separator). False if malformed or all zeros.
static bool pairParseMac(const char* s, uint8_t out[6]) {
  if (!s || strlen(s) != 17) return false;
  uint8_t tmp[6]; bool nonZero = false;
  for (int i = 0; i < 6; i++) {
    int hi = pairHexVal(s[i * 3]), lo = pairHexVal(s[i * 3 + 1]);
    if (hi < 0 || lo < 0) return false;
    if (i < 5 && s[i * 3 + 2] != ':' && s[i * 3 + 2] != '-') return false;
    tmp[i] = (uint8_t)(hi * 16 + lo);
    if (tmp[i]) nonZero = true;
  }
  if (!nonZero) return false;
  memcpy(out, tmp, 6);
  return true;
}

// Keep a name safe inside JSON: control characters, quotes, backslashes and non-ASCII become "_".
static void pairClean(const char* in, char* out, size_t outLen) {
  size_t j = 0;
  for (size_t i = 0; in[i] && j + 1 < outLen; i++) {
    unsigned char c = (unsigned char)in[i];
    out[j++] = (c < 0x20 || c == '"' || c == '\\' || c >= 0x7F) ? '_' : (char)c;
  }
  out[j] = 0;
}

// JSON array of the audio sinks of the last scan, strongest first, at most PAIR_LIST_MAX:
//   [{"name":"Living room speaker","addr":"00:1b:66:aa:bb:01","rssi":-47}]
// Returns the length, and never writes more than outLen bytes.
static size_t pairBuildList(char* out, size_t outLen) {
  size_t pos = 0;
  if (outLen < 3) { if (outLen) out[0] = 0; return 0; }
  out[pos++] = '[';
  bool used[PAIR_MAX_HITS] = {false};
  int n = g_hits.n, listed = 0;
  for (int round = 0; round < PAIR_LIST_MAX; round++) {
    int best = -1;
    for (int i = 0; i < n; i++)
      if (!used[i] && g_hits.hit[i].audio && (best < 0 || g_hits.hit[i].rssi > g_hits.hit[best].rssi)) best = i;
    if (best < 0) break;
    used[best] = true;
    const PairHit& h = g_hits.hit[best];
    char nm[PAIR_NAME_MAX + 1]; pairClean(h.name, nm, sizeof(nm));
    char as[18]; pairFormatMac(h.addr, as);
    char one[96];
    int w = snprintf(one, sizeof(one), "%s{\"name\":\"%s\",\"addr\":\"%s\",\"rssi\":%d}", listed ? "," : "", nm, as, h.rssi);
    if (w < 0 || pos + (size_t)w + 2 > outLen) break;
    memcpy(out + pos, one, w); pos += w; listed++;
  }
  out[pos++] = ']';
  out[pos] = 0;
  return pos;
}

// ---- the stored speaker (name for the "peer" topic; the address itself is stored by the A2DP library)
static void pairPeerSave(const char* addr, const char* name) {
  Preferences p; p.begin("w2bt_peer", false);
  p.putString("addr", addr);
  p.putString("name", name);
  p.end();
}
static void pairPeerLoad(char addr[18], char name[33]) {
  addr[0] = 0; name[0] = 0;
  Preferences p; p.begin("w2bt_peer", false);
  p.getString("addr", addr, 18);
  p.getString("name", name, 33);
  p.end();
}
static void pairPeerClear() {                       // only the current speaker: the list of known speakers stays
  Preferences p; p.begin("w2bt_peer", false);
  if (p.isKey("addr")) p.remove("addr");
  if (p.isKey("name")) p.remove("name");
  p.end();
}

// ---- known speakers ------------------------------------------------------------------------------
// The A2DP library remembers one speaker only, but the Bluetooth stack keeps the pairing keys of all it ever paired
// with. This list (most recent first) lets Home Assistant offer them again: choosing one connects by address, and it
// works without pairing mode as long as the speaker still knows this unit. Stored in the same NVS namespace.
#define PAIR_KNOWN_MAX 6
struct KnownSpeaker { char addr[18]; char name[33]; };
static KnownSpeaker g_known[PAIR_KNOWN_MAX];
static int          g_knownN = 0;

static void pairKnownSave() {
  Preferences p; p.begin("w2bt_peer", false);
  p.putUChar("kn", (uint8_t)g_knownN);
  for (int i = 0; i < PAIR_KNOWN_MAX; i++) {
    char ka[12], kn[12]; snprintf(ka, sizeof(ka), "a%d", i); snprintf(kn, sizeof(kn), "n%d", i);
    if (i < g_knownN) { p.putString(ka, g_known[i].addr); p.putString(kn, g_known[i].name); }
    else              { if (p.isKey(ka)) p.remove(ka); if (p.isKey(kn)) p.remove(kn); }   // no error line for keys that are not there
  }
  p.end();
}

static void pairKnownLoad() {
  g_knownN = 0;
  Preferences p; p.begin("w2bt_peer", false);
  int n = p.getUChar("kn", 0);
  if (n > PAIR_KNOWN_MAX) n = PAIR_KNOWN_MAX;
  for (int i = 0; i < n; i++) {
    char ka[12], kn[12]; snprintf(ka, sizeof(ka), "a%d", i); snprintf(kn, sizeof(kn), "n%d", i);
    g_known[g_knownN].addr[0] = 0; g_known[g_knownN].name[0] = 0;
    p.getString(ka, g_known[g_knownN].addr, sizeof(g_known[g_knownN].addr));
    p.getString(kn, g_known[g_knownN].name, sizeof(g_known[g_knownN].name));
    if (g_known[g_knownN].addr[0]) g_knownN++;
  }
  p.end();
}

static int pairKnownFind(const char* addr) {
  for (int i = 0; i < g_knownN; i++) if (!strcasecmp(g_known[i].addr, addr)) return i;
  return -1;
}

// Put a speaker first in the list (or add it). An empty name does not overwrite a name that is already known.
// Returns true when the list changed.
static bool pairKnownAdd(const char* addr, const char* name) {
  if (!addr || !addr[0]) return false;
  char nm[33]; strncpy(nm, name ? name : "", sizeof(nm) - 1); nm[sizeof(nm) - 1] = 0;
  int at = pairKnownFind(addr);
  if (at == 0 && (!nm[0] || !strcmp(g_known[0].name, nm))) return false;           // already first, nothing new
  KnownSpeaker entry;
  strncpy(entry.addr, addr, sizeof(entry.addr) - 1); entry.addr[sizeof(entry.addr) - 1] = 0;
  strcpy(entry.name, nm);
  if (at >= 0) {
    if (!nm[0]) strcpy(entry.name, g_known[at].name);
    for (int i = at; i > 0; i--) g_known[i] = g_known[i - 1];
  } else {
    int last = g_knownN < PAIR_KNOWN_MAX ? g_knownN : PAIR_KNOWN_MAX - 1;           // the oldest falls off a full list
    for (int i = last; i > 0; i--) g_known[i] = g_known[i - 1];
    if (g_knownN < PAIR_KNOWN_MAX) g_knownN++;
  }
  g_known[0] = entry;
  pairKnownSave();
  return true;
}

static bool pairKnownRemove(const char* addr) {
  int at = addr ? pairKnownFind(addr) : -1;
  if (at < 0) return false;
  for (int i = at; i < g_knownN - 1; i++) g_known[i] = g_known[i + 1];
  g_knownN--;
  pairKnownSave();
  return true;
}

// [{"name":"Headphones","addr":"00:1b:66:aa:bb:02"}, ...] most recent first; names cleaned for JSON.
static size_t pairKnownJson(char* out, size_t outLen) {
  size_t pos = 0;
  if (outLen < 3) { if (outLen) out[0] = 0; return 0; }
  out[pos++] = '[';
  for (int i = 0; i < g_knownN; i++) {
    char nm[PAIR_NAME_MAX + 1]; pairClean(g_known[i].name, nm, sizeof(nm));
    char one[96];
    int w = snprintf(one, sizeof(one), "%s{\"name\":\"%s\",\"addr\":\"%s\"}", i ? "," : "", nm, g_known[i].addr);
    if (w < 0 || pos + (size_t)w + 2 > outLen) break;
    memcpy(out + pos, one, w); pos += w;
  }
  out[pos++] = ']';
  out[pos] = 0;
  return pos;
}
