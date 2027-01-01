// Checks AV1 encoding on this PC's GPU with drawn pictures. It reads no screen, sends nothing and writes no file.
// Encoding AV1 in hardware is UNTESTED in BloodVNC until this has passed on a GPU that can do it.
//   tools/av1-check/build.sh windows, then run build/av1-check/av1-check.exe [WIDTH HEIGHT]
#include "../../native/windows/encode.h"
#include <stdlib.h>

enum { N = 300 };
static double now() { return (double)bvw_now_ns() / 1e6; }
static int cmp(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }

// NV12: scrolling text-like rows and a moving box
static void draw(uint8_t *p, uint32_t W, uint32_t H, uint32_t t) {
  for (uint32_t y = 0; y < H; y++) for (uint32_t x = 0; x < W; x++) {
    uint32_t r = y + t * 3, g = (x / 8) * 2654435761u ^ (r / 18) * 40503u;
    p[y * W + x] = r % 18 < 12 && ((g >> ((x % 8) + (r % 18) % 5)) & 1) ? 200 : 40;
  }
  memset(p + (size_t)W * H, 128, (size_t)W * H / 2);
  uint32_t wx = t * 12 % (W - 400), wy = 100 + t * 5 % (H - 400);
  for (uint32_t y = wy; y < wy + 300; y++) for (uint32_t x = wx; x < wx + 400; x++) p[y * W + x] = (uint8_t)(230 - (x - wx) / 4);
}

int main(int c, char **v) {
  uint32_t W = c > 2 ? (uint32_t)atoi(v[1]) : 1920, H = c > 2 ? (uint32_t)atoi(v[2]) : 1080;
  if (W < 640 || H < 480 || W > 7680 || H > 4320 || (W | H) & 1) { puts("sizes from 640x480 to 7680x4320, even numbers"); return 2; }
  puts("BloodVNC AV1 encoder check. Drawn pictures only: no screen content, no names, nothing sent.\n");
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  Com<ID3D11Device> dev;
  Com<ID3D11DeviceContext> ctx;
  if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0,
                               D3D11_SDK_VERSION, dev.out(), nullptr, ctx.out()))) { puts("RESULT: NO AV1 ENCODER, no GPU that handles video"); return 3; }
  Com<ID3D11Multithread> mt;
  if (SUCCEEDED(dev.as(mt))) mt->SetMultithreadProtected(TRUE);
  Encoder e;
  if (e.open(dev.p, W, H, 60, 20000, true, true) < 0 || e.codec() != BV_CODEC_AV1) { puts("RESULT: NO AV1 ENCODER, BloodVNC uses H.264 here"); return 3; }
  D3D11_TEXTURE2D_DESC td = {};
  td.Width = W; td.Height = H; td.MipLevels = td.ArraySize = 1; td.Format = DXGI_FORMAT_NV12; td.SampleDesc.Count = 1; td.BindFlags = D3D11_BIND_RENDER_TARGET;
  Com<ID3D11Texture2D> tex;
  uint8_t *px = (uint8_t *)malloc((size_t)W * H * 3 / 2);
  if (!px || FAILED(dev->CreateTexture2D(&td, nullptr, tex.out()))) { puts("RESULT: FAIL, no picture memory on the GPU"); return 1; }
  bv_view_allow_av1(1);
  bool decodes = bvw_decoder_codecs() & BV_CODEC_AV1;
  Decoder d;
  if (decodes && d.open(BV_CODEC_AV1, W, H, dev.p, true) < 0) decodes = false;
  static double ms[N];
  double bytes = 0, next = now();
  uint32_t made = 0, wrong = 0, shown = 0, keys = 0;
  bv_av1 s = {};
  for (uint32_t t = 0; t < N; t++) {
    draw(px, W, H, t);
    ctx->UpdateSubresource(tex.p, 0, nullptr, px, W, W * H * 3 / 2);
    next += 1000.0 / 60;
    if (next > now()) Sleep((DWORD)(next - now())); else next = now();
    double a = now();
    int32_t r = e.encode(tex.p, nullptr, 0, nullptr, 0, t + 1, t == N / 2);
    if (r <= 0) { uint8_t m[256]; int k = bv_last_error(m, 256); printf("picture %u: %d %.*s\n", t, r, k > 0 ? k : 0, m); break; }
    ms[made++] = now() - a; bytes += r; keys += e.is_key();
    if ((!t || t == N / 2) && !e.is_key()) wrong++;
    if (bv_av1_check(&s, e.data(), (size_t)r, W, H) != BV_AV1_OK) wrong++;
    Picture p;
    if (decodes && d.decode(e.data(), (size_t)r, t + 1, &p) == 1) shown++;
  }
  bool ok = made == N && !wrong && (!decodes || shown == N);
  if (made) {
    qsort(ms, made, sizeof *ms, cmp);
    printf("Windows' AV1 encoder %ux%u: %u of %d pictures, %u key frames, delay %.1f ms (99%%: %.1f), %.1f Mbit/s at 60 fps, ", W, H, made, N, keys, ms[made / 2], ms[made * 99 / 100], bytes * 8 * 60 / made / 1e6);
    if (decodes) printf("%u decoded\n", shown); else puts("not decoded, no AV1 decoder here");
  }
  printf("\nRESULT: %s\n", ok ? "PASS, this GPU encodes AV1 for BloodVNC" : "FAIL, please send us the lines above");
  d.close(); e.close(); free(px);
  return ok ? 0 : 1;
}
