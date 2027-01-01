/* Shows an encoded moving picture in a real window on an isolated display and reports timing.
 * usage: view_test W H FRAMES [hold-ms]. The caller checks pixels with a screenshot. */
#include "bloodvnc.h"
#include "bv_codec.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/resource.h>
#include <unistd.h>
static uint64_t now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000000ull + t.tv_nsec; }
static double cpu(void) { struct rusage u; getrusage(RUSAGE_SELF, &u); return (u.ru_utime.tv_sec + u.ru_stime.tv_sec) * 1e3 + (u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e3; }
static int cmp(const void *a, const void *b) { double d = *(double *)a - *(double *)b; return (d > 0) - (d < 0); }
static void events(uint64_t v, int ms) {
  bv_event e[32]; int n = bv_view_poll(v, ms, e, 32);
  for (int i = 0; i < n; i++) if (e[i].type == BV_EV_INPUT) printf("input %u code %u at %d,%d value %d\n", e[i].input.type, e[i].input.code, e[i].input.x, e[i].input.y, e[i].input.value);
    else printf("event %u: %d %d %d\n", e[i].type, e[i].a, e[i].b, e[i].c);
  fflush(stdout);
}
int main(int c, char **a) {
  int W = c > 1 ? atoi(a[1]) : 1280, H = c > 2 ? atoi(a[2]) : 720, N = c > 3 ? atoi(a[3]) : 120, hold = c > 4 ? atoi(a[4]) : 0, fail = 0; char err[200] = ""; uint64_t v;
  if (bv_view_codecs() & BV_CODEC_AV1) { puts("AV1 offered while it is off"); fail = 1; }
  bv_view_allow_av1(1);
  for (int codec = 0; codec < 3; codec++) {
    bvc_encoder *e = bvc_enc_open(&(bvc_enc_config){ .codec = codec, .width = W, .height = H, .fps = 60 }, err, sizeof err);
    if (!e) { printf("no encoder: %s\n", err); continue; }
    bv_view_config cfg = { .width = W, .height = H, .codec = 1u << codec };
    int r = bv_view_open(&cfg, (const uint8_t *)"BloodVNC test", 13, &v);
    if (r < 0) { r = bv_last_error((uint8_t *)err, sizeof err); printf("open: %.*s\n", r, err); return 1; }
    events(v, 200); events(v, 200);
    uint32_t *px = malloc(W * H * 4); double *t = calloc(N, sizeof *t), *d = calloc(N, sizeof *d), c0 = 0; bv_view_stats st = { 0 };
    for (int i = 0; i < N; i++) {
      for (int k = 0; k < W * H; k++) px[k] = 0x204060;
      for (int y = 100; y < 300; y++) for (int x = 0; x < 200; x++) px[y * W + (x + i * 8) % (W - 1)] = 0xff8040;
      bvc_packet p; if (bvc_enc_pixels(e, (uint8_t *)px, W * 4, W, H, NULL, 0, i, 0, &p)) { fail = 1; break; }
      bv_frame f = { .id = i + 1, .width = W, .height = H, .codec = cfg.codec, .flags = p.key };
      double q = cpu(); if ((r = bv_view_submit(v, &f, p.data, p.size)) < 0) { printf("submit %d: %d\n", i, r); fail = 1; }
      c0 += cpu() - q; bv_view_get_stats(v, &st); t[i] = st.present_ns / 1e6; d[i] = st.decode_ns / 1e6; events(v, 0); usleep(5000);
    }
    qsort(t, N, sizeof *t, cmp); qsort(d, N, sizeof *d, cmp);
    printf("%s hw %u last %lu/%d | submit to presented p50 %.2f p99 %.2f ms | decode p50 %.2f p99 %.2f ms | cpu %.2f ms/frame\n", (const char *[]){ "h264", "hevc", "av1" }[codec], st.hardware, (unsigned long)st.last_id, N, t[N / 2], t[N * 99 / 100], d[N / 2], d[N * 99 / 100], c0 / N);
    if (st.last_id != (uint64_t)N) fail = 1;
    uint32_t bar[64 * 32]; for (int i = 0; i < 64 * 32; i++) bar[i] = 0xff00ff00; bv_view_overlay(v, 10, 10, 64, 32, (uint8_t *)bar, sizeof bar);
    bv_cursor cu = { .serial = 1, .visible = 1, .width = 64, .height = 32, .hot_x = 3, .hot_y = 3 }; bv_view_cursor(v, &cu, (uint8_t *)bar, sizeof bar);
    if (getenv("BV_CAPTURE")) { cu.x = 16384; cu.y = 49152; bv_view_cursor(v, &cu, NULL, 0); printf("capture %d\n", bv_view_set(v, BV_VIEW_CAPTURE)); }
    double q = cpu(); uint64_t b = now(); while (now() - b < 1000000000ull + hold * 1000000ull) events(v, 500);
    printf("idle cpu %.2f%%\n", (cpu() - q) / ((now() - b) / 1e6) * 100); fflush(stdout);
    bv_view_close(v); bvc_enc_close(e); free(px); free(t); free(d);
  }
  return fail;
}
