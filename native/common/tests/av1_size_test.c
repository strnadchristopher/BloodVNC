/* Tests av1_size.h with streams built bit by bit, so every lie about the size can be told on purpose.
 *   cc -fsanitize=address,undefined native/common/tests/av1_size_test.c && ./a.out [real.obu W H] */
#include "../av1_size.h"
#include "../av1_probe.h"
#include <stdio.h>
#include <stdlib.h>

typedef struct { uint8_t d[512]; size_t bits; } W;
static void put(W *w, uint32_t v, int n) { while (n--) { if (v >> n & 1) w->d[w->bits / 8] |= (uint8_t)(128 >> w->bits % 8); w->bits++; } }

/* Zero is the honest choice for everything but the sizes. */
typedef struct { uint32_t w, h; int superres, layers, points, ids, order, deep, mono, profile, still, timing; } Seq;
typedef struct { int type, hidden, again, own_size, rw, rh, resilient, brief; } Frm;

static W seq_bits(Seq s) {
  W w = { 0 };
  put(&w, (uint32_t)s.profile, 3); put(&w, (uint32_t)s.still, 1); put(&w, 0, 1);
  put(&w, (uint32_t)s.timing, 1);
  if (s.timing) { put(&w, 1, 32); put(&w, 60, 32); put(&w, 1, 1); put(&w, 2, 3); put(&w, 0, 1); }
  put(&w, 0, 1); put(&w, (uint32_t)s.points, 5);
  for (int i = 0; i <= s.points; i++) { put(&w, s.layers ? 0x301 : 0, 12); put(&w, 8, 5); put(&w, 0, 1); }
  put(&w, 15, 4); put(&w, 15, 4); put(&w, s.w - 1, 16); put(&w, s.h - 1, 16);
  put(&w, (uint32_t)s.ids, 1); if (s.ids) { put(&w, 5, 4); put(&w, 2, 3); }
  put(&w, 0, 7); put(&w, (uint32_t)s.order, 1); if (s.order) put(&w, 0, 2);
  put(&w, 1, 1); put(&w, 1, 1); if (s.order) put(&w, 6, 3);
  put(&w, (uint32_t)s.superres, 1); put(&w, 0, 2); put(&w, (uint32_t)s.deep, 1); put(&w, (uint32_t)s.mono, 1); put(&w, 0, 6); put(&w, 1, 1);
  return w;
}
static W frame_bits(Seq s, Frm f) {
  W w = { 0 }; int intra = f.type != 1, key = f.type == 0;
  put(&w, (uint32_t)f.again, 1); if (f.again) { put(&w, 0, 3); return w; }
  put(&w, (uint32_t)f.type, 2); put(&w, !f.hidden, 1); if (f.hidden) put(&w, 1, 1);
  if (!key || f.hidden) put(&w, (uint32_t)f.resilient, 1);
  put(&w, 0, 1); put(&w, 0, 1); if (s.ids) put(&w, 3, 10);
  put(&w, (uint32_t)f.own_size, 1); if (s.order) put(&w, 5, 7);
  if (!intra && !f.resilient) put(&w, 0, 3);
  if (!key) { put(&w, 1, 8); if (f.resilient && s.order) for (int i = 0; i < 8; i++) put(&w, 1, 7); }
  if (!intra) { if (s.order) { put(&w, (uint32_t)f.brief, 1); if (f.brief) put(&w, 9, 6); } for (int i = 0; i < 7; i++) { if (!f.brief) put(&w, 0, 3); if (s.ids) put(&w, 0, 7); } }
  if (f.own_size) { put(&w, 9999, 16); put(&w, 9999, 16); }
  put(&w, f.rw > 0, 1); if (f.rw) { put(&w, (uint32_t)f.rw - 1, 16); put(&w, (uint32_t)f.rh - 1, 16); }
  put(&w, 0, 8); put(&w, 0x155, 32);
  return w;
}
static size_t obu(uint8_t *out, size_t at, int type, W w) {
  size_t n = (w.bits + 7) / 8;
  out[at++] = (uint8_t)(type << 3 | 2); if (n > 127) { out[at++] = (uint8_t)(n & 127) | 128; out[at++] = (uint8_t)(n >> 7); } else out[at++] = (uint8_t)n;
  memcpy(out + at, w.d, n); return at + n;
}
static size_t packet(uint8_t *o, Seq s, Frm f) { size_t n = obu(o, 0, 2, (W){ 0 }); n = obu(o, n, 1, seq_bits(s)); return obu(o, n, 6, frame_bits(s, f)); }

