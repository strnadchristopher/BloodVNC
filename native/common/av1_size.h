/* Reads the picture size from AV1 video before a decoder sees it. C and C++, no allocation, never reads past the end.
 *
 * The video comes from another computer, so it doesn't get to choose how much memory a picture takes. AV1 can change
 * the size in many places: the sequence header, any frame header, superres, the render size and extra layers. Our
 * hosts use none of those tricks, so instead of following them this refuses every one. What is left is a stream with
 * one layer, 8-bit 4:2:0, exactly one shown picture per packet, all of the announced size. */
#ifndef BV_AV1_SIZE_H_
#define BV_AV1_SIZE_H_
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* What later frame headers need from the sequence header. Zero it to start, and whenever the decoder starts over. */
typedef struct {
  bool have;
  uint32_t w, h;                  /* coded size */
  int id_bits, delta_bits;        /* 0 without frame ids */
  int tools, integer_mv, order;   /* tools, integer_mv: 0, 1, or 2 when each frame says; order: bits in an order hint */
  uint8_t level, tier, siting;    /* for the description macOS wants */
  bool keyed;                     /* a key frame has come in since this sequence header */
  uint8_t raw[64]; size_t raw_n;  /* the header itself, to tell a repeat from a change */
} bv_av1;

enum { BV_AV1_BAD = -1, BV_AV1_NEED_KEY = 0, BV_AV1_OK = 1 };

typedef struct { const uint8_t *p; size_t bits, at; bool bad; } bv_av1_bits;

static inline uint32_t bv_av1_get(bv_av1_bits *b, int n) {
  uint32_t v = 0;
  for (; n > 0; n--, b->at++) {
    if (b->at >= b->bits) { b->bad = true; return 0; }
    v = v << 1 | (uint32_t)(b->p[b->at / 8] >> (7 - b->at % 8) & 1);
  }
  return v;
}

/* Encoders pad a picture to whole blocks of at most 64 pixels, and nothing more. */
static inline bool bv_av1_fits(uint32_t real, uint32_t said) {
  return said && said <= 16384 && real >= (said & ~1u) && real <= ((said + 63) & ~63u);
}

static inline bool bv_av1_sequence(const uint8_t *p, size_t n, bv_av1 *s) {
  bv_av1_bits b = { p, n * 8, 0, false };
  memset(s, 0, sizeof *s);
  if (n > sizeof s->raw) return false;
  if (n) memcpy(s->raw, p, n);
  s->raw_n = n;
  if (bv_av1_get(&b, 3)) return false;                /* main profile only */
  if (bv_av1_get(&b, 2)) return false;                /* still pictures */
  if (bv_av1_get(&b, 1)) {                            /* timing */
    bv_av1_get(&b, 32); bv_av1_get(&b, 32);
    if (bv_av1_get(&b, 1)) {
      int z = 0;
      while (!b.bad && !bv_av1_get(&b, 1)) if (++z > 31) return false;
      bv_av1_get(&b, z);
    }
    if (bv_av1_get(&b, 1)) return false;              /* a decoder model */
  }
  uint32_t delay = bv_av1_get(&b, 1);
  if (bv_av1_get(&b, 5) || bv_av1_get(&b, 12)) return false; /* more than one operating point, or layers */
  s->level = (uint8_t)bv_av1_get(&b, 5);
  if (s->level > 7) s->tier = (uint8_t)bv_av1_get(&b, 1);
  if (delay && bv_av1_get(&b, 1)) bv_av1_get(&b, 4);
  int wb = (int)bv_av1_get(&b, 4) + 1, hb = (int)bv_av1_get(&b, 4) + 1;
  s->w = bv_av1_get(&b, wb) + 1;
  s->h = bv_av1_get(&b, hb) + 1;
  if (bv_av1_get(&b, 1)) {
    s->delta_bits = (int)bv_av1_get(&b, 4) + 2;
    s->id_bits = s->delta_bits + (int)bv_av1_get(&b, 3) + 1;
    if (s->id_bits > 16) return false;
  }
  bv_av1_get(&b, 3 + 4);                              /* block size and prediction tools */
  uint32_t order = bv_av1_get(&b, 1);
  if (order) bv_av1_get(&b, 2);
  s->tools = bv_av1_get(&b, 1) ? 2 : (int)bv_av1_get(&b, 1);
  s->integer_mv = !s->tools || bv_av1_get(&b, 1) ? 2 : (int)bv_av1_get(&b, 1);
  if (order) s->order = (int)bv_av1_get(&b, 3) + 1;
  if (bv_av1_get(&b, 1)) return false;                /* superres */
  bv_av1_get(&b, 2);
  if (bv_av1_get(&b, 2)) return false;                /* more than 8 bits, or no colour */
  s->have = !b.bad;
  return s->have;
}

