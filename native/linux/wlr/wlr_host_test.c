/* End-to-end check of the host on an isolated Wayland compositor. A fullscreen window paints known
 * colours; the stream is decoded and compared, then input is sent and must reach the window.
 * usage: wlr_host_test [monitor-name]. The caller puts app_id "bv-test" on that monitor. */
#include "bloodvnc.h"
#include "bv_codec.h"
#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

static int bad; static uint8_t buf[16 << 20]; static bvc_decoder *dec; static int dec_codec; static SDL_Window *win;
#define CHECK(c, ...) do { if (c) printf("ok   "); else { printf("FAIL "); bad++; } printf(__VA_ARGS__); puts(""); fflush(stdout); } while (0)
static uint64_t now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000000ull + t.tv_nsec; }
static double cpu(void) { struct rusage u; getrusage(RUSAGE_SELF, &u); return (u.ru_utime.tv_sec + u.ru_stime.tv_sec) * 1e3 + (u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e3; }
static int cmp(const void *a, const void *b) { double d = *(double *)a - *(double *)b; return (d > 0) - (d < 0); }
static int luma(uint32_t v) { return (int)(16.5 + 219.0 / 255 * (0.2126 * (v >> 16 & 255) + 0.7152 * (v >> 8 & 255) + 0.0722 * (v & 255))); }
static int fail(const char *what) { uint8_t e[256]; int n = bv_last_error(e, sizeof e); printf("%s: %.*s\n", what, n, e); return 1; }

/* Four quarters in different greys, so a wrong rotation or mirror can't pass. */
static const uint32_t quad[4] = { 0x303030, 0x707070, 0xb0b0b0, 0xf0f0f0 };
static void (*Scissor)(int, int, int, int), (*ClearColor)(float, float, float, float), (*Clear)(unsigned), (*Enable)(unsigned);
static void box(int x, int y, int w, int h, int H, uint32_t c) {
  Scissor(x, H - y - h, w, h); ClearColor((c >> 16 & 255) / 255.f, (c >> 8 & 255) / 255.f, (c & 255) / 255.f, 1); Clear(0x4000);
}
static void paint(int moving) {
  int w, h; SDL_GetWindowSizeInPixels(win, &w, &h); Enable(0x0C11);
  for (int i = 0; i < 4; i++) box(i & 1 ? w / 2 : 0, i & 2 ? h / 2 : 0, w / 2 + 1, h / 2 + 1, h, quad[i]);
  if (moving >= 0) box((moving * 9) % (w - 100), 20, 100, 100, h, moving & 1 ? 0x3060c0 : 0xff8040);
  if (!SDL_GL_SwapWindow(win)) { printf("swap: %s\n", SDL_GetError()); bad++; }
}
static int gl(void) {
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES); SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
  if (!(win = SDL_CreateWindow("bv-test", 640, 360, SDL_WINDOW_FULLSCREEN | SDL_WINDOW_OPENGL | SDL_WINDOW_HIGH_PIXEL_DENSITY)) || !SDL_GL_CreateContext(win)) return 0;
  SDL_GL_SetSwapInterval(0);
  Scissor = (void *)SDL_GL_GetProcAddress("glScissor"); ClearColor = (void *)SDL_GL_GetProcAddress("glClearColor");
  Clear = (void *)SDL_GL_GetProcAddress("glClear"); Enable = (void *)SDL_GL_GetProcAddress("glEnable");
  return Scissor && ClearColor && Clear && Enable;
}
static int frame(uint64_t s, int ms, bv_frame *f, bvc_frame *pic) {
  int n = bv_host_stream_next(s, ms, f, buf, sizeof buf);
  if (n <= 0) return n;
  if (!dec || dec_codec != (int)f->codec) { bvc_dec_close(dec); dec = bvc_dec_open(f->codec == BV_CODEC_HEVC, BVC_AUTO, NULL, NULL, 0); dec_codec = f->codec; }
  if (bvc_dec_packet(dec, buf, n, 0, pic) != 1 || bvc_dec_download(dec, pic) < 0) { CHECK(0, "decode"); return -100; }
  return n;
}
static int want(uint32_t type, SDL_Event *e) {
  for (uint64_t end = now() + 1500000000ull; now() < end;) if (SDL_WaitEventTimeout(e, 50) && e->type == type) return 1;
  return 0;
}
static void send1(uint64_t s, bv_input e) { if (bv_host_input(s, &e, 1) < 0) fail("input"); }
static void drain(int ms) { SDL_Event e; for (uint64_t end = now() + ms * 1000000ull; now() < end;) SDL_WaitEventTimeout(&e, 10); }

