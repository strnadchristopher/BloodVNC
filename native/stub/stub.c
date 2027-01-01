/* Fake platform for tests. Frames are a pattern derived from their id, which the viewer checks. */
#include "bloodvnc.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#define FRAME_BYTES 24000
static _Atomic uint64_t made, shown, bad, keys, rel_x, no_pos, releases;
static _Atomic int captured;
static _Atomic int started;
static _Atomic uint32_t limit;
static uint64_t now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec; }
static void nap(uint32_t ms) { struct timespec t = { ms / 1000, (long)(ms % 1000) * 1000000 }; nanosleep(&t, 0); }
/* A test can slow the viewer (BV_STUB_DECODE_MS) or speed up the host (BV_STUB_GAP_MS). */
static uint32_t knob(const char *name, uint32_t normal) { const char *v = getenv(name); return v ? (uint32_t)strtoul(v, 0, 10) : normal; }
static int32_t text(const char *s, uint8_t *b, size_t cap) { size_t n = strlen(s); if (n > cap) return BV_E_SPACE; memcpy(b, s, n); return (int32_t)n; }
int32_t bv_abi_version(void) { return BV_ABI_VERSION; }
int32_t bv_last_error(uint8_t *b, size_t cap) { return text("stub", b, cap); }
int32_t bv_host_open(void) { return 0; }
void bv_host_close(void) { fprintf(stderr, "stub host: keys %llu\n", (unsigned long long)keys); }
int32_t bv_host_sessions(uint8_t *b, size_t cap) {
  const char *gone = getenv("BV_STUB_GONE"); /* the desktop has ended once this file exists */
  FILE *f = gone ? fopen(gone, "r") : 0;
  if (f) { fclose(f); return BV_E_GONE; }
  return text("{\"backend\":\"stub\",\"state\":\"ready\",\"monitors\":[{\"id\":0,\"name\":\"STUB-1\",\"x\":0,\"y\":0,\"width\":640,\"height\":360,\"scale\":1.0,\"transform\":0,\"refresh\":60,\"primary\":true}],\"workspaces\":[]}", b, cap);
}
int32_t bv_host_sessions_wait(uint32_t ms) { nap(ms); return 0; }
static uint32_t codec; /* the newest one both ends know */
static _Atomic uint64_t good = UINT64_MAX; /* set by recover, taken by the next frame */
int32_t bv_host_stream_start(const bv_stream_config *c, uint64_t *s) {
  fprintf(stderr, "stub host: codecs %u\n", (unsigned)c->codecs);
  uint32_t both = c->codecs & knob("BV_STUB_ENCODES", BV_CODEC_H264);
  if (!both) return BV_E_UNSUPPORTED;
  /* BV_STUB_FORCES plays a host that sends a format nobody asked for. */
  uint32_t forced = knob("BV_STUB_FORCES", 0);
  codec = forced ? forced : both & BV_CODEC_AV1 ? BV_CODEC_AV1 : both & BV_CODEC_HEVC ? BV_CODEC_HEVC : BV_CODEC_H264;
  made = 0; atomic_store(&good, UINT64_MAX); *s = 1; started = 1; return 0; }
