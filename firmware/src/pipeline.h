// Audio pipeline pieces with no Arduino dependency (so they can be tested on a PC):
//   PcmRing   - lock-free single-producer/single-consumer ring of stereo int16 frames
//   Resampler - any input rate -> 44.1 kHz, mono->stereo, Catmull-Rom interpolation
//   Mp3Pump   - accumulates MP3 bytes, decodes with minimp3, resamples, pushes into the ring
// The including .cpp must define MINIMP3_IMPLEMENTATION exactly once before including this.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <atomic>
#include <algorithm>
#include "minimp3.h"

#ifdef ARDUINO
#include <esp_heap_caps.h>
static inline void* bigAlloc(size_t n) {          // prefer PSRAM, fall back to internal RAM
  void* p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  return p ? p : malloc(n);
}
#else
static inline void* bigAlloc(size_t n) { return malloc(n); }
#endif

static const uint32_t OUT_HZ = 44100;             // what the A2DP source expects

// ---------------------------------------------------------------------------
class PcmRing {
 public:
  bool init(uint32_t framesPow2) {
    cap = framesPow2;
    mask = cap - 1;
    buf = (int16_t*)bigAlloc((size_t)cap * 4);
    head = 0; tail = 0; floorv = 0;
    return buf != nullptr;
  }
  uint32_t capacity() const { return cap; }
  uint32_t avail() const { return head.load(std::memory_order_acquire) - tailEff(); }
  uint32_t space() const { return cap - avail(); }

  // producer side: caller must have checked space()
  void write(const int16_t* src, uint32_t frames) {
    uint32_t h = head.load(std::memory_order_relaxed);
    uint32_t idx = h & mask;
    uint32_t first = std::min(frames, cap - idx);
    memcpy(buf + (size_t)idx * 2, src, (size_t)first * 4);
    if (frames > first) memcpy(buf, src + (size_t)first * 2, (size_t)(frames - first) * 4);
    head.store(h + frames, std::memory_order_release);
  }

  // consumer side: returns frames actually read
  uint32_t read(int16_t* dst, uint32_t frames) {
    uint32_t t = tailEff();
    uint32_t n = std::min(frames, head.load(std::memory_order_acquire) - t);
    uint32_t idx = t & mask;
    uint32_t first = std::min(n, cap - idx);
    memcpy(dst, buf + (size_t)idx * 2, (size_t)first * 4);
    if (n > first) memcpy(dst + (size_t)first * 2, buf, (size_t)(n - first) * 4);
    tail.store(t + n, std::memory_order_release);
    return n;
  }

  // producer side: discard everything currently buffered (consumer need not be running)
  void flush() { floorv.store(head.load(std::memory_order_acquire), std::memory_order_release); }

 private:
  uint32_t tailEff() const {
    uint32_t t = tail.load(std::memory_order_acquire);
    uint32_t f = floorv.load(std::memory_order_acquire);
    return ((int32_t)(f - t) > 0) ? f : t;
  }
  int16_t* buf = nullptr;
  uint32_t cap = 0, mask = 0;
  std::atomic<uint32_t> head{0}, tail{0}, floorv{0};
};

// ---------------------------------------------------------------------------
class Resampler {
 public:
  void reset(uint32_t inHz) {
    in = inHz;
    step = (float)inHz / (float)OUT_HZ;
    t = 0;
    memset(h, 0, sizeof(h));
  }
  uint32_t inRate() const { return in; }

  // src: interleaved, ch = 1 or 2. dst: interleaved stereo. Returns output frames.
  size_t process(const int16_t* src, int ch, size_t n, int16_t* dst, size_t cap) {
    size_t o = 0;
    if (in == OUT_HZ) {
      for (size_t i = 0; i < n && o < cap; i++, o++) {
        int16_t l = src[i * ch];
        dst[o * 2] = l;
        dst[o * 2 + 1] = (ch == 2) ? src[i * ch + 1] : l;
      }
      return o;
    }
    for (size_t i = 0; i < n; i++) {
      float l = src[i * ch];
      float r = (ch == 2) ? src[i * ch + 1] : l;
      for (int k = 0; k < 3; k++) { h[0][k] = h[0][k + 1]; h[1][k] = h[1][k + 1]; }
      h[0][3] = l;
      h[1][3] = r;
      while (t < 1.0f) {
        if (o >= cap) return o;
        dst[o * 2] = cr(h[0], t);
        dst[o * 2 + 1] = cr(h[1], t);
        o++;
        t += step;
      }
      t -= 1.0f;
    }
    return o;
  }

