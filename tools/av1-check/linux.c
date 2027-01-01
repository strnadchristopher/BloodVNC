/* Checks AV1 encoding on this computer's GPU with drawn pictures. It reads no screen, sends nothing and writes no file.
 * Encoding AV1 in hardware is UNTESTED in BloodVNC until this has passed on a GPU that can do it.
 *   tools/av1-check/build.sh && build/av1-check/av1-check [WIDTH HEIGHT] */
#include "../../native/linux/codec/bv_codec.h"
#include "../../native/common/av1_size.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

enum { N = 300 };
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static int cmp(const void *a, const void *b) { double d = *(const double *)a - *(const double *)b; return (d > 0) - (d < 0); }

static void draw(uint32_t *p, int W, int H, int t) {
  for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
    unsigned g = (unsigned)(x / 8) * 2654435761u ^ (unsigned)((y + t * 3) / 18) * 40503u;
    p[y * W + x] = (y + t * 3) % 18 < 12 && ((g >> ((x % 8) + ((y + t * 3) % 18) % 5)) & 1) ? 0xcdd6f4 : 0x1e1e2e;
  }
  int wx = t * 12 % (W - 400), wy = 100 + t * 5 % (H - 400);
  for (int y = wy; y < wy + 300; y++) for (int x = wx; x < wx + 400; x++) p[y * W + x] = 0xeff1f5 - (uint32_t)((x - wx) / 4) * 0x010101;
}

/* 1 passed, 0 failed, -1 this GPU or driver doesn't offer it */
static int run(const char *name, int codec, int backend, int W, int H) {
  char err[200] = "";
  bvc_encoder *e = bvc_enc_open(&(bvc_enc_config){ .codec = codec, .backend = backend, .width = W, .height = H, .fps = 60 }, err, sizeof err);
  if (!e) { printf("%-11s not offered here (%s)\n", name, err); return -1; }
  bvc_decoder *d = codec != BVC_AV1 || bvc_dec_av1(NULL) ? bvc_dec_open(codec, BVC_AUTO, NULL, err, sizeof err) : NULL;
  if (d) bvc_dec_expect(d, (uint32_t)W, (uint32_t)H);
  uint32_t *px = malloc((size_t)W * H * 4);
  double *ms = calloc(N, sizeof *ms), bytes = 0, se = 0; long cnt = 0;
  int made = 0, shown = 0, wrong = 0, keys = 0; bv_av1 s = { 0 };
  double next = now();
  for (int t = 0; px && ms && t < N; t++) {
    draw(px, W, H, t);
    double wait = (next += 1000.0 / 60) - now();
    if (wait > 0) usleep((useconds_t)(wait * 1000)); else next = now();
    bvc_packet k; double a = now();
    if (bvc_enc_pixels(e, (uint8_t *)px, W * 4, W, H, NULL, 0, t, t == N / 2, &k) < 0) break;
    ms[made++] = now() - a; bytes += (double)k.size; keys += k.key;
    if (k.pts != t || (t == N / 2 && !k.key)) wrong++;
    if (codec == BVC_AV1 && bv_av1_check(&s, k.data, k.size, (uint32_t)W, (uint32_t)H) != BV_AV1_OK) wrong++;
    bvc_frame f;
    if (!d || bvc_dec_packet(d, k.data, k.size, t, &f) != 1 || f.pts != t) continue;
    shown++;
    if (t % 30 != 29 || bvc_dec_download(d, &f) < 0) continue;
    for (int y = 0; y < H; y += 2) for (int x = 0; x < W; x += 2) {
      uint32_t v = px[y * W + x];
      double D = 16 + 219.0 / 255 * (0.2126 * (v >> 16 & 255) + 0.7152 * (v >> 8 & 255) + 0.0722 * (v & 255)) - f.plane[0][y * f.stride[0] + x];
      se += D * D; cnt++;
    }
  }
  int ok = made == N && !wrong && (!d || shown == N);
  double psnr = cnt ? 10 * log10(219.0 * 219 / (se / (double)cnt + 1e-9)) : 0;
  if (cnt && psnr < 25) ok = 0;
  if (made) {
    qsort(ms, (size_t)made, sizeof *ms, cmp);
    printf("%-11s %dx%d  %d of %d pictures, %d key frames, delay %.1f ms (99%%: %.1f), %.1f Mbit/s at 60 fps, ", name, W, H, made, N, keys, ms[made / 2], ms[made * 99 / 100], bytes * 8 * 60 / made / 1e6);
    if (d) printf("%d decoded, likeness %.1f dB  ", shown, psnr); else printf("not decoded, no hardware decoder reached  ");
  } else printf("%-11s opened, but made no picture  ", name);
  printf("%s\n", ok ? "PASS" : "FAIL");
  bvc_enc_close(e); bvc_dec_close(d); free(px); free(ms);
  return ok;
}

int main(int c, char **v) {
  int W = c > 2 ? atoi(v[1]) : 1920, H = c > 2 ? atoi(v[2]) : 1080, best = -1;
  if (W < 640 || H < 480 || W > 7680 || H > 4320 || (W | H) & 1) { puts("sizes from 640x480 to 7680x4320, even numbers"); return 2; }
  static const struct { const char *n; int codec, backend; } T[] = { { "av1_vaapi", BVC_AV1, BVC_VAAPI }, { "av1_nvenc", BVC_AV1, BVC_NVENC },
    { "hevc_vaapi", BVC_HEVC, BVC_VAAPI }, { "hevc_nvenc", BVC_HEVC, BVC_NVENC } };
  puts("BloodVNC AV1 encoder check. Drawn pictures only: no screen content, no names, nothing sent.\n");
  for (int i = 0; i < 4; i++) {
    int r = run(T[i].n, T[i].codec, T[i].backend, W, H);
    if (T[i].codec == BVC_AV1 && r >= 0) best = best < 0 ? r : best && r;
    fflush(stdout);
  }
  printf("\nRESULT: %s\n", best > 0 ? "PASS, this GPU encodes AV1 for BloodVNC" : best < 0 ? "NO AV1 ENCODER, BloodVNC uses HEVC or H.264 here" : "FAIL, please send us the lines above");
  return best > 0 ? 0 : best < 0 ? 3 : 1;
}