int32_t bv_host_stream_next(uint64_t s, uint32_t ms, bv_frame *f, uint8_t *b, size_t cap) {
  if (!started) return BV_E_GONE;
  /* BV_STUB_BYTES sets the size of a picture. A rate limit shrinks it, as an encoder would at 60 fps. */
  size_t size = knob("BV_STUB_BYTES", FRAME_BYTES), most = (size_t)limit * 1000 / 8 / 60;
  if (most && size > most) size = most;
  if (cap < size) return BV_E_SPACE;
  uint32_t gap = knob("BV_STUB_GAP_MS", 16);
  nap(ms < gap ? ms : gap);
  memset(f, 0, sizeof *f);
  f->id = ++made; f->capture_ns = now(); f->width = 640; f->height = 360; f->codec = codec;
  uint64_t again = atomic_exchange(&good, UINT64_MAX);
  if (f->id == 1 || again == 0) f->flags = BV_FRAME_KEY;
  else f->ref_id_lo = (uint32_t)(again != UINT64_MAX ? again : f->id - 1);
  memset(b, (int)(f->id & 255), size);
  return (int32_t)size;
}
int32_t bv_host_stream_recover(uint64_t s, uint64_t id) { atomic_store(&good, id); return 0; }
int32_t bv_host_stream_tune(uint64_t s, uint32_t k, uint32_t f) { if (k) limit = k == UINT32_MAX ? 0 : k; fprintf(stderr, "stub host: rate %u\n", (unsigned)limit); return 0; }
int32_t bv_host_stream_stop(uint64_t s) { started = 0; fprintf(stderr, "stub host: stopped, keys %llu\n", (unsigned long long)keys); return 0; }
int32_t bv_host_cursor(uint64_t s, uint32_t ms, uint64_t known, bv_cursor *c, uint8_t *b, size_t cap) {
  nap(ms < 20 ? ms : 20); memset(c, 0, sizeof *c); c->serial = 5; c->visible = 1; c->width = c->height = 2; c->x = 100;
  if (known == 5) return 1;
  memset(b, 255, 16); return 16;
}
int32_t bv_host_input(uint64_t s, const bv_input *e, size_t n) {
  for (size_t i = 0; i < n; i++) {
    if (e[i].type == BV_IN_KEY && e[i].code == 4) keys++;
    if (e[i].type == BV_IN_REL_MOVE) rel_x += (uint64_t)(e[i].x >> 16);
    if (e[i].type == BV_IN_BUTTON && e[i].flags & BV_IN_NO_POS) no_pos++;
    if (e[i].type == BV_IN_RELEASE_ALL) fprintf(stderr, "stub host: release %llu rel %llu nopos %llu\n", (unsigned long long)++releases, (unsigned long long)rel_x, (unsigned long long)no_pos);
  }
  return 0;
}
/* BV_STUB_RELATIVE=0 plays a screen that can't, such as a login screen. */
int32_t bv_host_features(uint64_t s) { return knob("BV_STUB_RELATIVE", 1) ? BV_FEATURE_RELATIVE : 0; }
int32_t bv_host_presence(const uint8_t *w, size_t n) { return getenv("BV_STUB_SIGN") ? BV_E_UNSUPPORTED : 0; }
int32_t bv_clipboard_next(uint32_t ms, uint8_t *b, size_t cap) { nap(ms); return 0; }
int32_t bv_clipboard_set(const uint8_t *t, size_t n) { return 0; }
/* BV_STUB_AV1_BREAKS=N: from picture N on, this viewer can't decode AV1 any more. */
static _Atomic int av1_broke, av1_allowed;
void bv_view_allow_av1(int32_t on) { av1_allowed = on == 1; }
int32_t bv_view_codecs(void) { uint32_t m = knob("BV_STUB_DECODES", BV_CODEC_H264); return (int32_t)(av1_broke || !av1_allowed ? m & ~(uint32_t)BV_CODEC_AV1 : m); }
int32_t bv_view_open(const bv_view_config *c, const uint8_t *t, size_t n, uint64_t *v) { *v = 9; return 0; }
int32_t bv_view_submit(uint64_t v, const bv_frame *f, const uint8_t *d, size_t n) {
  nap(knob("BV_STUB_DECODE_MS", 0));
  if (f->codec == BV_CODEC_AV1) { static _Atomic int told; if (!atomic_exchange(&told, 1)) fprintf(stderr, "stub view: AV1 picture\n"); }
  if (f->codec == BV_CODEC_AV1 && f->id >= knob("BV_STUB_AV1_BREAKS", UINT32_MAX)) { av1_broke = 1; return BV_E_AGAIN; }
  if (!(f->codec & (uint32_t)bv_view_codecs())) { bad++; return BV_E_UNSUPPORTED; }
  /* Size alone says nothing: a rate limit makes pictures smaller. Both ends carry the id. */
  if (d[0] != (f->id & 255) || d[n - 1] != (f->id & 255)) bad++;
  shown = f->id; return 0;
}
/* Sends one key per poll, and closes after BV_STUB_FRAMES frames. */
int32_t bv_view_poll(uint64_t v, uint32_t ms, bv_event *e, size_t max) {
  const char *want = getenv("BV_STUB_FRAMES");
  nap(ms < 10 ? ms : 10); memset(e, 0, sizeof *e);
  if (shown >= (want ? strtoull(want, 0, 10) : 60)) { e->type = BV_EV_CLOSE; return 1; }
  /* BV_STUB_EVENTS=FILE plays window events: "TYPE a b c", or "0 MS" to wait. */
  static FILE *script; static uint64_t resume; int t, a = 0, b = 0, c = 0; char line[128];
  if (!script && getenv("BV_STUB_EVENTS")) script = fopen(getenv("BV_STUB_EVENTS"), "r");
  if (script) {
    static int was; if (captured != was) { was = captured; e->type = BV_EV_CAPTURE; e->a = was; e->b = 4; fprintf(stderr, "stub view: capture %d\n", was); return 1; }
    if (now() < resume || !fgets(line, sizeof line, script) || sscanf(line, "%d %d %d %d", &t, &a, &b, &c) < 1) return 0;
    if (!t) { resume = now() + (uint64_t)a * 1000000; return 0; }
    fprintf(stderr, "stub view: event %d %d %d %d\n", t, a, b, c);
    if (t == BV_EV_CAPTURE) captured = was = a;
    e->type = (uint32_t)t; e->a = a; e->b = b; e->c = c;
    if (t == BV_EV_INPUT) { e->input.type = BV_IN_KEY; e->input.code = (uint32_t)a; e->input.value = b; }
    return 1;
  }
  /* BV_STUB_CAPTURE=N: ask for capture until it starts, then send N moves of one count and N clicks, then only keys. */
  uint32_t moves = knob("BV_STUB_CAPTURE", 0);
  static uint32_t sent; static int told;
  if (moves && max >= 4) {
    if (captured != told) { told = captured; fprintf(stderr, "stub view: capture %d\n", told); e->type = BV_EV_CAPTURE; e->a = told; e->b = told ? 0 : 4; return 1; }
    if (!captured && !sent) { e->type = BV_EV_HOTKEY; e->a = 4; return 1; }
    if (captured && sent < moves) {
      sent++; memset(e, 0, 4 * sizeof *e);
      for (int i = 0; i < 4; i++) e[i].type = BV_EV_INPUT;
      e[0].input.type = e[1].input.type = BV_IN_REL_MOVE; e[0].input.x = 3 << 16; e[1].input.x = -(2 << 16);
      e[2].input.type = e[3].input.type = BV_IN_BUTTON; e[2].input.code = e[3].input.code = 1; e[2].input.value = 1; e[2].input.flags = BV_IN_NO_POS;
      return 4;
    }
  }
  e->type = BV_EV_INPUT; e->input.type = BV_IN_KEY; e->input.code = 4; e->input.value = 1; return 1;
}
int32_t bv_view_set(uint64_t v, uint32_t f) { captured = (f & BV_VIEW_CAPTURE) != 0; return 0; }
int32_t bv_view_title(uint64_t v, const uint8_t *t, size_t n) { return 0; }
int32_t bv_view_cursor(uint64_t v, const bv_cursor *c, const uint8_t *b, size_t n) { return 0; }
/* BV_STUB_OVERLAY=DIR saves every overlay as DIR/NN.pam. */
static int32_t pam(const char *path, uint32_t w, uint32_t h, const uint8_t *b, size_t n) {
  FILE *f = w ? fopen(path, "wb") : 0; if (!f) return 0;
  if (n < (size_t)w * h * 4) { fclose(f); return BV_E_INVALID; }
  fprintf(f, "P7\nWIDTH %u\nHEIGHT %u\nDEPTH 4\nMAXVAL 255\nTUPLTYPE RGB_ALPHA\nENDHDR\n", w, h);
  for (size_t i = 0; i < (size_t)w * h; i++) { const uint8_t *q = b + i * 4; uint8_t o[4] = {0, 0, 0, q[3]}; for (int j = 0; j < 3 && q[3]; j++) o[j] = (uint8_t)(q[2 - j] * 255 / q[3]); fwrite(o, 1, 4, f); }
  fclose(f); return 0;
}
int32_t bv_view_overlay(uint64_t v, int32_t x, int32_t y, uint32_t w, uint32_t h, const uint8_t *b, size_t n) {
  static int k; const char *d = getenv("BV_STUB_OVERLAY"); char p[512];
  if (!d) return 0;
  fprintf(stderr, "stub view: overlay %d: %ux%u at %d,%d\n", ++k, w, h, x, y);
  snprintf(p, sizeof p, "%s/%02d.pam", d, k); return pam(p, w, h, b, n);
}
/* BV_STUB_SIGN=FILE plays a desktop without a sign of its own, and keeps the picture it was given. */
int32_t bv_host_sign(uint32_t w, uint32_t h, const uint8_t *b, size_t n) {
  const char *d = getenv("BV_STUB_SIGN"); if (!d) return -1;
  fprintf(stderr, "stub host: sign %ux%u\n", w, h); return pam(d, w, h, b, n);
}
int32_t bv_view_get_stats(uint64_t v, bv_view_stats *o) { memset(o, 0, sizeof *o); o->last_id = shown; o->dropped = bad; o->presented_at_ns = now(); return 0; }
int32_t bv_view_close(uint64_t v) { fprintf(stderr, "stub view: shown %llu bad %llu\n", (unsigned long long)shown, (unsigned long long)bad); return 0; }
/* A tray only when BV_STUB_TRAY names a file: the menu is written there, and a test clicks by writing an id to FILE.click. */
int32_t bv_shell_tray_open(const uint8_t *t, size_t n) { return getenv("BV_STUB_TRAY") ? 0 : BV_E_UNSUPPORTED; }
int32_t bv_shell_tray_set(const uint8_t *j, size_t n) { FILE *f = fopen(getenv("BV_STUB_TRAY"), "w"); if (!f) return BV_E_FAIL; fwrite(j, 1, n, f); fclose(f); return 0; }
int32_t bv_shell_tray_poll(uint32_t ms) {
  char p[512]; int id = 0; nap(ms); snprintf(p, sizeof p, "%s.click", getenv("BV_STUB_TRAY"));
  FILE *f = fopen(p, "r"); if (!f) return 0;
  if (fscanf(f, "%d", &id) != 1) id = 0;
  fclose(f); if (id) remove(p);
  return id;
}
int32_t bv_shell_tray_close(void) { return 0; }
int32_t bv_shell_autostart(int32_t a) { return BV_E_UNSUPPORTED; }
int32_t bv_shell_service(int32_t a) { return 0; }
int32_t bv_shell_data_dir(uint8_t *b, size_t cap) { const char *d = getenv("BLOODVNC_DATA"); return d ? text(d, b, cap) : BV_E_FAIL; }