 private:
  static int16_t cr(const float* p, float x) {       // Catmull-Rom between p[1] and p[2]
    float v = 0.5f * (2.0f * p[1] + (-p[0] + p[2]) * x +
                      (2.0f * p[0] - 5.0f * p[1] + 4.0f * p[2] - p[3]) * x * x +
                      (-p[0] + 3.0f * p[1] - 3.0f * p[2] + p[3]) * x * x * x);
    if (v > 32767.0f) v = 32767.0f;
    if (v < -32768.0f) v = -32768.0f;
    return (int16_t)lrintf(v);
  }
  uint32_t in = OUT_HZ;
  float step = 1.0f, t = 0;
  float h[2][4] = {};
};

// ---------------------------------------------------------------------------
class Mp3Pump {
 public:
  static const size_t BUF = 16 * 1024;
  static const size_t OUT_FRAMES = 4096;
  // minimp3 throws away bytes it cannot match to a frame, so never decode from a nearly
  // empty buffer: wait until there is plenty of look-ahead (~0.3 s at 192 kbps).
  static const size_t MIN_FILL = 8 * 1024;

  // stats, updated while decoding
  volatile uint32_t statHz = 0, statCh = 0, statKbps = 0;
  volatile uint32_t framesDecoded = 0, badFrames = 0;

  bool init() {
    dec = (mp3dec_t*)bigAlloc(sizeof(mp3dec_t));
    buf = (uint8_t*)bigAlloc(BUF);
    pcm = (int16_t*)bigAlloc(MINIMP3_MAX_SAMPLES_PER_FRAME * sizeof(int16_t));
    out = (int16_t*)bigAlloc(OUT_FRAMES * 4);
    if (!dec || !buf || !pcm || !out) return false;
    reset();
    return true;
  }
  void reset() {
    mp3dec_init(dec);
    filled = 0;
    rs.reset(OUT_HZ);
    statHz = statCh = statKbps = 0;
  }

  // network side: read straight into wptr(), then commit()
  size_t space() const { return BUF - filled; }
  uint8_t* wptr() { return buf + filled; }
  void commit(size_t n) { filled += n; }

  // Decode what is buffered. waitForSpace() is called when the ring is full; it should
  // sleep briefly and return false to abort. Returns number of frames pushed to the ring.
  template <class WaitFn>
  size_t pump(PcmRing& ring, WaitFn waitForSpace, bool finalFlush = false) {
    size_t pushed = 0;
    while (filled >= (finalFlush ? 1 : MIN_FILL)) {
      mp3dec_frame_info_t info;
      int samples = mp3dec_decode_frame(dec, buf, (int)filled, pcm, &info);
      if (info.frame_bytes == 0) break;                    // need more data
      consume(info.frame_bytes);
      if (samples <= 0) { badFrames = badFrames + 1; continue; }   // skipped junk / ID3
      if (info.hz < 16000 || info.channels < 1 || info.channels > 2) continue;

      framesDecoded = framesDecoded + 1;
      statHz = info.hz; statCh = info.channels; statKbps = info.bitrate_kbps;
      if ((uint32_t)info.hz != rs.inRate()) rs.reset(info.hz);

      size_t n = rs.process(pcm, info.channels, (size_t)samples, out, OUT_FRAMES);
      while (ring.space() < n) {
        if (!waitForSpace()) return pushed;                // caller wants out (stopped / BT lost)
      }
      ring.write(out, (uint32_t)n);
      pushed += n;
    }
    return pushed;
  }

 private:
  void consume(size_t n) {
    if (n >= filled) { filled = 0; return; }
    memmove(buf, buf + n, filled - n);
    filled -= n;
  }
  mp3dec_t* dec = nullptr;
  uint8_t* buf = nullptr;
  int16_t* pcm = nullptr;
  int16_t* out = nullptr;
  size_t filled = 0;
  Resampler rs;
};
