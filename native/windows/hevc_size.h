// Reads the picture size from HEVC sequence headers. Windows' HEVC decoder allocates for the size
// in the video well before it reports that size, so it has to be checked first.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// Video sizes are padded to whole blocks, 64 pixels at most.
static inline bool bvw_size_fits(uint32_t coded, uint32_t announced) {
  return coded >= (announced & ~1u) && coded <= ((announced + 63) & ~63u);
}

struct HevcBits {
  uint8_t d[192]; // the longest possible path to the size is about 130 bytes
  size_t bits = 0, at = 0;
  bool bad = false;
  HevcBits(const uint8_t *p, size_t len) {
    size_t n = 0;
    for (size_t i = 0, zeros = 0; i < len && n < sizeof d; i++) {
      if (zeros >= 2 && p[i] == 3) { zeros = 0; continue; } // escape byte
      if (zeros >= 2 && p[i] <= 1) break;                   // next unit
      zeros = p[i] ? 0 : zeros + 1;
      d[n++] = p[i];
    }
    bits = n * 8;
  }
  uint32_t get(int n) {
    uint32_t v = 0;
    while (n--) {
      if (at >= bits) { bad = true; return 0; }
      v = v << 1 | (d[at / 8] >> (7 - at % 8) & 1);
      at++;
    }
    return v;
  }
  void skip(size_t n) { at += n; }
  uint32_t ue() {
    int zeros = 0;
    while (!bad && !get(1)) if (++zeros > 31) bad = true;
    return bad ? 0 : (1u << zeros) - 1 + get(zeros);
  }
};

// False when any sequence header in this Annex B data is unreadable or isn't w by h.
static inline bool bvw_hevc_size_ok(const uint8_t *p, size_t len, uint32_t w, uint32_t h) {
  const uint8_t *end = p + len;
  for (const uint8_t *q = p; end - q >= 5; q++) {
    q = (const uint8_t *)memchr(q, 1, (size_t)(end - q));
    if (!q || end - q < 3) return true;
    if (q - p < 2 || q[-1] || q[-2]) continue;
    // Type 33 is the sequence header. Layers above 0 are extensions this decoder skips.
    if ((q[1] >> 1 & 63) != 33 || (q[1] & 1) || q[2] >> 3) continue;
    HevcBits b(q + 3, (size_t)(end - q - 3));
    b.skip(4);
    uint32_t sub = b.get(3);
    b.skip(1 + 96); // nesting flag, general profile and level
    uint32_t has = 0;
    if (sub) has = b.get(16);
    for (uint32_t i = 0; i < sub; i++) {
      if (has >> (15 - 2 * i) & 1) b.skip(88);
      if (has >> (14 - 2 * i) & 1) b.skip(8);
    }
    b.ue(); // id
    if (b.ue() == 3) b.skip(1);
    uint32_t cw = b.ue(), ch = b.ue();
    if (b.bad || !bvw_size_fits(cw, w) || !bvw_size_fits(ch, h)) return false;
  }
  return true;
}
