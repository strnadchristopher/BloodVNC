/* X11 host: damage-driven MIT-SHM capture, XTEST input, XFIXES cursor, RandR monitors.
 * Each blocking call sleeps on its own X connection, so threads never wait for each other. */
#include "bv_codec.h"
#include "bv_linux.h"
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/shm.h>
#include <unistd.h>
#include <xcb/damage.h>
#include <xcb/randr.h>
#include <xcb/shm.h>
#include <xcb/xcb.h>
#include <xcb/xcbext.h>
#include <xcb/xfixes.h>
#include <xcb/xinput.h>
#include <xcb/xtest.h>

BV_HOST_BACKEND(bv_x11)

#define MAX_MON 16
#define MAX_STREAM 8
#define SPARE 8

typedef struct { int64_t id; char name[64]; int x, y, w, h, primary, transform; double hz; } monitor;
typedef struct { xcb_connection_t *c; xcb_screen_t *scr; xcb_window_t root; } conn;

typedef struct {
  uint64_t id;
  int refs, closing; /* under `lock` */
  bv_stream_config cfg;
  _Atomic int rx, ry, rw, rh; /* target rectangle in root coordinates */
  int wake;
  atomic_int want_key, stop;
  _Atomic uint32_t kbps, fps;
  pthread_mutex_t cap_lock, cur_lock;
  /* capture */
  conn x; uint8_t dmg_ev, rr_ev; xcb_damage_damage_t dmg; xcb_xfixes_region_t region;
  xcb_shm_seg_t seg; uint8_t *px;
  bvc_encoder *enc; int dirty, resized, y0, y1; uint32_t cur_kbps;
  uint64_t next_id, last_ns; bv_frame pend; bvc_packet pkt; int has_pend;
  /* cursor */
  conn k; uint8_t fix_ev, xi_op; bv_cursor last; int have_cursor;
} stream;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER, in_lock = PTHREAD_MUTEX_INITIALIZER, ses_lock = PTHREAD_MUTEX_INITIALIZER;
static stream *streams[MAX_STREAM];
static uint64_t next_stream = 1;
static conn in, ses; static uint8_t ses_ev; static int ses_wake = -1;
static uint8_t held[32], held_btn; static int wheel_x, wheel_y, rel_x, rel_y;
static xcb_keycode_t spare[SPARE]; static uint32_t spare_cp[SPARE]; static int nspare, spare_at;

static int dial(conn *o) {
  int n = 0;
  o->c = xcb_connect(NULL, &n);
  if (xcb_connection_has_error(o->c)) { xcb_disconnect(o->c); o->c = NULL; return bv_set_error(BV_E_FAIL, "can't reach the X server"); }
  xcb_screen_iterator_t it = xcb_setup_roots_iterator(xcb_get_setup(o->c));
  while (n-- && it.rem > 1) xcb_screen_next(&it);
  o->scr = it.data; o->root = it.data->root;
  return 0;
}
static void hang_up(conn *o) { if (o->c) xcb_disconnect(o->c); o->c = NULL; }
/* By name: the extension tables XCB exports are data, which the run-time stubs can't forward. */
static int ext(conn *o, const char *name, uint8_t *event, uint8_t *opcode) {
  xcb_query_extension_reply_t *r = xcb_query_extension_reply(o->c, xcb_query_extension(o->c, (uint16_t)strlen(name), name), NULL);
  int ok = r && r->present;
  if (ok && event) *event = r->first_event;
  if (ok && opcode) *opcode = r->major_opcode;
  free(r);
  return ok;
}

/* Sleeps until the X connection or `wake` has something. 0 timeout, 1 ready, -1 connection lost. */
static int nap(conn *o, int wake, int64_t ms) {
  struct pollfd p[2] = { { xcb_get_file_descriptor(o->c), POLLIN, 0 }, { wake, POLLIN, 0 } };
  xcb_flush(o->c);
  if (xcb_connection_has_error(o->c)) return -1;
  int r = poll(p, wake >= 0 ? 2 : 1, ms > 0x7fffffff ? 0x7fffffff : (int)ms);
  if (r > 0 && p[1].revents) { uint64_t v; if (read(wake, &v, 8) < 0 && errno != EAGAIN) return -1; }
  return r < 0 ? (errno == EINTR ? 1 : -1) : r > 0;
}
static int64_t ms_left(uint64_t end) { uint64_t n = bv_now(); return n >= end ? 0 : (int64_t)((end - n + 999999) / 1000000); }

