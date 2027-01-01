// Plays an Annex B H.264 or .hevc file (with access unit delimiters), or .av1 (OBUs with temporal delimiters), through bv_view_* and prints timings.
//   viewtest FILE WIDTH HEIGHT [fps] [loops] [hold_ms] [all_keys]
// WIDTH and HEIGHT are what the frame header claims, so a wrong size here plays a lying host.
// all_keys marks every picture as a keyframe, which makes the view start again after each refusal.
#include "../common.h"
#include "../../common/av1_size.h"
#include <stdlib.h>
#include <psapi.h>

struct Args { uint64_t view; uint8_t *d; size_t n; uint32_t w, h, fps, loops, keys; volatile LONG done; uint32_t sent, errs; };
static uint64_t dec[20000], pre[20000];
static int cmp(const void *a, const void *b) { uint64_t x = *(uint64_t *)a, y = *(uint64_t *)b; return x < y ? -1 : x > y; }

static bool hevc, av1;
static size_t next_au(const uint8_t *d, size_t n, size_t i) { // position of the next delimiter after i
  if (av1) {
    const uint8_t *q; size_t len, at = i;
    while (at < n) { size_t from = at; int type = bv_av1_unit(d, n, &at, &q, &len); if (type < 0) return n; if (type == 2 && from != i) return from; }
    return n;
  }
  for (i += 4; i + 4 < n; i++) if (!d[i] && !d[i + 1] && !d[i + 2] && d[i + 3] == 1 && (hevc ? (d[i + 4] >> 1 & 63) == 35 : (d[i + 4] & 31) == 9)) return i;
  return n;
}

static DWORD WINAPI feed(void *p) {
  auto *a = (Args *)p;
  uint64_t start = bvw_now_ns(), id = 0;
  for (uint32_t l = 0; l < a->loops; l++)
    for (size_t i = 0; i < a->n;) {
      size_t e = next_au(a->d, a->n, i);
      bv_frame f = {};
      f.id = ++id; f.width = a->w; f.height = a->h; f.codec = av1 ? BV_CODEC_AV1 : hevc ? BV_CODEC_HEVC : BV_CODEC_H264; f.flags = i == 0 || a->keys ? BV_FRAME_KEY : 0;
      uint64_t due = start + id * 1000000000ull / a->fps, now = bvw_now_ns();
      if (due > now) Sleep((DWORD)((due - now) / 1000000));
      int32_t r = bv_view_submit(a->view, &f, a->d + i, e - i);
      if (r < 0) { uint8_t m[256]; int k = bv_last_error(m, 256); if (a->errs++ < 5) printf("submit %llu -> %d %.*s\n", (unsigned long long)id, r, k, m); }
      bv_view_stats s;
      bv_view_get_stats(a->view, &s);
      static uint64_t seen; // drawing runs on its own thread, so this is often the picture before
      if (s.last_id != seen && a->sent < 20000) { seen = s.last_id; dec[a->sent] = s.decode_ns; pre[a->sent] = s.present_ns; a->sent++; }
      i = e;
    }
  bv_view_stats s;
  bv_view_get_stats(a->view, &s);
  printf("sent %llu shown %u errors %u hardware %u last %llu\n", (unsigned long long)id, a->sent, a->errs, s.hardware, (unsigned long long)s.last_id);
  if (a->sent > 10) {
    uint32_t n = a->sent;
    printf("first ms: submit-to-present %.2f\n", pre[0] / 1e6);
    qsort(dec, n, 8, cmp); qsort(pre, n, 8, cmp);
    printf("decode ms   p50 %.2f p95 %.2f max %.2f\n", dec[n / 2] / 1e6, dec[n * 95 / 100] / 1e6, dec[n - 1] / 1e6);
    printf("to present  p50 %.2f p95 %.2f max %.2f\n", pre[n / 2] / 1e6, pre[n * 95 / 100] / 1e6, pre[n - 1] / 1e6);
  }
  fflush(stdout);
  InterlockedExchange(&a->done, 1);
  return 0;
}

