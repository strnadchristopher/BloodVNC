// Runs AV1 through our decoder class with Windows' own decoder on the CPU, for test machines without a GPU. The viewer
// itself never decodes AV1 that way, so this says nothing about GPU decoding.
//   av1test HONEST.av1 WIDTH HEIGHT LAST.nv12 OTHER.av1...
// The clips are OBUs with temporal delimiters, 60 pictures or more, only the first a key frame. LAST is the honest
// clip's last picture as another decoder sees it. The OTHER clips have different sizes.
#include "../decode.h"
#include <stdlib.h>

static int failed;
static void ok(bool good, const char *what) { printf("%s  %s\n", good ? "ok  " : "FAIL", what); failed |= !good; }
struct Clip { uint8_t *d; size_t n, at[4000]; uint32_t count; };
static bool load(const char *name, Clip *c) {
  FILE *f = fopen(name, "rb");
  if (!f) { printf("no file %s\n", name); return false; }
  c->d = (uint8_t *)malloc(64 << 20); c->n = fread(c->d, 1, 64 << 20, f); c->count = 0; fclose(f);
  for (size_t i = 0; i < c->n && c->count < 3999;) {
    size_t from = i, len; const uint8_t *q;
    int t = bv_av1_unit(c->d, c->n, &i, &q, &len);
    if (t < 0) return false;
    if (t == 2) c->at[c->count++] = from;
  }
  c->at[c->count] = c->n;
  return c->count >= 60;
}
static int32_t feed(Decoder &d, const Clip &c, uint32_t i, Picture *p) { return d.decode(c.d + c.at[i], c.at[i + 1] - c.at[i], i + 1, p); }
static int cmp(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }

int main(int n, char **v) {
  if (n < 6) return 2;
  static Clip good, bad;
  uint32_t w = (uint32_t)atoi(v[2]), h = (uint32_t)atoi(v[3]);
  if (bvw_decoder_codecs() & BV_CODEC_AV1) { puts("AV1 offered while it is off"); return 1; }
  bv_view_allow_av1(1);
  printf("offered to hosts: %d (4 is AV1, only with a GPU that decodes it)\n", bvw_decoder_codecs());
  if (!load(v[1], &good)) return 1;
  Decoder d;
  if (d.open(BV_CODEC_AV1, w, h, nullptr, false) < 0) { puts("Windows has no AV1 decoder here"); return 3; }
  static double ms[4000];
  uint32_t same = 0;
  Picture p;
  for (uint32_t i = 0; i < good.count; i++) {
    uint64_t t = bvw_now_ns();
    LONGLONG at = 0;
    if (feed(d, good, i, &p) == 1 && SUCCEEDED(p.sample->GetSampleTime(&at)) && at == (LONGLONG)(i + 1) * 10000) same++;
    ms[i] = (double)(bvw_now_ns() - t) / 1e6;
  }
  qsort(ms, good.count, sizeof *ms, cmp);
  printf("      %u of %u pictures, decoding %.1f ms (99%%: %.1f), on the CPU\n", same, good.count, ms[good.count / 2], ms[good.count * 99 / 100]);
  ok(same == good.count, "one picture in, the same one out at once");
  FILE *f = fopen(v[4], "rb");
  uint8_t *want = (uint8_t *)malloc((size_t)w * h);
  BYTE *got = nullptr;
  DWORD len = 0;
  uint64_t off = 0;
  if (f && fread(want, 1, (size_t)w * h, f) == (size_t)w * h && p.memory && SUCCEEDED(p.memory->Lock(&got, nullptr, &len)) && len >= (size_t)p.stride * h) {
    for (uint32_t y = 0; y < h; y++) for (uint32_t x = 0; x < w; x++) off += got[y * p.stride + x] != want[y * w + x];
    printf("      %llu of %u pixels differ from the other decoder\n", (unsigned long long)off, w * h);
    ok(!off, "the last picture is right");
  } else ok(false, "compare the last picture");
  for (int k = 5; k < n; k++) {
    if (!load(v[k], &bad)) return 1;
    char what[200];
    snprintf(what, sizeof what, "%s announced as %ux%u is refused", v[k], w, h);
    ok(feed(d, bad, 0, &p) < 0, what);
    ok(feed(d, good, 1, &p) < 0, "and only a key frame gets in after it");
    uint32_t back = 0;
    for (uint32_t i = 0; i < 30; i++) back += feed(d, good, i, &p) == 1;
    ok(back == 30, "then honest pictures show again");
  }
  // Damage: the decoder may refuse or show it, but it must not crash or change size.
  srand(7);
  uint32_t refused = 0, grew = 0;
  uint8_t *copy = (uint8_t *)malloc(8 << 20);
  for (uint32_t i = 0; i < 300; i++) {
    uint32_t j = i % 59; size_t a = good.at[j], l = good.at[j + 1] - a;
    if (l > 8 << 20) continue;
    memcpy(copy, good.d + a, l);
    for (int q = 0; q < 4; q++) copy[rand() % (q < 2 && l > 40 ? 40 : l)] ^= (uint8_t)(1 << rand() % 8);
    if (i % 3 == 0) l = l * (size_t)(rand() % 100) / 100 + 1;
    if (d.ready() ? d.decode(copy, l, i + 1, &p) < 0 : true) { refused++; d.open(BV_CODEC_AV1, w, h, nullptr, false); feed(d, good, 0, &p); }
    else if (p.coded_w && (!bv_av1_fits(p.coded_w, w) || !bv_av1_fits(p.coded_h, h))) grew++;
  }
  printf("      %u of 300 damaged pictures refused\n", refused);
  ok(!grew, "damage never changes the size");
  d.close();
  ok(d.open(BV_CODEC_AV1, w, h, nullptr, false) == 0 && feed(d, good, 0, &p) == 1, "an honest key frame decodes after all that");
  d.close();
  puts(failed ? "FAILED" : "all passed");
  return failed;
}