/* ---- monitors ---- */
static int monitors(conn *o, monitor *m) {
  xcb_randr_get_monitors_reply_t *r = xcb_randr_get_monitors_reply(o->c, xcb_randr_get_monitors(o->c, o->root, 1), NULL);
  xcb_randr_get_screen_resources_current_reply_t *res =
      xcb_randr_get_screen_resources_current_reply(o->c, xcb_randr_get_screen_resources_current(o->c, o->root), NULL);
  int n = 0;
  if (r) for (xcb_randr_monitor_info_iterator_t it = xcb_randr_get_monitors_monitors_iterator(r); it.rem && n < MAX_MON; xcb_randr_monitor_info_next(&it)) {
    monitor *q = &m[n++];
    *q = (monitor){ .id = it.data->name, .x = it.data->x, .y = it.data->y, .w = it.data->width, .h = it.data->height, .primary = it.data->primary, .hz = 60 };
    xcb_get_atom_name_reply_t *a = xcb_get_atom_name_reply(o->c, xcb_get_atom_name(o->c, it.data->name), NULL);
    if (a) {
      int len = xcb_get_atom_name_name_length(a), k = 0; const char *s = xcb_get_atom_name_name(a);
      for (int i = 0; i < len && k < 63; i++) if (s[i] >= ' ' && s[i] != '"' && s[i] != '\\' && (unsigned char)s[i] < 127) q->name[k++] = s[i];
      free(a);
    }
    if (!res || !it.data->nOutput) continue;
    xcb_randr_get_output_info_reply_t *oi = xcb_randr_get_output_info_reply(o->c, xcb_randr_get_output_info(o->c, xcb_randr_monitor_info_outputs(it.data)[0], res->config_timestamp), NULL);
    xcb_randr_get_crtc_info_reply_t *ci = oi && oi->crtc ? xcb_randr_get_crtc_info_reply(o->c, xcb_randr_get_crtc_info(o->c, oi->crtc, res->config_timestamp), NULL) : NULL;
    if (ci) {
      for (int t = 0; t < 4; t++) if (ci->rotation & (1 << t)) q->transform = t;
      xcb_randr_mode_info_t *mi = xcb_randr_get_screen_resources_current_modes(res);
      for (int i = 0; i < res->num_modes; i++)
        if (mi[i].id == ci->mode && mi[i].htotal && mi[i].vtotal && mi[i].dot_clock) q->hz = (double)mi[i].dot_clock / ((double)mi[i].htotal * mi[i].vtotal);
    }
    free(ci); free(oi);
  }
  free(r); free(res);
  if (!n) {
    xcb_get_geometry_reply_t *g = xcb_get_geometry_reply(o->c, xcb_get_geometry(o->c, o->root), NULL);
    if (g) { m[n++] = (monitor){ .id = 1, .name = "Screen", .w = g->width, .h = g->height, .primary = 1, .hz = 60 }; free(g); }
  }
  return n;
}

/* ---- open, sessions ---- */
void bv_x11_host_close(void) {
  uint64_t ids[MAX_STREAM]; int n = 0;
  pthread_mutex_lock(&lock);
  for (int i = 0; i < MAX_STREAM; i++) if (streams[i]) ids[n++] = streams[i]->id;
  pthread_mutex_unlock(&lock);
  while (n) bv_x11_host_stream_stop(ids[--n]);
  if (ses_wake >= 0) { uint64_t v = 1; if (write(ses_wake, &v, 8) < 0) {} }
  pthread_mutex_lock(&ses_lock); hang_up(&ses); if (ses_wake >= 0) close(ses_wake); ses_wake = -1; pthread_mutex_unlock(&ses_lock);
  pthread_mutex_lock(&in_lock); hang_up(&in); nspare = 0; pthread_mutex_unlock(&in_lock);
}

static void locks_open(void);
static void find_spares(void) {
  const xcb_setup_t *s = xcb_get_setup(in.c);
  xcb_get_keyboard_mapping_reply_t *r = xcb_get_keyboard_mapping_reply(in.c, xcb_get_keyboard_mapping(in.c, s->min_keycode, s->max_keycode - s->min_keycode + 1), NULL);
  if (!r) return;
  xcb_keysym_t *k = xcb_get_keyboard_mapping_keysyms(r); int per = r->keysyms_per_keycode;
  for (int kc = s->max_keycode; kc >= s->min_keycode && nspare < SPARE; kc--) {
    int used = 0;
    for (int i = 0; i < per; i++) used |= k[(kc - s->min_keycode) * per + i] != 0;
    if (!used) { spare[nspare] = (xcb_keycode_t)kc; spare_cp[nspare++] = 0; }
  }
  free(r);
}

int32_t bv_x11_host_open(void) {
  const char *lacks = !bv_dl_xcb() ? "libxcb" : !bv_dl_xcb_shm() ? "libxcb-shm" : !bv_dl_xcb_damage() ? "libxcb-damage"
    : !bv_dl_xcb_xfixes() ? "libxcb-xfixes" : !bv_dl_xcb_randr() ? "libxcb-randr" : !bv_dl_xcb_xtest() ? "libxcb-xtest" : NULL;
  if (lacks) return bv_set_error(BV_E_UNSUPPORTED, "%s isn't installed", lacks);
  if (dial(&in) < 0) return BV_E_FAIL;
  if (dial(&ses) < 0) { hang_up(&in); return BV_E_FAIL; }
  static const char *const need[] = { "XTEST", "DAMAGE", "XFIXES", "MIT-SHM", "RANDR" };
  for (int i = 0; i < 5; i++)
    if (!ext(&in, need[i], NULL, NULL)) { hang_up(&in); hang_up(&ses); return bv_set_error(BV_E_UNSUPPORTED, "the X server lacks the %s extension", need[i]); }
  if (in.scr->root_depth != 24 && in.scr->root_depth != 32) { hang_up(&in); hang_up(&ses); return bv_set_error(BV_E_UNSUPPORTED, "only 24-bit X screens work"); }
  find_spares();
  locks_open();
  ext(&ses, "RANDR", &ses_ev, NULL);
  free(xcb_randr_query_version_reply(ses.c, xcb_randr_query_version(ses.c, 1, 5), NULL));
  free(xcb_randr_query_version_reply(in.c, xcb_randr_query_version(in.c, 1, 5), NULL));
  xcb_randr_select_input(ses.c, ses.root, XCB_RANDR_NOTIFY_MASK_SCREEN_CHANGE | XCB_RANDR_NOTIFY_MASK_CRTC_CHANGE | XCB_RANDR_NOTIFY_MASK_OUTPUT_CHANGE);
  xcb_flush(ses.c);
  ses_wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  return 0;
}

