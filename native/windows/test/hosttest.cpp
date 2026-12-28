// Captures this desktop through bv_host_* and prints timings. Test machines only: it can move the pointer.
//   hosttest SECONDS [OUT.h264] [input]
#include "../common.h"
#include <stdlib.h>

static uint64_t enc[20000], age[20000];
static int cmp(const void *a, const void *b) { uint64_t x = *(uint64_t *)a, y = *(uint64_t *)b; return x < y ? -1 : x > y; }
static void err(const char *what, int32_t r) { uint8_t m[256]; int k = bv_last_error(m, 256); printf("%s -> %d %.*s\n", what, r, k > 0 ? k : 0, m); }
static double cpu_ms() {
  FILETIME x, y, k, u;
  GetProcessTimes(GetCurrentProcess(), &x, &y, &k, &u);
  return (k.dwLowDateTime + k.dwHighDateTime * 4294967296.0 + u.dwLowDateTime + u.dwHighDateTime * 4294967296.0) / 1e4;
}

int main(int c, char **v) {
  int secs = c > 1 ? atoi(v[1]) : 5;
  FILE *out = c > 2 && strcmp(v[2], "-") ? fopen(v[2], "wb") : nullptr;
  int32_t r = bv_host_open();
  if (r < 0) { err("open", r); return 1; }
  static uint8_t js[8192];
  r = bv_host_sessions(js, sizeof js);
  printf("sessions %.*s\n", r > 0 ? r : 0, js);
  r = bv_host_presence((const uint8_t *)"Test laptop", 11);
  if (r < 0) err("presence", r);
  bv_stream_config cfg = {};
  cfg.codecs = BV_CODEC_H264;
  uint64_t s = 0;
  r = bv_host_stream_start(&cfg, &s);
  if (r < 0) { err("start", r); return 1; }

  if (c > 3 && !strcmp(v[3], "input")) { // every corner and the middle must land on the exact pixel
    int W = GetSystemMetrics(SM_CXSCREEN), H = GetSystemMetrics(SM_CYSCREEN), bad = 0;
    int pts[5][2] = {{0, 0}, {W - 1, 0}, {0, H - 1}, {W - 1, H - 1}, {W / 2, H / 2}};
    for (auto &p : pts) {
      bv_input e = {BV_IN_MOVE, 0, (int32_t)((int64_t)p[0] * 65535 / (W - 1)), (int32_t)((int64_t)p[1] * 65535 / (H - 1)), 0, 0};
      r = bv_host_input(s, &e, 1);
      if (r < 0) err("input", r);
      Sleep(50);
      POINT q = {-1, -1};
      GetCursorPos(&q);
      bool ok = abs(q.x - p[0]) <= 1 && abs(q.y - p[1]) <= 1;
      bad += !ok;
      printf("move want %d,%d got %ld,%ld %s\n", p[0], p[1], q.x, q.y, ok ? "ok" : "BAD");
    }
    printf("input %s\n", bad ? "FAIL" : "PASS");
  }

  static uint8_t buf[8 << 20];
  uint32_t n = 0, keys = 0;
  uint64_t bytes = 0, end = GetTickCount64() + (uint64_t)secs * 1000;
  double c0 = cpu_ms();
  bv_frame f = {};
  while (GetTickCount64() < end) {
    r = bv_host_stream_next(s, 250, &f, buf, sizeof buf);
    if (r < 0) { err("next", r); if (r != BV_E_AGAIN) break; continue; }
    if (!r) continue;
    if (n < 20000) { enc[n] = f.encode_ns; age[n] = bvw_now_ns() - f.capture_ns; n++; }
    keys += f.flags & BV_FRAME_KEY;
    bytes += (uint64_t)r;
    if (out) fwrite(buf, 1, (size_t)r, out);
  }
  printf("frames %u keys %u bytes %llu size %ux%u\n", n, keys, (unsigned long long)bytes, f.width, f.height);
  printf("cpu ms over %d s: %.0f\n", secs, cpu_ms() - c0);
  if (n) {
    qsort(enc, n, 8, cmp); qsort(age, n, 8, cmp);
    printf("encode ms   p50 %.2f p95 %.2f max %.2f\n", enc[n / 2] / 1e6, enc[n * 95 / 100] / 1e6, enc[n - 1] / 1e6);
    printf("capture-to-bytes ms p50 %.2f p95 %.2f max %.2f\n", age[n / 2] / 1e6, age[n * 95 / 100] / 1e6, age[n - 1] / 1e6);
  }
  if (out) fclose(out);
  printf("stop %d\n", bv_host_stream_stop(s));
  bv_host_close();
  return 0;
}
