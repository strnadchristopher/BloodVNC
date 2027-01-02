/* End-to-end check of bv_host_* on an isolated X server. Paints a window, streams it, decodes the
 * stream and compares colours; sends input and checks the window got it. Never run on a real desktop. */
#include "bloodvnc.h"
#include "bv_codec.h"
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>
#include <xcb/xcb.h>

static int bad; static uint8_t buf[16 << 20]; static bvc_decoder *dec; static int dec_codec;
#define CHECK(c, ...) do { if (c) printf("ok   "); else { printf("FAIL "); bad++; } printf(__VA_ARGS__); puts(""); fflush(stdout); } while (0)
static uint64_t now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000000ull + t.tv_nsec; }
static double cpu(void) { struct rusage u; getrusage(RUSAGE_SELF, &u); return (u.ru_utime.tv_sec + u.ru_stime.tv_sec) * 1e3 + (u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e3; }
static int cmp(const void *a, const void *b) { double d = *(double *)a - *(double *)b; return (d > 0) - (d < 0); }
static xcb_connection_t *c; static xcb_window_t win; static xcb_gcontext_t gc;

static void fill(uint32_t rgb, int x, int y, int w, int h) {
  xcb_change_gc(c, gc, XCB_GC_FOREGROUND, &rgb);
  xcb_poly_fill_rectangle(c, win, gc, 1, &(xcb_rectangle_t){ (int16_t)x, (int16_t)y, (uint16_t)w, (uint16_t)h }); xcb_flush(c);
}
/* Next frame decoded; returns bytes, 0 on timeout. */
static int frame(uint64_t s, int ms, bv_frame *f, bvc_frame *pic) {
  int n = bv_host_stream_next(s, ms, f, buf, sizeof buf);
  if (n <= 0) return n;
  if (!dec || dec_codec != (int)f->codec) { bvc_dec_close(dec); dec = bvc_dec_open(f->codec == BV_CODEC_HEVC, BVC_AUTO, NULL, NULL, 0); dec_codec = f->codec; }
  if (bvc_dec_packet(dec, buf, n, 0, pic) != 1 || bvc_dec_download(dec, pic) < 0) { printf("FAIL decode\n"); bad++; return -100; }
  return n;
}
static int luma(uint32_t v) { return (int)(16.5 + 219.0 / 255 * (0.2126 * (v >> 16 & 255) + 0.7152 * (v >> 8 & 255) + 0.0722 * (v & 255))); }
static int at(bvc_frame *p, int x, int y) { return p->plane[0][y * p->stride[0] + x]; }
static xcb_generic_event_t *want(int type) {
  for (uint64_t end = now() + 1000000000ull; now() < end;) {
    xcb_generic_event_t *e = xcb_poll_for_event(c);
    if (e && (e->response_type & 127) == type) return e;
    free(e);
    if (!e) poll(&(struct pollfd){ xcb_get_file_descriptor(c), POLLIN, 0 }, 1, 20);
  }
  return NULL;
}
static void send1(uint64_t s, bv_input e) { bv_host_input(s, &e, 1); }

int main(int argc, char **argv) {
  long long mon = argc > 1 ? atoll(argv[1]) : 0; int ox = argc > 2 ? atoi(argv[2]) : 0, oy = argc > 3 ? atoi(argv[3]) : 0;
  uint8_t err[256]; int n;
  if (bv_host_open() < 0) { n = bv_last_error(err, sizeof err); printf("open: %.*s\n", n, err); return 1; }
  /* after bv_host_open: xcb_* here resolve to the library's run-time stubs */
  c = xcb_connect(NULL, NULL); xcb_screen_t *scr = xcb_setup_roots_iterator(xcb_get_setup(c)).data;
  n = bv_host_sessions(buf, sizeof buf); printf("%.*s\n", n, buf);
  if (mon == -1) return 0;
  win = xcb_generate_id(c); gc = xcb_generate_id(c);
  uint32_t v[] = { 0x202020, 1, XCB_EVENT_MASK_KEY_PRESS | XCB_EVENT_MASK_KEY_RELEASE | XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_POINTER_MOTION | XCB_EVENT_MASK_EXPOSURE };
  xcb_create_window(c, 24, win, scr->root, ox, oy, 800, 600, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT, scr->root_visual, XCB_CW_BACK_PIXEL | XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK, v);
  xcb_create_gc(c, gc, win, 0, NULL); xcb_map_window(c, win); xcb_flush(c); free(want(XCB_EXPOSE));
  xcb_set_input_focus(c, 1, win, 0); xcb_flush(c);

  uint64_t s; bv_frame f; bvc_frame p;
  bv_stream_config cfg = { .target_kind = mon ? BV_TARGET_MONITOR : BV_TARGET_DESKTOP, .target_id = mon, .codecs = BV_CODEC_H264 | BV_CODEC_HEVC, .max_fps = 240 };
  if (bv_host_stream_start(&cfg, &s) < 0) { n = bv_last_error(err, sizeof err); printf("start: %.*s\n", n, err); return 1; }
  n = frame(s, 1000, &f, &p);
  CHECK(n > 0 && f.flags & BV_FRAME_KEY && f.id == 1, "first frame is a key frame: %ux%u codec %u, %d bytes", f.width, f.height, f.codec, n);
  while (frame(s, 200, &f, &p) > 0) {}
  fill(0xff8040, 0, 0, 800, 600);
  n = frame(s, 1000, &f, &p);
  CHECK(n > 0 && abs(at(&p, 400, 300) - luma(0xff8040)) <= 3, "window colour arrives: got %d want %d", n > 0 ? at(&p, 400, 300) : -1, luma(0xff8040));
  while (frame(s, 200, &f, &p) > 0) {}

  /* latency: paint to encoded frame in hand */
  enum { N = 200 }; static double lat[N], enc[N]; double c0 = cpu(); int miss = 0;
  for (int i = 0; i < N; i++) {
    uint32_t col = i & 1 ? 0x3060c0 : 0xe0e0e0; uint64_t t = now(); fill(col, (i * 7) % 600, 100, 200, 200);
    n = bv_host_stream_next(s, 500, &f, buf, sizeof buf); lat[i] = (now() - t) / 1e6; enc[i] = f.encode_ns / 1e6; if (n <= 0) miss++;
    usleep(6000);
  }
  c0 = cpu() - c0; qsort(lat, N, sizeof *lat, cmp); qsort(enc, N, sizeof *enc, cmp);
  CHECK(!miss, "paint to encoded: p50 %.2f p99 %.2f ms; capture+encode p50 %.2f p99 %.2f ms; cpu %.2f ms/frame (host process)", lat[N / 2], lat[N * 99 / 100], enc[N / 2], enc[N * 99 / 100], c0 / N);
  bv_host_stream_recover(s, 0); while ((n = frame(s, 300, &f, &p)) > 0 && !(f.flags & BV_FRAME_KEY)) {}
  CHECK(n > 0 && f.ref_id_lo == 0, "recover gives a key frame, %d bytes", n);
  while (bv_host_stream_next(s, 300, &f, buf, sizeof buf) > 0) {}

  c0 = cpu(); uint64_t t0 = now(); n = bv_host_stream_next(s, 5000, &f, buf, sizeof buf);
  CHECK(n == 0, "still screen sends nothing for 5 s; cpu %.3f%%", (cpu() - c0) / ((now() - t0) / 1e6) * 100);
  fill(0x00ff00, 0, 0, 800, 600); n = bv_host_stream_next(s, 1000, &f, buf, 4);
  CHECK(n == BV_E_SPACE && bv_host_stream_next(s, 1000, &f, buf, sizeof buf) > 0, "a small buffer keeps the frame");

  /* input */
  while (1) { xcb_generic_event_t *e = xcb_poll_for_event(c); if (!e) break; free(e); }
  int tx = 200, ty = 150; int vx = (tx * 65535 + (int)f.width / 2) / ((int)f.width - 1), vy = (ty * 65535 + (int)f.height / 2) / ((int)f.height - 1);
  send1(s, (bv_input){ .type = BV_IN_MOVE, .x = vx, .y = vy });
  xcb_motion_notify_event_t *m = (void *)want(XCB_MOTION_NOTIFY);
  CHECK(m && m->event_x == tx && m->event_y == ty, "pointer lands on the pixel: %d,%d", m ? m->event_x : -1, m ? m->event_y : -1);
  send1(s, (bv_input){ .type = BV_IN_BUTTON, .code = 3, .value = 1, .x = vx, .y = vy });
  xcb_button_press_event_t *b = (void *)want(XCB_BUTTON_PRESS); CHECK(b && b->detail == 3, "right click");
  send1(s, (bv_input){ .type = BV_IN_BUTTON, .code = 3, .value = 0, .x = vx, .y = vy });
  send1(s, (bv_input){ .type = BV_IN_SCROLL, .y = 60 }); send1(s, (bv_input){ .type = BV_IN_SCROLL, .y = 60 });
  b = (void *)want(XCB_BUTTON_PRESS); CHECK(b && b->detail == 5, "two half notches scroll down once");
  send1(s, (bv_input){ .type = BV_IN_KEY, .code = 4, .value = 1 });
  xcb_key_press_event_t *k = (void *)want(XCB_KEY_PRESS); CHECK(k && k->detail == 38, "the A key");
  send1(s, (bv_input){ .type = BV_IN_RELEASE_ALL }); k = (void *)want(XCB_KEY_RELEASE); CHECK(k && k->detail == 38, "release all lets go of A");
  /* locks: 57 is Caps Lock, 83 Num Lock. The pointer query reports the modifiers every program sees. */
  #define LOCKS(want, what) do { usleep(100000); xcb_query_pointer_reply_t *q = xcb_query_pointer_reply(c, xcb_query_pointer(c, scr->root), NULL); \
    CHECK(q && (q->mask & 0xff) == (want), what ": modifiers %#x", q ? q->mask & 0xff : 0u); free(q); } while (0)
  LOCKS(0, "nothing is on at the start");
  send1(s, (bv_input){ .type = BV_IN_KEY, .code = 57, .value = 1 }); send1(s, (bv_input){ .type = BV_IN_KEY, .code = 57 }); LOCKS(2, "Caps Lock pressed");
  send1(s, (bv_input){ .type = BV_IN_RELEASE_ALL }); LOCKS(0, "the viewer left with Caps Lock on");
  send1(s, (bv_input){ .type = BV_IN_KEY, .code = 83, .value = 1 }); send1(s, (bv_input){ .type = BV_IN_KEY, .code = 83 });
  for (uint32_t h = 224; h < 228; h++) send1(s, (bv_input){ .type = BV_IN_KEY, .code = h, .value = 1 });
  LOCKS(0x5d, "Num Lock on; Ctrl, Shift, Alt and Super held"); send1(s, (bv_input){ .type = BV_IN_RELEASE_ALL }); LOCKS(0, "the viewer left with all of them");
  send1(s, (bv_input){ .type = BV_IN_LOCKS, .code = BV_LOCK_CAPS, .value = 3 }); LOCKS(2, "a viewer with Caps Lock on");
  send1(s, (bv_input){ .type = BV_IN_LOCKS, .code = 0, .value = 3 }); LOCKS(0, "and off");
  while (1) { xcb_generic_event_t *e = xcb_poll_for_event(c); if (!e) break; free(e); }
  send1(s, (bv_input){ .type = BV_IN_TEXT, .code = 0x20ac }); k = (void *)want(XCB_KEY_PRESS);
  if (k) { xcb_get_keyboard_mapping_reply_t *r = xcb_get_keyboard_mapping_reply(c, xcb_get_keyboard_mapping(c, k->detail, 1), NULL); CHECK(r && xcb_get_keyboard_mapping_keysyms(r)[0] == 0x010020ac, "typed a euro sign"); }
  else CHECK(0, "typed a euro sign");

  /* cursor */
  bv_cursor cu = { 0 }; n = bv_host_cursor(s, 1000, 0, &cu, buf, sizeof buf);
  CHECK(n >= 4 && cu.visible && abs(cu.x - vx) < 40, "cursor image %ux%u at %d,%d", cu.width, cu.height, cu.x, cu.y);
  while (bv_host_cursor(s, 50, cu.serial, &cu, buf, sizeof buf) > 0) {}
  send1(s, (bv_input){ .type = BV_IN_MOVE, .x = 15000, .y = 15000 }); n = bv_host_cursor(s, 1000, cu.serial, &cu, buf, sizeof buf);
  CHECK(n == 1 && abs(cu.x - 15000) < 60, "cursor move reported: %d at %d", n, cu.x);
  CHECK(bv_host_stream_stop(s) == 0 && bv_host_stream_next(s, 0, &f, buf, sizeof buf) == BV_E_GONE, "stop");
  bv_host_close(); printf("%d failed\n", bad); return bad != 0;
}