int32_t bv_x11_host_sessions(uint8_t *buf, size_t cap) {
  monitor m[MAX_MON]; char s[8192]; int n, k;
  pthread_mutex_lock(&in_lock);
  n = in.c ? monitors(&in, m) : 0;
  pthread_mutex_unlock(&in_lock);
  if (!n) return bv_set_error(BV_E_GONE, "the X server went away");
  k = snprintf(s, sizeof s, "{\"backend\":\"x11\",\"state\":\"ready\",\"monitors\":[");
  for (int i = 0; i < n; i++)
    k += snprintf(s + k, sizeof s - k, "%s{\"id\":%lld,\"name\":\"%s\",\"x\":%d,\"y\":%d,\"width\":%d,\"height\":%d,\"scale\":1.0,\"transform\":%d,\"refresh\":%.0f,\"primary\":%s}",
                  i ? "," : "", (long long)m[i].id, m[i].name, m[i].x, m[i].y, m[i].w, m[i].h, m[i].transform, m[i].hz, m[i].primary ? "true" : "false");
  k += snprintf(s + k, sizeof s - k, "],\"workspaces\":[]}");
  return bv_put(buf, cap, s, k);
}

int32_t bv_x11_host_sessions_wait(uint32_t ms) {
  uint64_t end = bv_now() + ms * 1000000ull; int32_t r = 0;
  pthread_mutex_lock(&ses_lock);
  while (ses.c && !r) {
    xcb_generic_event_t *e;
    while ((e = xcb_poll_for_event(ses.c))) { int t = e->response_type & 0x7f; if (t == ses_ev || t == ses_ev + 1) r = 1; free(e); }
    int64_t left = ms_left(end);
    if (r || !left) break;
    if (nap(&ses, ses_wake, left) < 0) r = BV_E_GONE;
  }
  pthread_mutex_unlock(&ses_lock);
  return r;
}

/* ---- streams ---- */
static stream *hold(uint64_t id) {
  stream *s = NULL;
  pthread_mutex_lock(&lock);
  for (int i = 0; i < MAX_STREAM; i++) if (streams[i] && streams[i]->id == id && !streams[i]->closing) { s = streams[i]; s->refs++; }
  pthread_mutex_unlock(&lock);
  if (!s) bv_set_error(BV_E_GONE, "no such stream");
  return s;
}
static void destroy(stream *s) {
  bvc_enc_close(s->enc);
  if (s->px) shmdt(s->px);
  hang_up(&s->x); hang_up(&s->k);
  if (s->wake >= 0) close(s->wake);
  pthread_mutex_destroy(&s->cap_lock); pthread_mutex_destroy(&s->cur_lock);
  free(s);
}
static void release(stream *s) {
  pthread_mutex_lock(&lock);
  int gone = --s->refs == 0;
  if (gone) for (int i = 0; i < MAX_STREAM; i++) if (streams[i] == s) streams[i] = NULL;
  pthread_mutex_unlock(&lock);
  if (gone) destroy(s);
}

/* Finds the target's rectangle. 1 when it moved or resized. */
static int locate(stream *s) {
  int x = 0, y = 0, w = 0, h = 0; double hz = 60;
  monitor m[MAX_MON]; int n = monitors(&s->x, m);
  xcb_get_geometry_reply_t *g = xcb_get_geometry_reply(s->x.c, xcb_get_geometry(s->x.c, s->x.root), NULL);
  if (!g) return bv_set_error(BV_E_GONE, "the X server went away");
  int W = g->width, H = g->height; free(g);
  if (s->cfg.target_kind == BV_TARGET_DESKTOP) { w = W; h = H; for (int i = 0; i < n; i++) if (m[i].hz > hz) hz = m[i].hz; }
  else for (int i = 0; i < n; i++) if (m[i].id == s->cfg.target_id) { x = m[i].x; y = m[i].y; w = m[i].w; h = m[i].h; hz = m[i].hz; }
  /* During a mode change a monitor can briefly stick out of the root window. */
  if (x < 0) { w += x; x = 0; } if (y < 0) { h += y; y = 0; }
  if (x + w > W) w = W - x; if (y + h > H) h = H - y;
  w &= ~1; h &= ~1;
  if (w < 16 || h < 16) return bv_set_error(BV_E_GONE, "that monitor is gone");
  if (!s->cfg.max_fps) s->fps = (uint32_t)(hz + 0.5);
  if (x == s->rx && y == s->ry && w == s->rw && h == s->rh) return 0;
  s->rx = x; s->ry = y; s->rw = w; s->rh = h;
  return 1;
}