static int failed, ran;
static void want(const char *name, int got, int exp) { ran++; if (got != exp) { failed++; printf("FAIL  %s: %d, not %d\n", name, got, exp); } }
/* A copy of exactly the right length, so the sanitizer sees one byte too far. */
static int check(bv_av1 *st, const uint8_t *p, size_t n, uint32_t w, uint32_t h) {
  uint8_t *c = malloc(n ? n : 1); memcpy(c, p, n); int r = bv_av1_check(st, c, n, w, h); free(c); return r;
}
/* The lie, then an honest key frame and the picture after it. */
static void lie(const char *name, Seq s, Frm f) {
  uint8_t b[2048]; bv_av1 st = { 0 }; Seq ok = { .w = 1920, .h = 1080 };
  size_t n = packet(b, ok, (Frm){ 0 }); want(name, check(&st, b, n, 1920, 1080), BV_AV1_OK);
  n = packet(b, s, f); want(name, check(&st, b, n, 1920, 1080), BV_AV1_BAD);
  n = obu(b, 0, 6, frame_bits(ok, (Frm){ .type = 1 })); want("nothing but a key frame after a lie", check(&st, b, n, 1920, 1080), BV_AV1_NEED_KEY);
  n = packet(b, ok, (Frm){ 0 }); want("honest again", check(&st, b, n, 1920, 1080), BV_AV1_OK);
  n = obu(b, 0, 6, frame_bits(ok, (Frm){ .type = 1 })); want("and the next", check(&st, b, n, 1920, 1080), BV_AV1_OK);
}

