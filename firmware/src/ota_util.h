// ota_util.h -- the parts of the firmware update that need no hardware (host-tested): parsing the "ota" command and the
// rule for trial boots. Include from main.cpp via ota.h, or from the host tests.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>

#define OTA_MAX_IMAGE      (4u * 1024u * 1024u)   // no app slot is larger
#define OTA_TRIAL_BOOTS    3                       // a new image may boot this often without proving itself

static int otaHexNibble(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

// 64 hex characters -> 32 bytes
static bool otaParseSha256(const char* s, size_t n, uint8_t out[32]) {
  if (n != 64) return false;
  for (int i = 0; i < 32; i++) {
    const int hi = otaHexNibble(s[2 * i]), lo = otaHexNibble(s[2 * i + 1]);
    if (hi < 0 || lo < 0) return false;
    out[i] = (uint8_t)(hi << 4 | lo);
  }
  return true;
}

// "<url> <size> <sha256>" (the part after "ota "). The URL must be plain http:// (the unit cannot do TLS next to
// Bluetooth), the size is the exact image size in bytes, the checksum the SHA-256 of the image in hex.
static bool otaParseCmd(const char* a, char* url, size_t urlSz, uint32_t* size, uint8_t sha[32]) {
  const char* tok[3]; size_t len[3]; int n = 0;
  while (*a) {
    while (*a == ' ') a++;
    if (!*a) break;
    if (n == 3) return false;                               // more than three parts
    tok[n] = a;
    while (*a && *a != ' ') a++;
    len[n] = (size_t)(a - tok[n]);
    n++;
  }
  if (n != 3) return false;
  if (len[0] < 8 || strncmp(tok[0], "http://", 7) != 0 || len[0] >= urlSz) return false;
  if (len[1] == 0 || len[1] > 8) return false;
  uint32_t sz = 0;
  for (size_t i = 0; i < len[1]; i++) {
    if (tok[1][i] < '0' || tok[1][i] > '9') return false;
    sz = sz * 10 + (uint32_t)(tok[1][i] - '0');
  }
  if (sz == 0 || sz > OTA_MAX_IMAGE) return false;
  if (!otaParseSha256(tok[2], len[2], sha)) return false;
  memcpy(url, tok[0], len[0]); url[len[0]] = 0;
  *size = sz;
  return true;
}

// Boots of the new image so far (counted before this one): go back to the previous image?
static bool otaTrialRevert(uint8_t bootsSoFar) { return bootsSoFar >= OTA_TRIAL_BOOTS; }