static int open_encoder(stream *s) {
  int w = s->rw, h = s->rh; char err[200] = "";
  double kx = s->cfg.width ? (double)s->cfg.width / w : 1, ky = s->cfg.height ? (double)s->cfg.height / h : 1, k = kx < ky ? kx : ky;
  if (k < 1) { w = (int)(w * k + 0.5) & ~1; h = (int)(h * k + 0.5) & ~1; }
  if (w < 16) w = 16;
  if (h < 16) h = 16;
  bvc_enc_config c = { .width = w, .height = h, .fps = (int)s->fps, .kbps = (int)s->kbps };
  bvc_enc_close(s->enc); s->enc = bvc_enc_best(&c, s->cfg.codecs, err, sizeof err);
  if (!s->enc) return bv_set_error(BV_E_UNSUPPORTED, "no encoder for this client: %s", err);
  s->cur_kbps = s->kbps; s->pend.width = w; s->pend.height = h; s->has_pend = 0;
  return 0;
}

static int map_pixels(stream *s) {
  if (s->px) { xcb_shm_detach(s->x.c, s->seg); shmdt(s->px); s->px = NULL; }
  int id = shmget(IPC_PRIVATE, (size_t)s->rw * s->rh * 4, IPC_CREAT | 0600);
  if (id < 0) return bv_set_error(BV_E_FAIL, "no shared memory: %s", strerror(errno));
  void *p = shmat(id, NULL, 0);
  s->seg = xcb_generate_id(s->x.c);
  xcb_generic_error_t *e = xcb_request_check(s->x.c, xcb_shm_attach_checked(s->x.c, s->seg, id, 0));
  shmctl(id, IPC_RMID, NULL); /* goes away with the last user, even after a crash */
  if (p != (void *)-1) s->px = p;
  if (e || !s->px) { free(e); return bv_set_error(BV_E_UNSUPPORTED, "the X server can't share memory with us"); }
  s->y0 = 0; s->y1 = s->rh; s->dirty = 1;
  return 0;
}

int32_t bv_x11_host_stream_start(const bv_stream_config *cfg, uint64_t *out) {
  if (cfg->target_kind != BV_TARGET_DESKTOP && cfg->target_kind != BV_TARGET_MONITOR) return bv_set_error(BV_E_UNSUPPORTED, "X11 shares monitors or the whole desktop");
  stream *s = calloc(1, sizeof *s); int32_t r;
  if (!s) return BV_E_FAIL;
  s->cfg = *cfg; s->refs = 1; s->next_id = 1; s->kbps = cfg->bitrate_kbps; s->fps = cfg->max_fps ? cfg->max_fps : 60;
  s->wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  pthread_mutex_init(&s->cap_lock, NULL); pthread_mutex_init(&s->cur_lock, NULL);
  if ((r = dial(&s->x)) < 0 || (r = dial(&s->k)) < 0) { destroy(s); return r; }
  free(xcb_damage_query_version_reply(s->x.c, xcb_damage_query_version(s->x.c, 1, 1), NULL));
  free(xcb_xfixes_query_version_reply(s->x.c, xcb_xfixes_query_version(s->x.c, 5, 0), NULL));
  free(xcb_randr_query_version_reply(s->x.c, xcb_randr_query_version(s->x.c, 1, 5), NULL));
  ext(&s->x, "DAMAGE", &s->dmg_ev, NULL); ext(&s->x, "RANDR", &s->rr_ev, NULL);
  xcb_randr_select_input(s->x.c, s->x.root, XCB_RANDR_NOTIFY_MASK_SCREEN_CHANGE | XCB_RANDR_NOTIFY_MASK_CRTC_CHANGE);
  s->dmg = xcb_generate_id(s->x.c); s->region = xcb_generate_id(s->x.c);
  xcb_damage_create(s->x.c, s->dmg, s->x.root, XCB_DAMAGE_REPORT_LEVEL_NON_EMPTY);
  xcb_xfixes_create_region(s->x.c, s->region, 0, NULL);
  if ((r = locate(s)) < 0 || (r = map_pixels(s)) < 0 || (r = open_encoder(s)) < 0) { destroy(s); return r; }

  free(xcb_xfixes_query_version_reply(s->k.c, xcb_xfixes_query_version(s->k.c, 5, 0), NULL));
  ext(&s->k, "XFIXES", &s->fix_ev, NULL);
  xcb_xfixes_select_cursor_input(s->k.c, s->k.root, XCB_XFIXES_CURSOR_NOTIFY_MASK_DISPLAY_CURSOR);
  if (bv_dl_xcb_xinput() && ext(&s->k, "XInputExtension", NULL, &s->xi_op)) {
    free(xcb_input_xi_query_version_reply(s->k.c, xcb_input_xi_query_version(s->k.c, 2, 2), NULL));
    struct { xcb_input_event_mask_t h; uint32_t m; } mask = { { XCB_INPUT_DEVICE_ALL_MASTER, 1 }, XCB_INPUT_XI_EVENT_MASK_RAW_MOTION };
    xcb_input_xi_select_events(s->k.c, s->k.root, 1, &mask.h);
  }
  xcb_flush(s->k.c); xcb_flush(s->x.c);
  pthread_mutex_lock(&lock);
  int i = 0; while (i < MAX_STREAM && streams[i]) i++;
  if (i < MAX_STREAM) { s->id = next_stream++; streams[i] = s; *out = s->id; }
  pthread_mutex_unlock(&lock);
  if (i == MAX_STREAM) { destroy(s); return bv_set_error(BV_E_FAIL, "too many streams"); }
  return 0;
}