int main(int argc, char **argv) {
  uint64_t s; bv_frame f; bvc_frame p; SDL_Event e; int n; long long mon = 0; char key[96];
  if (bv_host_open() < 0) return fail("open");
  if ((n = bv_host_sessions(buf, sizeof buf - 1)) < 0) return fail("sessions");
  buf[n] = 0; printf("%s\n", buf);
  if (argc > 1) { /* {"id":N,"name":"NAME" */
    snprintf(key, sizeof key, ",\"name\":\"%s\"", argv[1]); char *q = strstr((char *)buf, key);
    if (!q) { printf("no monitor %s\n", argv[1]); return 1; }
    while (q > (char *)buf && q[-1] != ':') q--;
    mon = atoll(q);
  }
  SDL_SetHint(SDL_HINT_APP_ID, "bv-test");
  if (!SDL_Init(SDL_INIT_VIDEO) || !gl()) { printf("window: %s\n", SDL_GetError()); return 1; }
  for (int i = 0; i < 20; i++) { paint(-1); drain(50); }

  bv_stream_config cfg = { .target_kind = mon ? BV_TARGET_MONITOR : BV_TARGET_DESKTOP, .target_id = mon, .codecs = BV_CODEC_H264 | BV_CODEC_HEVC, .max_fps = 240 };
  int32_t started; /* a portal has to be allowed first */
  for (int i = 0; (started = bv_host_stream_start(&cfg, &s)) == BV_E_PERMISSION && i < 600; i++) drain(100);
  if (started < 0) return fail("start");
  n = frame(s, 1000, &f, &p);
  if (n < 0) fail("first frame");
  CHECK(n > 0 && f.flags & BV_FRAME_KEY && f.id == 1, "first frame is a key frame: %ux%u codec %u, %d bytes", f.width, f.height, f.codec, n);
  if (n <= 0) return 1;
  int got[4], right = 1;
  for (int i = 0; i < 4; i++) { got[i] = p.plane[0][(int)f.height * (i & 2 ? 3 : 1) / 4 * p.stride[0] + (int)f.width * (i & 1 ? 3 : 1) / 4]; right &= abs(got[i] - luma(quad[i])) <= 3; }
  CHECK(right, "picture is upright: %d %d %d %d, want %d %d %d %d", got[0], got[1], got[2], got[3], luma(quad[0]), luma(quad[1]), luma(quad[2]), luma(quad[3]));
  while (frame(s, 200, &f, &p) > 0) {}

  enum { N = 200 }; static double lat[N], enc[N]; int miss = 0; double c0 = 0;
  for (int i = 0; i < N; i++) {
    paint(i); uint64_t t = now(); double q = cpu(); n = bv_host_stream_next(s, 500, &f, buf, sizeof buf);
    c0 += cpu() - q; lat[i] = (now() - t) / 1e6; enc[i] = f.encode_ns / 1e6; if (n <= 0) miss++;
    SDL_PumpEvents();
  }
  qsort(lat, N, sizeof *lat, cmp); qsort(enc, N, sizeof *enc, cmp);
  CHECK(!miss, "commit to encoded (includes the compositor's next refresh): p50 %.2f p99 %.2f ms; encode p50 %.2f p99 %.2f ms; host cpu %.2f ms/frame; %d missed", lat[N / 2], lat[N * 99 / 100], enc[N / 2], enc[N * 99 / 100], c0 / N, miss);
  while (bv_host_stream_next(s, 300, &f, buf, sizeof buf) > 0) {}
  bv_host_stream_recover(s, 0); while ((n = frame(s, 300, &f, &p)) > 0 && !(f.flags & BV_FRAME_KEY)) {}
  CHECK(n > 0 && f.ref_id_lo == 0, "recover gives a key frame on a still screen, %d bytes", n);
  while (bv_host_stream_next(s, 300, &f, buf, sizeof buf) > 0) {}
  c0 = cpu(); uint64_t t0 = now(); n = bv_host_stream_next(s, 5000, &f, buf, sizeof buf);
  CHECK(n == 0, "still screen sends nothing for 5 s; cpu %.3f%%", (cpu() - c0) / ((now() - t0) / 1e6) * 100);
  paint(3); n = bv_host_stream_next(s, 1000, &f, buf, 4);
  CHECK(n == BV_E_SPACE && bv_host_stream_next(s, 1000, &f, buf, sizeof buf) > 0, "a small buffer keeps the frame");

  /* input */
  int ww, wh, tx = 200, ty = 150; SDL_GetWindowSize(win, &ww, &wh); double kx = (double)f.width / ww, ky = (double)f.height / wh;
  int vx = (int)((tx * kx * 65535 + f.width / 2) / (f.width - 1)), vy = (int)((ty * ky * 65535 + f.height / 2) / (f.height - 1));
  send1(s, (bv_input){ .type = BV_IN_MOVE, .x = 40000, .y = 40000 }); drain(200);
  send1(s, (bv_input){ .type = BV_IN_MOVE, .x = vx, .y = vy });
  n = want(SDL_EVENT_MOUSE_MOTION, &e);
  CHECK(n && e.motion.x >= tx - 0.01 && e.motion.x < tx + 1 && e.motion.y >= ty - 0.01 && e.motion.y < ty + 1, "pointer lands on the pixel: %.2f,%.2f want %d,%d", n ? e.motion.x : -1, n ? e.motion.y : -1, tx, ty);
  send1(s, (bv_input){ .type = BV_IN_BUTTON, .code = 3, .value = 1, .x = vx, .y = vy });
  n = want(SDL_EVENT_MOUSE_BUTTON_DOWN, &e); CHECK(n && e.button.button == SDL_BUTTON_RIGHT, "right click");
  send1(s, (bv_input){ .type = BV_IN_BUTTON, .code = 3, .value = 0, .x = vx, .y = vy });
  send1(s, (bv_input){ .type = BV_IN_SCROLL, .y = 120 }); n = want(SDL_EVENT_MOUSE_WHEEL, &e); CHECK(n && e.wheel.y < 0, "one notch scrolls down: %.2f", n ? e.wheel.y : 0);
  send1(s, (bv_input){ .type = BV_IN_SCROLL, .y = 30 }); n = want(SDL_EVENT_MOUSE_WHEEL, &e); CHECK(n && e.wheel.y < 0 && e.wheel.y > -1, "a quarter notch scrolls smoothly: %.2f", n ? e.wheel.y : 0);
  SDL_StartTextInput(win); drain(200);
  /* a headless desktop only gains a keyboard with the first key, and the window needs a moment to notice */
  send1(s, (bv_input){ .type = BV_IN_KEY, .code = 0xe1, .value = 1 }); send1(s, (bv_input){ .type = BV_IN_KEY, .code = 0xe1, .value = 0 }); drain(300);
  send1(s, (bv_input){ .type = BV_IN_KEY, .code = 0xe1, .value = 1 }); send1(s, (bv_input){ .type = BV_IN_KEY, .code = 4, .value = 1 });
  n = want(SDL_EVENT_TEXT_INPUT, &e); CHECK(n && !strcmp(e.text.text, "A"), "shift and A types \"%s\"", n ? e.text.text : "");
  send1(s, (bv_input){ .type = BV_IN_RELEASE_ALL }); n = want(SDL_EVENT_KEY_UP, &e); CHECK(n, "release all lets go of the keys"); drain(200);
  /* locks: what the window sees must follow the viewer, and go when it goes */
  struct { const char *what; bv_input e; SDL_Keymod on; } lk[] = {
    { "Caps Lock pressed", { .type = BV_IN_KEY, .code = 0x39, .value = 1 }, SDL_KMOD_CAPS }, { "the viewer left with Caps Lock on", { .type = BV_IN_RELEASE_ALL }, 0 },
    { "a viewer with Caps Lock and Num Lock on", { .type = BV_IN_LOCKS, .code = 3, .value = 3 }, SDL_KMOD_CAPS | SDL_KMOD_NUM },
    { "Caps Lock off there", { .type = BV_IN_LOCKS, .code = 2, .value = 3 }, SDL_KMOD_NUM }, { "the viewer left with Num Lock on", { .type = BV_IN_RELEASE_ALL }, 0 } };
  for (int i = 0; i < 5; i++) { send1(s, lk[i].e); drain(300); SDL_Keymod m = SDL_GetModState() & (SDL_KMOD_CAPS | SDL_KMOD_NUM); CHECK(m == lk[i].on, "%s: modifiers %#x", lk[i].what, m); }
  static const uint32_t say[] = { 0x20ac, 'z', 0x00e9, 0x4f60 }; bv_input t[4]; char text[64] = "";
  for (int i = 0; i < 4; i++) t[i] = (bv_input){ .type = BV_IN_TEXT, .code = say[i] };
  uint64_t t_in = SDL_GetTicksNS(); bv_host_input(s, t, 4); printf("     four input events took %.2f ms\n", (double)(SDL_GetTicksNS() - t_in) / 1e6);
  while (strlen(text) < 9 && want(SDL_EVENT_TEXT_INPUT, &e)) strncat(text, e.text.text, sizeof text - strlen(text) - 1);
  CHECK(!strcmp(text, "\u20acz\u00e9\u4f60"), "typed text arrives in any script: \"%s\"", text);
  send1(s, (bv_input){ .type = BV_IN_KEY, .code = 5, .value = 1 }); send1(s, (bv_input){ .type = BV_IN_KEY, .code = 5, .value = 0 });
  n = want(SDL_EVENT_TEXT_INPUT, &e); CHECK(n && !strcmp(e.text.text, "b"), "keys still work after typed text: \"%s\"", n ? e.text.text : "");

  /* cursor */
  bv_cursor cu = { 0 }; n = bv_host_cursor(s, 1000, 0, &cu, buf, sizeof buf);
  CHECK(n >= 4 && cu.visible && abs(cu.x - vx) < 80, "cursor image %ux%u at %d,%d", cu.width, cu.height, cu.x, cu.y);
  while (bv_host_cursor(s, 50, cu.serial, &cu, buf, sizeof buf) > 0) {}
  send1(s, (bv_input){ .type = BV_IN_MOVE, .x = 15000, .y = 15000 }); n = bv_host_cursor(s, 1000, cu.serial, &cu, buf, sizeof buf);
  CHECK(n >= 1 && abs(cu.x - 15000) < 80 && abs(cu.y - 15000) < 80, "cursor move reported: %d at %d,%d", n, cu.x, cu.y);
  CHECK(bv_host_stream_stop(s) == 0 && bv_host_stream_next(s, 0, &f, buf, sizeof buf) == BV_E_GONE, "stop");
  bv_host_close(); printf("%d failed\n", bad);
  return bad != 0;
}
