/* Drives bv_hypr_host_* from the command line.
 *   list
 *   stream monitor|workspace ID [seconds] [WxH] [detached] [h264] [shot=FILE.ppm] [crash]
 *   point                      checks the pointer lands on the right pixel of every monitor; moves the real pointer
 *   keys ID "hid hid ..."      presses USB HID keys together on monitor ID, then releases them
 *   text ID "string"           types it on monitor ID
 *   mouse ID X Y               at X,Y (0-65535): each button, a drag, wheel and fine scrolling, on monitor ID
 *   wsinput ID                 the same plus keys, on hidden workspace ID
 *   rel ID X Y DX DY N [EVERY [abs]]  goes to X,Y and clicks, then N relative moves of DX,DY pixels, clicking after each EVERY;
 *                              abs clicks with a position, as an uncaptured viewer does
 *   locks ID                   Caps Lock and Num Lock must not outlive the viewer; presses them, so only on a test desktop
 *   cursor ID [seconds]        prints cursor updates */
#include "bloodvnc.h"
#include "bv_codec.h"
#include "bv_linux.h"
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>
BV_HOST_BACKEND(bv_hypr)

static uint8_t buf[32 << 20]; static double lat[100000], enc[100000];
static int cmp(const void *a, const void *b) { double d = *(double *)a - *(double *)b; return (d > 0) - (d < 0); }
static double cpu(void) { struct rusage u; getrusage(RUSAGE_SELF, &u); return (u.ru_utime.tv_sec + u.ru_stime.tv_sec) * 1e3 + (u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e3; }
static long rss(void) { long a, b = 0; FILE *f = fopen("/proc/self/statm", "r"); if (fscanf(f, "%ld %ld", &a, &b) != 2) b = 0; fclose(f); return b * 4; }
static int die(const char *what, int r) { uint8_t e[256]; int n = bv_last_error(e, sizeof e); printf("%s: %d %.*s\n", what, r, n > 0 ? n : 0, e); bv_hypr_host_close(); return 1; }
static int clampb(double v) { return v < 0 ? 0 : v > 255 ? 255 : (int)v; }
static void shot(const char *path, bvc_frame *p) {
  FILE *f = fopen(path, "wb"); if (!f) return;
  fprintf(f, "P6 %d %d 255\n", p->width, p->height);
  for (int y = 0; y < p->height; y++) for (int x = 0; x < p->width; x++) {
    double Y = 1.164 * (p->plane[0][y * p->stride[0] + x] - 16), u = p->plane[1][y / 2 * p->stride[1] + x / 2] - 128, v = p->plane[2][y / 2 * p->stride[2] + x / 2] - 128;
    uint8_t c[3] = { (uint8_t)clampb(Y + 1.793 * v), (uint8_t)clampb(Y - 0.213 * u - 0.533 * v), (uint8_t)clampb(Y + 2.112 * u) }; fwrite(c, 3, 1, f);
  }
  fclose(f);
}
static uint64_t start(int kind, long long id, uint32_t w, uint32_t h, uint32_t flags, uint32_t codecs) {
  bv_stream_config c = { .target_id = id, .target_kind = (uint32_t)kind, .flags = flags, .width = w, .height = h, .codecs = codecs }; uint64_t s = 0;
  int r = bv_hypr_host_stream_start(&c, &s); if (r < 0) exit(die("start", r));
  return s;
}
static int stream(int argc, char **argv) {
  int kind = !strcmp(argv[2], "monitor") ? BV_TARGET_MONITOR : BV_TARGET_WORKSPACE, crash = 0; double secs = argc > 4 ? atof(argv[4]) : 3; uint32_t w = 0, h = 0, flags = 0, codecs = 3; const char *pic = NULL;
  for (int i = 5; i < argc; i++) {
    if (sscanf(argv[i], "%ux%u", &w, &h) == 2) continue;
    if (!strcmp(argv[i], "detached")) flags = BV_STREAM_DETACHED; else if (!strcmp(argv[i], "h264")) codecs = BV_CODEC_H264; else if (!strcmp(argv[i], "crash")) crash = 1; else if (!strncmp(argv[i], "shot=", 5)) pic = argv[i] + 5;
  }
  uint64_t t0 = bv_now(), s = start(kind, atoll(argv[3]), w, h, flags, codecs), end = bv_now() + (uint64_t)(secs * 1e9), bytes = 0; int n = 0, r = 0, keys = 0, bad = 0; double first = 0, c0 = 0; bv_frame f = { 0 };
  bvc_decoder *d = NULL; bvc_frame p; int have = 0;
  while (bv_now() < end) {
    r = bv_hypr_host_stream_next(s, 200, &f, buf, sizeof buf); if (r < 0) return die("next", r);
    if (!r) continue;
    uint64_t t = bv_now(); if (!first) { first = (t - t0) / 1e6; c0 = cpu(); }
    if (n < 100000) { lat[n] = (t - f.capture_ns) / 1e6; enc[n] = f.encode_ns / 1e6; n++; }
    bytes += (uint64_t)r; keys += f.flags & BV_FRAME_KEY ? 1 : 0;
    if (pic) { /* decoding is only for the picture, so timings are taken without it */
      if (!d) d = bvc_dec_open(f.codec == BV_CODEC_HEVC, BVC_AUTO, NULL, NULL, 0);
      int k = bvc_dec_packet(d, buf, (size_t)r, 0, &p); have |= k == 1; bad += k < 0;
    }
  }
  double used = cpu() - c0;
  if (n) {
    qsort(lat, (size_t)n, sizeof *lat, cmp); qsort(enc, (size_t)n, sizeof *enc, cmp);
    printf("%ux%u %s: %d frames (%d key), %.1f fps, %.2f Mbit/s, first %.0f ms\ncapture to encoded ms: median %.2f, 95%% %.2f, worst %.2f; encode median %.2f\nhost CPU %.2f%% of one core, %ld MB resident, decode errors %d\n",
      f.width, f.height, f.codec == BV_CODEC_HEVC ? "HEVC" : "H.264", n, keys, n / secs, bytes * 8 / secs / 1e6, first, lat[n / 2], lat[n * 95 / 100], lat[n - 1], enc[n / 2], used / secs / 10, rss() / 1024, bad);
  } else puts("no frames");
  if (have && bvc_dec_download(d, &p) >= 0) shot(pic, &p);
  if (crash) { fflush(stdout); raise(SIGKILL); }
  bv_hypr_host_stream_stop(s); bvc_dec_close(d); return 0;
}
static int cursorpos(double *x, double *y) { FILE *f = popen("hyprctl cursorpos", "r"); int n = fscanf(f, "%lf, %lf", x, y); pclose(f); return n == 2; }
static int point(void) {
  int n = bv_hypr_host_sessions(buf, sizeof buf - 1), bad = 0; if (n < 0) return die("sessions", n);
  buf[n] = 0; char *copy = strdup((char *)buf), *p = strstr(copy, "\"monitors\":["), *e = strstr(copy, "],\"workspaces\"");
  while ((p = strstr(p + 1, "{\"id\":")) && p < e) {
    int id, tr; char name[64]; double x, y, w, h, sc, fx[] = { 0, .25, .5, .777, 1 };
    if (sscanf(p, "{\"id\":%d,\"name\":\"%63[^\"]\",\"x\":%lf,\"y\":%lf,\"width\":%lf,\"height\":%lf,\"scale\":%lf,\"transform\":%d", &id, name, &x, &y, &w, &h, &sc, &tr) != 8) return puts("FAIL parse"), 1;
    uint64_t s = start(BV_TARGET_MONITOR, id, 0, 0, 0, 3); bv_frame f; bv_hypr_host_stream_next(s, 1000, &f, buf, sizeof buf);
    double worst = 0;
    for (int i = 0; i < 25; i++) {
      double u = fx[i % 5], v = fx[i / 5], cx, cy; bv_input m = { .type = BV_IN_MOVE, .x = (int)lround(u * 65535), .y = (int)lround(v * 65535) };
      bv_hypr_host_input(s, &m, 1); usleep(30000); if (!cursorpos(&cx, &cy)) { bad++; continue; }
      double dx = fabs(cx - (x + floor(u * (w - 1) + .5) / sc)), dy = fabs(cy - (y + floor(v * (h - 1) + .5) / sc)); worst = fmax(worst, fmax(dx, dy));
    }
    printf("%s %s: at %.0f,%.0f %.0fx%.0f scale %.2f transform %d, 25 points, worst error %.1f px\n", worst <= 1 ? "ok  " : "FAIL", name, x, y, w, h, sc, tr, worst); bad += worst > 1;
    bv_hypr_host_stream_stop(s);
  }
  free(copy); return bad;
}
static int lock_is(const char *what, uint64_t s, bv_input e, int caps, int num) { /* sends e, then asks Hyprland about our keyboard */
  static char js[1 << 16]; char *k; size_t n = 0; int c = -1, m = -1; bv_hypr_host_input(s, &e, 1); usleep(300000);
  FILE *f = popen("hyprctl -j devices", "r"); if (f) { n = fread(js, 1, sizeof js - 1, f); pclose(f); } js[n] = 0;
  for (k = js; (k = strstr(k, "\"name\": \"hl-virtual-keyboard")); k++) {
    char *end = strchr(k, '}'), *a = strstr(k, "\"capsLock\": "), *b = strstr(k, "\"numLock\": ");
    if (a && b && end && a < end && b < end) { c = (c > 0) | (a[12] == 't'); m = (m > 0) | (b[11] == 't'); }
  }
  int ok = c == caps && m == num; printf("%s %s: caps %d num %d\n", ok ? "ok  " : "FAIL", what, c, m); return !ok;
}
static int locks(long long id) {
  uint64_t s = start(BV_TARGET_MONITOR, id, 0, 0, 0, 3); int bad = 0;
  bv_input caps = { .type = BV_IN_KEY, .code = 0x39, .value = 1 }, num = { .type = BV_IN_KEY, .code = 0x53, .value = 1 }, gone = { .type = BV_IN_RELEASE_ALL };
  bad += lock_is("nothing is on at the start", s, gone, 0, 0);
  bad += lock_is("Caps Lock pressed", s, caps, 1, 0);
  bad += lock_is("the viewer left", s, gone, 0, 0);
  bad += lock_is("Num Lock pressed", s, num, 0, 1);
  bad += lock_is("the viewer left", s, gone, 0, 0);
  bad += lock_is("a viewer with both on", s, (bv_input){ .type = BV_IN_LOCKS, .code = 3, .value = 3 }, 1, 1);
  bad += lock_is("and with Num Lock only", s, (bv_input){ .type = BV_IN_LOCKS, .code = 2, .value = 3 }, 0, 1);
  bad += lock_is("the viewer left", s, gone, 0, 0);
  bv_hypr_host_stream_stop(s); printf("%d failed\n", bad); return bad != 0;
}
int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0); int r = bv_hypr_host_open(); if (r < 0) return die("open", r);
  const char *c = argc > 1 ? argv[1] : "list"; r = 0;
  if (!strcmp(c, "list")) { int n = bv_hypr_host_sessions(buf, sizeof buf); if (n < 0) return die("sessions", n); printf("%.*s\n", n, buf); }
  else if (!strcmp(c, "stream") && argc > 3) r = stream(argc, argv);
  else if (!strcmp(c, "point")) r = point();
  else if (!strcmp(c, "locks") && argc > 2) r = locks(atoll(argv[2]));
  else if ((!strcmp(c, "keys") || !strcmp(c, "text")) && argc > 3) {
    uint64_t s = start(BV_TARGET_MONITOR, atoll(argv[2]), 0, 0, 0, 3); bv_input e[256]; size_t n = 0;
    if (*c == 't') for (char *p = argv[3]; *p && n < 256; p++) e[n++] = (bv_input){ .type = BV_IN_TEXT, .code = (uint8_t)*p };
    else { for (char *p = strtok(argv[3], " "); p && n < 255; p = strtok(NULL, " ")) e[n++] = (bv_input){ .type = BV_IN_KEY, .code = (uint32_t)strtoul(p, NULL, 0), .value = 1 }; }
    r = bv_hypr_host_input(s, e, n) < 0; usleep(100000); bv_input up = { .type = BV_IN_RELEASE_ALL }; bv_hypr_host_input(s, &up, 1); usleep(200000); bv_hypr_host_stream_stop(s);
  } else if ((!strcmp(c, "mouse") && argc > 4) || (!strcmp(c, "wsinput") && argc > 2)) {
    int ws = !strcmp(c, "wsinput"); uint64_t s = start(ws ? BV_TARGET_WORKSPACE : BV_TARGET_MONITOR, atoll(argv[2]), 0, 0, 0, 3); int x = ws ? 32768 : atoi(argv[3]), y = ws ? 32768 : atoi(argv[4]); bv_frame f; bv_hypr_host_stream_next(s, 1000, &f, buf, sizeof buf);
    /* With no mouse plugged in, apps only get a pointer once ours exists, and Hyprland first reports it at -1,-1. */
    bv_input near = { .type = BV_IN_MOVE, .x = x - 900, .y = y - 900 }; r = bv_hypr_host_input(s, &near, 1) < 0; usleep(300000);
    bv_input e[] = { { .type = BV_IN_MOVE, .x = x, .y = y },
      { .type = BV_IN_BUTTON, .code = 1, .value = 1, .x = x, .y = y }, { .type = BV_IN_BUTTON, .code = 1, .x = x, .y = y },
      { .type = BV_IN_BUTTON, .code = 2, .value = 1, .x = x, .y = y }, { .type = BV_IN_BUTTON, .code = 2, .x = x, .y = y },
      { .type = BV_IN_BUTTON, .code = 3, .value = 1, .x = x, .y = y }, { .type = BV_IN_BUTTON, .code = 3, .x = x, .y = y },
      { .type = BV_IN_BUTTON, .code = 1, .value = 1, .x = x, .y = y }, { .type = BV_IN_MOVE, .x = x + 1500, .y = y + 1500 }, { .type = BV_IN_MOVE, .x = x + 3000, .y = y + 3000 },
      { .type = BV_IN_BUTTON, .code = 1, .x = x + 3000, .y = y + 3000 },
      { .type = BV_IN_SCROLL, .y = 120 }, { .type = BV_IN_SCROLL, .y = -120 }, { .type = BV_IN_SCROLL, .x = 120 }, { .type = BV_IN_SCROLL, .y = 30 } };
    for (size_t i = 0; i < sizeof e / sizeof *e; i++) { r |= bv_hypr_host_input(s, e + i, 1) < 0; usleep(60000); }
    static const uint32_t hid[] = { 0x04, 0x1e, 0x28 }; /* a 1 enter */
    for (size_t i = 0; ws && i < 6; i++) { bv_input k = { .type = BV_IN_KEY, .code = hid[i / 2], .value = !(i & 1) }; r |= bv_hypr_host_input(s, &k, 1) < 0; usleep(40000); }
    bv_hypr_host_stream_stop(s);
  } else if (!strcmp(c, "rel") && argc > 7) {
    uint64_t s = start(BV_TARGET_MONITOR, atoll(argv[2]), 0, 0, 0, 3); int x = atoi(argv[3]), y = atoi(argv[4]), n = atoi(argv[7]), every = argc > 8 ? atoi(argv[8]) : 0, ab = argc > 9; bv_cursor k = { 0 }; bv_frame f;
    bv_hypr_host_stream_next(s, 1000, &f, buf, sizeof buf);
    bv_input go[] = { { .type = BV_IN_MOVE, .x = x - 900, .y = y }, { .type = BV_IN_MOVE, .x = x, .y = y }, { .type = BV_IN_BUTTON, .code = 1, .value = 1, .x = x, .y = y }, { .type = BV_IN_BUTTON, .code = 1, .x = x, .y = y } };
    for (int i = 0; i < 4; i++) { r |= bv_hypr_host_input(s, go + i, 1) < 0; usleep(200000); } sleep(1); puts("moving");
    bv_input w = { .type = BV_IN_KEY, .code = 0x1a, .value = 1 }; if (every) bv_hypr_host_input(s, &w, 1);
    for (int i = 1; i <= n; i++) {
      bv_input m = { .type = BV_IN_REL_MOVE, .x = (int32_t)lround(atof(argv[5]) * 65536), .y = (int32_t)lround(atof(argv[6]) * 65536) }; r |= bv_hypr_host_input(s, &m, 1) < 0;
      if (every && i % every == 0) for (int v = 1; v >= 0; v--) { bv_input at = { .type = BV_IN_MOVE, .x = x, .y = y }, b = { .type = BV_IN_BUTTON, .code = 1, .value = v, .flags = BV_IN_NO_POS }; if (ab) bv_hypr_host_input(s, &at, 1); bv_hypr_host_input(s, &b, 1); }
      bv_hypr_host_cursor(s, 4, k.serial, &k, buf, sizeof buf); usleep(1000);
    }
    for (int i = 0; i < 20; i++) bv_hypr_host_cursor(s, 20, k.serial, &k, buf, sizeof buf);
    printf("pointer now %d,%d visible %u\n", k.x, k.y, k.visible);
    if (every && getenv("LETGO")) { bv_input a = { .type = BV_IN_RELEASE_ALL }; bv_hypr_host_input(s, &a, 1); sleep(1); }
    else if (every) { /* leave W down, open the game's menu, move there, then let go of everything */
      for (int v = 1; v >= 0; v--) { bv_input esc = { .type = BV_IN_KEY, .code = 0x29, .value = v }; bv_hypr_host_input(s, &esc, 1); usleep(60000); }
      usleep(500000); char at[200]; FILE *q;
      for (int j = 0; j < 2; j++) {
        if ((q = popen("hyprctl cursorpos", "r"))) { if (fgets(at, sizeof at, q)) printf("menu pointer %s", at); pclose(q); }
        for (int i = 0; i < 100 && !j; i++) { bv_input m = { .type = BV_IN_REL_MOVE, .x = 2 << 16, .y = 1 << 16 }; bv_hypr_host_input(s, &m, 1); usleep(2000); }
        for (int i = 0; i < 10; i++) bv_hypr_host_cursor(s, 20, k.serial, &k, buf, sizeof buf);
        printf("  reported visible %u\n", k.visible);
      }
    }
    bv_input up = { .type = BV_IN_RELEASE_ALL }; bv_hypr_host_input(s, &up, 1); usleep(200000); bv_hypr_host_stream_stop(s);
  } else if (!strcmp(c, "features") && argc > 3) { /* features MONITOR SECONDS: prints each change */
    uint64_t s = start(BV_TARGET_MONITOR, atoll(argv[2]), 0, 0, 0, 3), t0 = bv_now(), end = t0 + (uint64_t)(atof(argv[3]) * 1e9); int was = -9;
    while (bv_now() < end) { int f = bv_hypr_host_features(s); if (f != was) printf("%.1f s: features %d\n", (bv_now() - t0) / 1e9, was = f); fflush(stdout); bv_hypr_host_sessions_wait(250); }
    bv_hypr_host_stream_stop(s); printf("after stop: features %d\n", bv_hypr_host_features(s));
  } else if (!strcmp(c, "cursor") && argc > 2) {
    uint64_t s = start(BV_TARGET_MONITOR, atoll(argv[2]), 0, 0, 0, 3), known = 0, end = bv_now() + (uint64_t)((argc > 3 ? atof(argv[3]) : 2) * 1e9); bv_cursor k;
    while (bv_now() < end) { int n = bv_hypr_host_cursor(s, 200, known, &k, buf, sizeof buf); if (n < 0) return die("cursor", n); if (n) printf("%d serial %llu at %d,%d visible %u %ux%u hot %u,%u\n", n, (unsigned long long)k.serial, k.x, k.y, k.visible, k.width, k.height, k.hot_x, k.hot_y); if (n > 1) known = k.serial; }
    bv_hypr_host_stream_stop(s);
  } else { puts("see the top of hypr_host_test.c"); r = 2; }
  bv_hypr_host_close(); return r;
}