static int take_events(stream *s) {
  xcb_generic_event_t *e; int moved = 0, damaged = 0;
  while ((e = xcb_poll_for_event(s->x.c))) {
    int t = e->response_type & 0x7f;
    if (t == s->dmg_ev + XCB_DAMAGE_NOTIFY) damaged = 1;
    else if (t == s->rr_ev || t == s->rr_ev + 1) moved = 1;
    free(e);
  }
  if (xcb_connection_has_error(s->x.c)) return bv_set_error(BV_E_GONE, "the X server went away");
  if (moved) {
    int r = locate(s);
    if (r < 0) return r;
    if (r) { if ((r = map_pixels(s)) < 0 || (r = open_encoder(s)) < 0) return r; s->resized = 1; }
  }
  if (damaged) {
    xcb_damage_subtract(s->x.c, s->dmg, XCB_NONE, s->region);
    xcb_xfixes_fetch_region_reply_t *f = xcb_xfixes_fetch_region_reply(s->x.c, xcb_xfixes_fetch_region(s->x.c, s->region), NULL);
    if (f) {
      xcb_rectangle_t *q = xcb_xfixes_fetch_region_rectangles(f);
      for (int i = 0, n = xcb_xfixes_fetch_region_rectangles_length(f); i < n; i++) {
        int a = q[i].y - s->ry, b = a + q[i].height;
        if (q[i].x >= s->rx + s->rw || q[i].x + q[i].width <= s->rx) continue;
        if (a < 0) a = 0;
        if (b > s->rh) b = s->rh;
        if (a >= b) continue;
        if (!s->dirty) { s->y0 = a; s->y1 = b; s->dirty = 1; }
        else { if (a < s->y0) s->y0 = a; if (b > s->y1) s->y1 = b; }
      }
      free(f);
    }
  }
  return 0;
}

static int32_t capture(stream *s, uint32_t ms, bv_frame *info, uint8_t *buf, size_t cap) {
  uint64_t end = bv_now() + ms * 1000000ull;
  while (!s->has_pend) {
    int r = take_events(s);
    if (r < 0) return r;
    if (s->stop) return bv_set_error(BV_E_GONE, "the stream was stopped");
    if (s->kbps != s->cur_kbps && s->enc) { bvc_enc_set_rate(s->enc, (int)s->kbps, 0); s->cur_kbps = s->kbps; }
    uint64_t now = bv_now(), due = s->last_ns + 1000000000ull / (s->fps ? s->fps : 60);
    int work = s->dirty || s->want_key;
    if (!work || now < due) {
      int64_t left = ms_left(end), wait = work ? ms_left(due) : left;
      if (!left) return 0;
      if (nap(&s->x, s->wake, wait < left ? wait : left) < 0) return bv_set_error(BV_E_GONE, "the X server went away");
      if (work && bv_now() < due) usleep((useconds_t)((due - bv_now()) / 1000)); /* events keep arriving: don't spin on them */
      continue;
    }
    int key = atomic_exchange(&s->want_key, 0); uint64_t t0 = bv_now();
    if (s->dirty) {
      /* Full-width bands land in place in the shared picture, so nothing is copied twice. */
      int y = s->y0, h = s->y1 - s->y0; xcb_generic_error_t *e = NULL;
      free(xcb_shm_get_image_reply(s->x.c, xcb_shm_get_image(s->x.c, s->x.root, (int16_t)s->rx, (int16_t)(s->ry + y), (uint16_t)s->rw, (uint16_t)h, ~0u,
                                   XCB_IMAGE_FORMAT_Z_PIXMAP, s->seg, (uint32_t)((size_t)y * s->rw * 4)), &e));
      if (e || xcb_connection_has_error(s->x.c)) { /* the screen changed size under us; the RandR event follows */
        free(e); if (key) s->want_key = 1;
        s->last_ns = bv_now();
        if (xcb_connection_has_error(s->x.c)) return bv_set_error(BV_E_GONE, "the X server went away");
        r = locate(s); if (r < 0) return r;
        if (r) { if ((r = map_pixels(s)) < 0 || (r = open_encoder(s)) < 0) return r; s->resized = 1; }
        continue;
      }
      bvc_rect d = { 0, y, s->rw, h };
      r = bvc_enc_pixels(s->enc, s->px, s->rw * 4, s->rw, s->rh, &d, 1, (int64_t)(t0 / 1000), key, &s->pkt);
      s->dirty = 0;
    } else r = bvc_enc_repeat(s->enc, (int64_t)(t0 / 1000), key, &s->pkt);
    s->last_ns = t0;
    if (r < 0) { /* a GPU reset, for example: start the encoder over once */
      if ((r = open_encoder(s)) < 0) return r;
      s->y0 = 0; s->y1 = s->rh; s->dirty = 1;
      if (bvc_enc_pixels(s->enc, s->px, s->rw * 4, s->rw, s->rh, NULL, 0, (int64_t)(t0 / 1000), 1, &s->pkt) < 0) return bv_set_error(BV_E_FAIL, "encoding failed");
      s->dirty = 0;
    }
    s->pend.id = s->next_id; s->pend.capture_ns = t0; s->pend.encode_ns = bv_now() - t0; s->pend.codec = s->pkt.codec;
    s->pend.ref_id_lo = s->pkt.key ? 0 : (uint32_t)(s->next_id - 1);
    s->pend.flags = (s->pkt.key ? BV_FRAME_KEY : 0) | (s->resized ? BV_FRAME_RESIZED : 0);
    s->has_pend = 1; s->next_id++;
  }
  if (s->pkt.size > cap) return BV_E_SPACE;
  memcpy(buf, s->pkt.data, s->pkt.size);
  *info = s->pend; s->has_pend = 0; s->resized = 0;
  return (int32_t)s->pkt.size;
}