int main(int c, char **v) {
  if (c < 4) return 2;
  FILE *f = fopen(v[1], "rb");
  if (!f) { printf("no file\n"); return 1; }
  static Args a = {};
  hevc = strstr(v[1], ".hevc"); av1 = strstr(v[1], ".av1");
  a.d = (uint8_t *)malloc(64 << 20);
  a.n = fread(a.d, 1, 64 << 20, f);
  a.w = atoi(v[2]); a.h = atoi(v[3]); a.fps = c > 4 ? atoi(v[4]) : 60; a.loops = c > 5 ? atoi(v[5]) : 1;
  a.keys = c > 7 ? atoi(v[7]) : 0;
  uint32_t hold = c > 6 ? atoi(v[6]) : 0;
  printf("codecs %d while AV1 is off\n", bv_view_codecs());
  bv_view_allow_av1(1);
  printf("codecs %d\n", bv_view_codecs());
  bv_view_config cfg = {};
  cfg.flags = BV_VIEW_GRAB_KEYS;
  uint64_t t0 = bvw_now_ns();
  int32_t r = bv_view_open(&cfg, (const uint8_t *)"View test", 9, &a.view);
  if (r < 0) { uint8_t m[256]; int k = bv_last_error(m, 256); printf("open %d %.*s\n", r, k, m); return 1; }
  printf("open ms %.1f\n", (bvw_now_ns() - t0) / 1e6);
  // The viewer asks this on every pass of its loop, so it must be quick and never change by itself.
  int32_t mask = bv_view_codecs(), changed = 0;
  t0 = bvw_now_ns();
  for (int i = 0; i < 200; i++) changed += bv_view_codecs() != mask;
  printf("codecs now %d, asked 200 times: %.3f us each, changed %d\n", mask, (bvw_now_ns() - t0) / 2e5, changed);
  static uint8_t bar[240 * 40 * 4];
  for (int i = 0; i < 240 * 40; i++) { bar[i * 4] = bar[i * 4 + 1] = bar[i * 4 + 2] = 20; bar[i * 4 + 3] = 200; }
  bv_view_overlay(a.view, 40, 0, 240, 40, bar, sizeof bar);
  CloseHandle(CreateThread(nullptr, 0, feed, &a, 0, nullptr));
  uint64_t end = 0;
  for (;;) {
    bv_event e[32];
    int32_t n = bv_view_poll(a.view, 50, e, 32);
    for (int i = 0; i < n; i++) {
      if (e[i].type == BV_EV_INPUT) printf("input type %u code 0x%x x %d y %d value %d\n", e[i].input.type, e[i].input.code, e[i].input.x, e[i].input.y, e[i].input.value);
      else printf("event %u %d %d %d\n", e[i].type, e[i].a, e[i].b, e[i].c);
      if (e[i].type == BV_EV_CLOSE) return 0;
    }
    fflush(stdout);
    if (a.done && !end) end = GetTickCount64() + hold;
    if (end && GetTickCount64() >= end) break;
  }
  FILETIME x, y, k, us;
  GetProcessTimes(GetCurrentProcess(), &x, &y, &k, &us);
  printf("cpu ms kernel %.0f user %.0f\n", (k.dwLowDateTime + k.dwHighDateTime * 4294967296.0) / 1e4, (us.dwLowDateTime + us.dwHighDateTime * 4294967296.0) / 1e4);
  PROCESS_MEMORY_COUNTERS mem = {sizeof mem};
  K32GetProcessMemoryInfo(GetCurrentProcess(), &mem, sizeof mem);
  printf("peak memory MB %.0f\n", mem.PeakPagefileUsage / 1048576.0);
  printf("close %d\n", bv_view_close(a.view));
  return 0;
}