/* The start of a frame header, as far as the render size. */
static inline bool bv_av1_frame(const uint8_t *p, size_t n, const bv_av1 *s, uint32_t w, uint32_t h) {
  bv_av1_bits b = { p, n * 8, 0, false };
  if (bv_av1_get(&b, 1)) return false;                /* shows an old picture again */
  uint32_t type = bv_av1_get(&b, 2);                  /* 0 key, 1 inter, 2 intra only, 3 switch */
  if (type == 3 || !bv_av1_get(&b, 1)) return false;  /* a hidden picture would only add delay */
  bool key = type == 0, intra = type != 1, resilient = key || bv_av1_get(&b, 1);
  bv_av1_get(&b, 1);
  uint32_t tools = s->tools == 2 ? bv_av1_get(&b, 1) : (uint32_t)s->tools;
  if (tools && s->integer_mv == 2) bv_av1_get(&b, 1);
  bv_av1_get(&b, s->id_bits);
  if (bv_av1_get(&b, 1)) return false;                /* a size of its own */
  bv_av1_get(&b, s->order);
  if (!intra && !resilient) bv_av1_get(&b, 3);
  uint32_t refresh = key ? 255 : bv_av1_get(&b, 8);
  if ((!intra || refresh != 255) && resilient && s->order) for (int i = 0; i < 8; i++) bv_av1_get(&b, s->order);
  if (!intra) {
    uint32_t brief = s->order ? bv_av1_get(&b, 1) : 0;
    if (brief) bv_av1_get(&b, 6);
    for (int i = 0; i < 7; i++) {
      if (!brief) bv_av1_get(&b, 3);
      bv_av1_get(&b, s->id_bits ? s->delta_bits : 0);
    }
  }
  if (bv_av1_get(&b, 1)) {                            /* the visible part, where the encoder had to pad */
    uint32_t rw = bv_av1_get(&b, 16) + 1, rh = bv_av1_get(&b, 16) + 1;
    if (rw > s->w || rh > s->h || !bv_av1_fits(rw, w) || !bv_av1_fits(rh, h)) return false;
  }
  return !b.bad;
}

/* Steps to the next unit of a packet: its type, or -1 when it is malformed or has layers. *at must be below len. */
static inline int bv_av1_unit(const uint8_t *p, size_t len, size_t *at, const uint8_t **q, size_t *size) {
  uint8_t head = p[(*at)++];
  /* Forbidden bit, an extension (layers), no length, reserved bit. */
  if ((head & 0x80) || (head & 4) || !(head & 2) || (head & 1)) return -1;
  uint64_t n = 0;
  for (int i = 0;; i++) {
    if (i == 8 || *at >= len) return -1;
    uint8_t c = p[(*at)++];
    n |= (uint64_t)(c & 127) << (i * 7);
    if (!(c & 128)) break;
  }
  if (n > len - *at) return -1;
  *q = p + *at; *size = (size_t)n; *at += (size_t)n;
  return head >> 3 & 15;
}

/* Decoders keep a record of every unit, even an empty one, so a packet can't bring millions of them. */
enum { BV_AV1_UNITS = 512 };

/* Checks one packet against the announced size. Only a key frame gets in at the start, after BV_AV1_BAD, and after a
 * sequence header that differs from the last one: any other picture would need pictures the decoder doesn't have. */
static inline int bv_av1_check(bv_av1 *s, const uint8_t *p, size_t len, uint32_t w, uint32_t h) {
  size_t at = 0;
  int shown = 0, units = 0;
  bool seq = false;
  while (at < len) {
    const uint8_t *q = NULL;
    size_t size = 0;
    if (++units > BV_AV1_UNITS) goto bad;
    int type = bv_av1_unit(p, len, &at, &q, &size);
    switch (type) {
    case 1:                                           /* sequence header; a repeat must be the same one */
      if (shown) goto bad;
      if (!s->have || s->raw_n != size || memcmp(s->raw, q, size)) {
        if (seq || !bv_av1_sequence(q, size, s)) goto bad;
      }
      if (!bv_av1_fits(s->w, w) || !bv_av1_fits(s->h, h)) goto bad;
      seq = true;
      break;
    case 3: case 6:                                   /* frame header, frame */
      if (s->have && size && !(q[0] & 0xe0)) s->keyed = true; /* not a repeat, and of type key */
      if (!s->keyed) { memset(s, 0, sizeof *s); return BV_AV1_NEED_KEY; } /* the decoder won't see this header either */
      if (shown++ || !bv_av1_fits(s->w, w) || !bv_av1_fits(s->h, h) || !bv_av1_frame(q, size, s, w, h)) goto bad;
      break;
    case 4: if (!shown) goto bad; break;              /* tiles */
    case 2: case 5: case 15: break;                   /* delimiter, metadata, padding */
    default: goto bad;                                /* repeated headers, tile lists, unknown */
    }
  }
  if (shown == 1) return BV_AV1_OK;
bad:
  memset(s, 0, sizeof *s);
  return BV_AV1_BAD;
}
#endif