int32_t bv_x11_host_stream_next(uint64_t id, uint32_t ms, bv_frame *info, uint8_t *buf, size_t cap) {
  stream *s = hold(id);
  if (!s) return BV_E_GONE;
  pthread_mutex_lock(&s->cap_lock);
  int32_t r = capture(s, ms, info, buf, cap);
  pthread_mutex_unlock(&s->cap_lock);
  release(s);
  return r;
}
static void wake(stream *s) { uint64_t v = 1; if (write(s->wake, &v, 8) < 0) {} }
int32_t bv_x11_host_stream_recover(uint64_t id, uint64_t good) {
  stream *s = hold(id); if (!s) return BV_E_GONE;
  s->want_key = 1; wake(s); release(s); return 0;
}
int32_t bv_x11_host_stream_tune(uint64_t id, uint32_t kbps, uint32_t fps) {
  stream *s = hold(id); if (!s) return BV_E_GONE;
  if (kbps) s->kbps = kbps;
  if (fps) { s->fps = fps; s->cfg.max_fps = fps; }
  release(s); return 0;
}
int32_t bv_x11_host_stream_stop(uint64_t id) {
  stream *s = hold(id); if (!s) return BV_E_GONE;
  pthread_mutex_lock(&lock); int first = !s->closing; s->closing = 1; pthread_mutex_unlock(&lock);
  s->stop = 1; wake(s);
  if (first) { bv_input e = { .type = BV_IN_RELEASE_ALL }; pthread_mutex_lock(&lock); s->refs--; pthread_mutex_unlock(&lock);
    int others = 0; pthread_mutex_lock(&lock); for (int i = 0; i < MAX_STREAM; i++) others += streams[i] && !streams[i]->closing; pthread_mutex_unlock(&lock);
    if (!others) bv_x11_host_input(0, &e, 1); }
  release(s);
  return 0;
}

/* ---- cursor ---- */
static int32_t cursor(stream *s, uint32_t ms, uint64_t known, bv_cursor *info, uint8_t *buf, size_t cap) {
  uint64_t end = bv_now() + ms * 1000000ull;
  for (;;) {
    xcb_generic_event_t *e; int look = !s->have_cursor || known != s->last.serial;
    while ((e = xcb_poll_for_event(s->k.c))) {
      int t = e->response_type & 0x7f;
      look |= (t == s->fix_ev + XCB_XFIXES_CURSOR_NOTIFY) || (t == XCB_GE_GENERIC && ((xcb_ge_generic_event_t *)e)->extension == s->xi_op);
      free(e);
    }
    if (s->stop) return bv_set_error(BV_E_GONE, "the stream was stopped");
    if (look) {
      xcb_xfixes_get_cursor_image_reply_t *c = xcb_xfixes_get_cursor_image_reply(s->k.c, xcb_xfixes_get_cursor_image(s->k.c), NULL);
      if (!c) return bv_set_error(BV_E_GONE, "the X server went away");
      int n = c->width * c->height, dx = c->x - s->rx, dy = c->y - s->ry, w = s->rw, h = s->rh;
      uint32_t *p = xcb_xfixes_get_cursor_image_cursor_image(c), seen = 0;
      for (int i = 0; i < n; i++) seen |= p[i];
      bv_cursor o = { .serial = (uint64_t)c->cursor_serial + 1, .visible = seen >> 24 && dx >= 0 && dy >= 0 && dx < w && dy < h,
                      .width = c->width, .height = c->height, .hot_x = c->xhot, .hot_y = c->yhot };
      o.x = dx < 0 ? 0 : dx >= w ? 65535 : (int32_t)((dx * 65535ll + (w - 1) / 2) / (w - 1));
      o.y = dy < 0 ? 0 : dy >= h ? 65535 : (int32_t)((dy * 65535ll + (h - 1) / 2) / (h - 1));
      int32_t r = 0;
      if (o.serial != known) { if ((size_t)n * 4 > cap) r = BV_E_SPACE; else { memcpy(buf, p, (size_t)n * 4); r = n * 4; } }
      else if (!s->have_cursor || o.x != s->last.x || o.y != s->last.y || o.visible != s->last.visible) r = 1;
      free(c);
      if (r) { *info = o; if (r > 0) { s->last = o; s->have_cursor = 1; } return r; }
    }
    int64_t left = ms_left(end);
    if (!left) return 0;
    /* The wake fd belongs to the capture thread; look at `stop` at least twice a second. */
    if (nap(&s->k, -1, left > 500 ? 500 : left) < 0) return bv_set_error(BV_E_GONE, "the X server went away");
  }
}
int32_t bv_x11_host_cursor(uint64_t id, uint32_t ms, uint64_t known, bv_cursor *info, uint8_t *buf, size_t cap) {
  stream *s = hold(id);
  if (!s) return BV_E_GONE;
  pthread_mutex_lock(&s->cur_lock);
  int32_t r = cursor(s, ms, known, info, buf, cap);
  pthread_mutex_unlock(&s->cur_lock);
  release(s);
  return r;
}