int main(int c, char **v) {
  if (c == 4) { /* every packet of a real file must pass; a packet starts at a delimiter */
    static uint8_t d[64 << 20]; FILE *f = fopen(v[1], "rb"); if (!f) return 2;
    size_t n = fread(d, 1, sizeof d, f), i = 0; fclose(f); bv_av1 st = { 0 }; int k = 0, bad = 0;
    while (i < n) {
      size_t e = i;
      do { size_t q = e + 1, z = 0; int sh = 0; while (q < n) { z |= (size_t)(d[q] & 127) << sh; sh += 7; if (!(d[q++] & 128)) break; } e = q + z; } while (e < n && (d[e] >> 3 & 15) != 2);
      if (e > n) e = n;
      k++; bad += check(&st, d + i, e - i, (uint32_t)atoi(v[2]), (uint32_t)atoi(v[3])) != BV_AV1_OK; i = e;
    }
    printf("%s: %d packets, %d refused\n", v[1], k, bad); return bad || !k;
  }
  Seq ok = { .w = 1920, .h = 1080 }; uint8_t b[4096]; bv_av1 st = { 0 }; size_t n;
  want("the probe", check(&st, bv_av1_probe, sizeof bv_av1_probe, BV_AV1_PROBE_W, BV_AV1_PROBE_H), BV_AV1_OK);
  /* Everything an honest encoder may vary. */
  for (int m = 0; m < 64; m++) {
    Seq s = { .w = m & 1 ? 1920 : 1920, .h = m & 1 ? 1088 : 1080, .ids = m >> 1 & 1, .order = m >> 2 & 1, .timing = m >> 3 & 1 };
    Frm f = { .type = 1, .resilient = m >> 4 & 1, .brief = (m >> 5 & 1) && s.order };
    if (m & 1) { f.rw = 1920; f.rh = 1080; }
    memset(&st, 0, sizeof st); Frm k = { .rw = f.rw, .rh = f.rh };
    n = packet(b, s, k); want("honest key frame", check(&st, b, n, 1920, 1080), BV_AV1_OK);
    n = obu(b, 0, 6, frame_bits(s, f)); want("honest picture", check(&st, b, n, 1920, 1080), BV_AV1_OK);
    f.type = 2; n = obu(b, 0, 6, frame_bits(s, f)); want("honest intra picture", check(&st, b, n, 1920, 1080), BV_AV1_OK);
  }
  lie("sequence far too large", (Seq){ .w = 16384, .h = 16384 }, (Frm){ 0 });
  lie("sequence too wide", (Seq){ .w = 1985, .h = 1080 }, (Frm){ 0 });
  lie("sequence too small", (Seq){ .w = 640, .h = 360 }, (Frm){ 0 });
  lie("sides swapped", (Seq){ .w = 1080, .h = 1920 }, (Frm){ 0 });
  lie("superres", (Seq){ .w = 1920, .h = 1080, .superres = 1 }, (Frm){ 0 });
  lie("spatial layers", (Seq){ .w = 1920, .h = 1080, .layers = 1 }, (Frm){ 0 });
  lie("two operating points", (Seq){ .w = 1920, .h = 1080, .points = 1 }, (Frm){ 0 });
  lie("10 bits", (Seq){ .w = 1920, .h = 1080, .deep = 1 }, (Frm){ 0 });
  lie("no colour", (Seq){ .w = 1920, .h = 1080, .mono = 1 }, (Frm){ 0 });
  lie("another profile", (Seq){ .w = 1920, .h = 1080, .profile = 1 }, (Frm){ 0 });
  lie("still picture", (Seq){ .w = 1920, .h = 1080, .still = 1 }, (Frm){ 0 });
  lie("a frame with its own size", ok, (Frm){ .own_size = 1 });
  lie("render size too large", ok, (Frm){ .rw = 8000, .rh = 4000 });
  lie("render size too small", ok, (Frm){ .rw = 64, .rh = 64 });
  lie("hidden picture", ok, (Frm){ .hidden = 1 });
  lie("an old picture again", ok, (Frm){ .again = 1 });
  lie("switch frame", ok, (Frm){ .type = 3 });

  /* A later frame, not only the first, may lie. */
  memset(&st, 0, sizeof st); n = packet(b, ok, (Frm){ 0 }); check(&st, b, n, 1920, 1080);
  n = obu(b, 0, 6, frame_bits(ok, (Frm){ .type = 1, .own_size = 1 })); want("later frame with its own size", check(&st, b, n, 1920, 1080), BV_AV1_BAD);
  n = packet(b, ok, (Frm){ 0 }); check(&st, b, n, 1920, 1080);
  n = obu(b, 0, 6, frame_bits(ok, (Frm){ .type = 1 })); want("announced size changes without a key frame", check(&st, b, n, 640, 360), BV_AV1_BAD);

  /* More than one sequence header, and more than one picture. */
  Seq big = { .w = 8192, .h = 8192 };
  memset(&st, 0, sizeof st); n = obu(b, 0, 1, seq_bits(ok)); n = obu(b, n, 1, seq_bits(ok)); n = obu(b, n, 6, frame_bits(ok, (Frm){ 0 }));
  want("the same header twice", check(&st, b, n, 1920, 1080), BV_AV1_OK);
  n = obu(b, 0, 1, seq_bits(ok)); n = obu(b, n, 1, seq_bits(big)); n = obu(b, n, 6, frame_bits(ok, (Frm){ 0 }));
  want("honest header, then a lie", check(&st, b, n, 1920, 1080), BV_AV1_BAD);
  n = obu(b, 0, 1, seq_bits(big)); n = obu(b, n, 1, seq_bits(ok)); n = obu(b, n, 6, frame_bits(ok, (Frm){ 0 }));
  want("lie, then an honest header", check(&st, b, n, 1920, 1080), BV_AV1_BAD);
  n = packet(b, ok, (Frm){ 0 }); n = obu(b, n, 1, seq_bits(big)); want("a header after the picture", check(&st, b, n, 1920, 1080), BV_AV1_BAD);
  n = packet(b, ok, (Frm){ 0 }); n = obu(b, n, 6, frame_bits(ok, (Frm){ .type = 1 })); want("two pictures", check(&st, b, n, 1920, 1080), BV_AV1_BAD);
  n = obu(b, 0, 1, seq_bits(ok)); want("no picture", check(&st, b, n, 1920, 1080), BV_AV1_BAD);
  want("nothing", check(&st, b, 0, 1920, 1080), BV_AV1_BAD);

  /* A new or changed header needs a key frame with it; the same header again doesn't. */
  Seq other = { .w = 1920, .h = 1080, .order = 1 };
  for (int type = 1; type <= 2; type++) {
    memset(&st, 0, sizeof st); n = packet(b, ok, (Frm){ .type = type }); want("first header without a key frame", check(&st, b, n, 1920, 1080), BV_AV1_NEED_KEY);
    n = obu(b, 0, 6, frame_bits(ok, (Frm){ 0 })); want("a key frame whose header was refused", check(&st, b, n, 1920, 1080), BV_AV1_NEED_KEY);
    n = packet(b, ok, (Frm){ 0 }); want("header and key frame", check(&st, b, n, 1920, 1080), BV_AV1_OK);
    n = packet(b, ok, (Frm){ .type = type }); want("the same header without a key frame", check(&st, b, n, 1920, 1080), BV_AV1_OK);
    n = packet(b, other, (Frm){ .type = type }); want("changed header without a key frame", check(&st, b, n, 1920, 1080), BV_AV1_NEED_KEY);
    n = packet(b, other, (Frm){ 0 }); want("changed header with a key frame", check(&st, b, n, 1920, 1080), BV_AV1_OK);
  }

  /* Units without end. */
  for (int extra = 0; extra < 2; extra++) {
    n = 0; for (int i = 0; i < BV_AV1_UNITS - 3 + extra; i++) n = obu(b, n, 15, (W){ 0 });
    n += packet(b + n, ok, (Frm){ 0 }); memset(&st, 0, sizeof st);
    want("as many units as allowed, then one more", check(&st, b, n, 1920, 1080), extra ? BV_AV1_BAD : BV_AV1_OK);
  }

  /* Broken units. */
  for (int k = 0; k < 6; k++) {
    n = packet(b, ok, (Frm){ 0 });
    if (k == 5) b[3] = 127; else b[0] = (uint8_t[]){ b[0] | 0x80, b[0] | 4, b[0] & ~2, b[0] | 1, 8 << 3 | 2 }[k];
    want("broken unit", check(&st, b, n, 1920, 1080), BV_AV1_BAD);
  }
  memset(b, 0xff, 16); b[0] = 1 << 3 | 2; want("endless length", check(&st, b, 16, 1920, 1080), BV_AV1_BAD);
  /* Cut anywhere: never read too far. A cut leaves no complete picture until the header is whole. */
  size_t full = packet(b, ok, (Frm){ 0 });
  for (n = 0; n < full; n++) { memset(&st, 0, sizeof st); want("cut short", check(&st, b, n, 1920, 1080), BV_AV1_BAD); }
  /* Noise: whatever passes must have the announced size. */
  unsigned r = 1; long passed = 0;
  for (int i = 0; i < 2000000; i++) {
    uint8_t x[256]; Seq s = { .w = 1920, .h = 1080, .ids = i & 1, .order = i >> 1 & 1 };
    size_t m = packet(x, s, (Frm){ .type = 0 });
    for (int k = 0; k < 1 + i % 4; k++) { r = r * 1103515245u + 12345; x[(r >> 8) % m] ^= (uint8_t)(1 << (r >> 4 & 7)); }
    memset(&st, 0, sizeof st);
    if (bv_av1_check(&st, x, m, 1920, 1080) == BV_AV1_OK) { passed++; if (!bv_av1_fits(st.w, 1920) || !bv_av1_fits(st.h, 1080)) { failed++; break; } }
  }
  printf("av1 size: %d checks, %d failed, %ld of 2000000 damaged packets passed with the right size\n", ran, failed, passed);
  return failed != 0;
}