/* ---- input ---- */
static void fake(uint8_t type, uint8_t detail, int x, int y) { xcb_test_fake_input(in.c, type, detail, 0, in.root, (int16_t)x, (int16_t)y, 0); }
static void click(int b) { fake(XCB_BUTTON_PRESS, (uint8_t)b, 0, 0); fake(XCB_BUTTON_RELEASE, (uint8_t)b, 0, 0); }

static void type_char(uint32_t cp) {
  if (!nspare || cp < 0x20 || cp > 0x10ffff) return;
  xcb_keysym_t sym = cp < 0x7f || (cp >= 0xa0 && cp < 0x100) ? cp : 0x01000000 | cp;
  int i = 0; while (i < nspare && spare_cp[i] != cp) i++;
  if (i == nspare) {
    i = spare_at++ % nspare; spare_cp[i] = cp;
    xcb_keysym_t two[2] = { sym, sym };
    free(xcb_request_check(in.c, xcb_change_keyboard_mapping_checked(in.c, 1, spare[i], 2, two)));
    usleep(12000); /* apps reread the keymap when they get the notice, not when we send the key */
  }
  fake(XCB_KEY_PRESS, spare[i], 0, 0); fake(XCB_KEY_RELEASE, spare[i], 0, 0);
}

/* ---- locks. Everyone at this computer shares them, so they go back to how they were when the viewer leaves. ---- */
static uint8_t xkb_op; static uint32_t lock_mod[2], lock_base; static int lock_seen; /* in_lock. lock_mod: the modifier of Caps Lock and Num Lock, 0 when the layout has none */
static uint32_t locks_on(void) { /* of this layout's modifiers, the ones locked now */
  struct { uint8_t major, minor; uint16_t len, dev, pad; } q = { xkb_op, 4, 2, 0x100, 0 }; /* XkbGetState */
  struct iovec v[4] = { { 0 }, { 0 }, { &q, sizeof q }, { 0 } }; xcb_protocol_request_t p = { 1, NULL, xkb_op, 0 };
  uint8_t *r = xcb_wait_for_reply(in.c, xcb_send_request(in.c, XCB_REQUEST_CHECKED, v + 2, &p), NULL);
  uint32_t on = r ? r[11] : 0; free(r);
  return on & (lock_mod[0] | lock_mod[1]);
}
static void lock_to(uint32_t which, uint32_t on) {
  struct { uint8_t major, minor; uint16_t len, dev; uint8_t affect, locks, lock_group, group, affect_latches, pad, pad2, latch_group; uint16_t latch; } q =
    { xkb_op, 5, 4, 0x100, (uint8_t)which, (uint8_t)on, 0, 0, 0, 0, 0, 0, 0 }; /* XkbLatchLockState */
  struct iovec v[4] = { { 0 }, { 0 }, { &q, sizeof q }, { 0 } }; xcb_protocol_request_t p = { 1, NULL, xkb_op, 1 };
  if (which) xcb_send_request(in.c, 0, v + 2, &p);
}
static void locks_open(void) {
  lock_seen = 0; memset(lock_mod, 0, sizeof lock_mod);
  if (!ext(&in, "XKEYBOARD", NULL, &xkb_op)) return;
  struct { uint8_t major, minor; uint16_t len, want_major, want_minor; } q = { xkb_op, 0, 2, 1, 0 }; /* XkbUseExtension */
  struct iovec v[4] = { { 0 }, { 0 }, { &q, sizeof q }, { 0 } }; xcb_protocol_request_t p = { 1, NULL, xkb_op, 0 };
  uint8_t *ok = xcb_wait_for_reply(in.c, xcb_send_request(in.c, XCB_REQUEST_CHECKED, v + 2, &p), NULL);
  int can = ok && ok[1]; free(ok);
  xcb_get_modifier_mapping_reply_t *m = can ? xcb_get_modifier_mapping_reply(in.c, xcb_get_modifier_mapping(in.c), NULL) : NULL;
  if (!m) return;
  const xcb_keycode_t *k = xcb_get_modifier_mapping_keycodes(m); int per = m->keycodes_per_modifier;
  /* Shift and Control aren't locks: a layout can put those on the Caps Lock key. */
  for (int i = 0; i < 8 * per; i++) { int mod = i / per; if (k[i] == 66 && mod == 1) lock_mod[0] = 2; if (k[i] == 77 && mod > 2) lock_mod[1] = 1u << mod; }
  free(m);
}
static void locks_note(void) { if (!lock_seen) { lock_base = locks_on(); lock_seen = 1; } }

int32_t bv_x11_host_input(uint64_t id, const bv_input *ev, size_t n) {
  int rx = 0, ry = 0, rw = 0, rh = 0;
  if (id) { stream *s = hold(id); if (!s) return BV_E_GONE; rx = s->rx; ry = s->ry; rw = s->rw; rh = s->rh; release(s); }
  pthread_mutex_lock(&in_lock);
  if (!in.c || xcb_connection_has_error(in.c)) { pthread_mutex_unlock(&in_lock); return bv_set_error(BV_E_GONE, "the X server went away"); }
  for (size_t i = 0; i < n; i++) {
    const bv_input *e = &ev[i];
    int px = rx + (int)(((int64_t)(e->x < 0 ? 0 : e->x > 65535 ? 65535 : e->x) * (rw - 1) + 32767) / 65535);
    int py = ry + (int)(((int64_t)(e->y < 0 ? 0 : e->y > 65535 ? 65535 : e->y) * (rh - 1) + 32767) / 65535);
    if (e->type == BV_IN_MOVE && rw) fake(XCB_MOTION_NOTIFY, 0, px, py);
    else if (e->type == BV_IN_REL_MOVE) {
      rel_x += e->x; rel_y += e->y; int dx = rel_x / 65536, dy = rel_y / 65536; rel_x -= dx * 65536; rel_y -= dy * 65536;
      if (dx || dy) fake(XCB_MOTION_NOTIFY, 1, dx, dy);
    } else if (e->type == BV_IN_BUTTON && e->code >= 1 && e->code <= 5) {
      uint8_t b = (uint8_t)(e->code > 3 ? e->code + 4 : e->code), bit = (uint8_t)(1 << e->code);
      if (rw && !(e->flags & BV_IN_NO_POS)) fake(XCB_MOTION_NOTIFY, 0, px, py);
      if (e->value && !(held_btn & bit)) { fake(XCB_BUTTON_PRESS, b, 0, 0); held_btn |= bit; }
      else if (!e->value && (held_btn & bit)) { fake(XCB_BUTTON_RELEASE, b, 0, 0); held_btn &= (uint8_t)~bit; }
    } else if (e->type == BV_IN_SCROLL) {
      wheel_x += e->x; wheel_y += e->y;
      for (int k = 0; k < 64 && wheel_y >= 120; k++) { click(5); wheel_y -= 120; }
      for (int k = 0; k < 64 && wheel_y <= -120; k++) { click(4); wheel_y += 120; }
      for (int k = 0; k < 64 && wheel_x >= 120; k++) { click(7); wheel_x -= 120; }
      for (int k = 0; k < 64 && wheel_x <= -120; k++) { click(6); wheel_x += 120; }
    } else if (e->type == BV_IN_KEY && e->value != 2) { /* the X server repeats held keys by itself */
      uint32_t kc = bv_hid_to_evdev(e->code);
      if (!kc || (kc += 8) > 255) continue;
      uint8_t bit = (uint8_t)(1 << (kc & 7));
      if (kc == 66 || kc == 77) locks_note();
      if (e->value && !(held[kc >> 3] & bit)) { fake(XCB_KEY_PRESS, (uint8_t)kc, 0, 0); held[kc >> 3] |= bit; }
      else if (!e->value && (held[kc >> 3] & bit)) { fake(XCB_KEY_RELEASE, (uint8_t)kc, 0, 0); held[kc >> 3] &= (uint8_t)~bit; }
    } else if (e->type == BV_IN_TEXT) type_char(e->code);
    else if (e->type == BV_IN_RELEASE_ALL) {
      for (int k = 0; k < 256; k++) if (held[k >> 3] & (1 << (k & 7))) fake(XCB_KEY_RELEASE, (uint8_t)k, 0, 0);
      for (int b = 1; b <= 5; b++) if (held_btn & (1 << b)) fake(XCB_BUTTON_RELEASE, (uint8_t)(b > 3 ? b + 4 : b), 0, 0);
      memset(held, 0, sizeof held); held_btn = 0; wheel_x = wheel_y = rel_x = rel_y = 0;
      if (lock_seen) lock_to(lock_mod[0] | lock_mod[1], lock_base);
      lock_seen = 0;
    } else if (e->type == BV_IN_LOCKS) {
      uint32_t which = (e->value & BV_LOCK_CAPS ? lock_mod[0] : 0) | (e->value & BV_LOCK_NUM ? lock_mod[1] : 0);
      uint32_t on = (e->code & BV_LOCK_CAPS ? lock_mod[0] : 0) | (e->code & BV_LOCK_NUM ? lock_mod[1] : 0);
      locks_note();
      if ((locks_on() ^ on) & which) lock_to(which, on & which);
    }
  }
  xcb_flush(in.c);
  pthread_mutex_unlock(&in_lock);
  return 0;
}
int32_t bv_x11_host_features(uint64_t id) { stream *s = hold(id); if (!s) return 0; release(s); return BV_FEATURE_RELATIVE; }
int32_t bv_x11_host_presence(const uint8_t *who, size_t len) { return bv_set_error(BV_E_UNSUPPORTED, "use bv_host_sign on X11"); }
