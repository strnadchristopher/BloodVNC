/* Clipboard text, both ways. One worker thread owns the connection: ext-data-control on Wayland,
 * XFIXES selections on X11. Text a password manager marks as secret is never read. */
#include "bv_linux.h"
#include "ext-data-control-v1-client.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xcb/xcb.h>
#include <xcb/xfixes.h>

#define API __attribute__((visibility("default")))
#define MAX_TEXT (1u << 20)
#define MINE "application/x-bloodvnc"
#define SECRET "x-kde-passwordManagerHint"

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed;
static int state, wake_fd = -1;        /* state: 0 not started, 1 running, -1 failed */
static char *in_text; static size_t in_len; static int in_new;   /* copied here, for the other side */
static char *out_text; static size_t out_len; static int out_new; /* from the other side */

static void deliver(char *t, size_t n) { /* takes t */
  pthread_mutex_lock(&lock);
  free(in_text); in_text = t; in_len = n; in_new = 1;
  pthread_cond_broadcast(&changed); pthread_mutex_unlock(&lock);
}
static char *take_out(size_t *n) {
  char *t = NULL; uint64_t v; if (read(wake_fd, &v, 8) < 0) {}
  pthread_mutex_lock(&lock);
  if (out_new && (t = malloc(out_len + 1))) { memcpy(t, out_text, out_len); *n = out_len; out_new = 0; }
  pthread_mutex_unlock(&lock);
  return t;
}

/* ---- Wayland ---- */
static struct wl_display *wl; static struct wl_seat *seat; static struct ext_data_control_manager_v1 *mgr;
static struct { struct ext_data_control_offer_v1 *o; int text, skip; } offer; static int settled;
typedef struct { char *t; size_t n; } held_text;

static void on_mime(void *d, struct ext_data_control_offer_v1 *o, const char *m) {
  if (o != offer.o) return;
  if (!strcmp(m, "text/plain;charset=utf-8")) offer.text = 2; else if (!strcmp(m, "UTF8_STRING") && offer.text < 1) offer.text = 1;
  if (!strcmp(m, MINE) || !strcmp(m, SECRET)) offer.skip = 1;
}
static const struct ext_data_control_offer_v1_listener offer_l = { on_mime };
static void on_offer(void *d, struct ext_data_control_device_v1 *dev, struct ext_data_control_offer_v1 *o) {
  offer.o = o; offer.text = offer.skip = 0; ext_data_control_offer_v1_add_listener(o, &offer_l, NULL);
}
static void on_selection(void *d, struct ext_data_control_device_v1 *dev, struct ext_data_control_offer_v1 *o) {
  int p[2];
  if (!o) return;
  if (o == offer.o && settled && offer.text && !offer.skip && pipe2(p, O_CLOEXEC | O_NONBLOCK) == 0) {
    ext_data_control_offer_v1_receive(o, offer.text == 2 ? "text/plain;charset=utf-8" : "UTF8_STRING", p[1]);
    close(p[1]); wl_display_flush(wl);
    char *t = malloc(MAX_TEXT + 1); size_t n = 0; uint64_t end = bv_now() + 1000000000ull; int ok = 0;
    while (t && n <= MAX_TEXT && bv_now() < end) {
      if (poll(&(struct pollfd){ p[0], POLLIN, 0 }, 1, 100) <= 0) continue;
      ssize_t r = read(p[0], t + n, MAX_TEXT + 1 - n);
      if (r == 0) { ok = 1; break; }
      if (r < 0 && errno != EAGAIN && errno != EINTR) break;
      if (r > 0) n += (size_t)r;
    }
    close(p[0]);
    if (ok && n && n <= MAX_TEXT) deliver(t, n); else free(t);
  }
  ext_data_control_offer_v1_destroy(o);
  if (o == offer.o) offer.o = NULL;
}
static void on_primary(void *d, struct ext_data_control_device_v1 *dev, struct ext_data_control_offer_v1 *o) { if (o) ext_data_control_offer_v1_destroy(o); }
static void on_finished(void *d, struct ext_data_control_device_v1 *dev) {}
static const struct ext_data_control_device_v1_listener dev_l = { on_offer, on_selection, on_finished, on_primary };
static void on_send(void *d, struct ext_data_control_source_v1 *s, const char *m, int32_t fd) {
  held_text *h = d; size_t at = 0; uint64_t end = bv_now() + 1000000000ull;
  fcntl(fd, F_SETFL, O_NONBLOCK);
  while (at < h->n && bv_now() < end) {
    ssize_t w = write(fd, h->t + at, h->n - at);
    if (w > 0) at += (size_t)w; else if (errno == EAGAIN) poll(&(struct pollfd){ fd, POLLOUT, 0 }, 1, 100); else if (errno != EINTR) break;
  }
  close(fd);
}
static void on_cancel(void *d, struct ext_data_control_source_v1 *s) { held_text *h = d; ext_data_control_source_v1_destroy(s); free(h->t); free(h); }
static const struct ext_data_control_source_v1_listener src_l = { on_send, on_cancel };
static void on_global(void *d, struct wl_registry *r, uint32_t n, const char *i, uint32_t v) {
  if (!strcmp(i, "wl_seat") && !seat) seat = wl_registry_bind(r, n, &wl_seat_interface, 1);
  else if (!strcmp(i, "ext_data_control_manager_v1")) mgr = wl_registry_bind(r, n, &ext_data_control_manager_v1_interface, 1);
}
static void on_gone(void *d, struct wl_registry *r, uint32_t n) {}
static const struct wl_registry_listener reg_l = { on_global, on_gone };

static struct ext_data_control_device_v1 *wl_start(void) {
  if (!getenv("WAYLAND_DISPLAY") || !bv_dl_wayland_client() || !(wl = wl_display_connect(NULL))) return NULL;
  wl_registry_add_listener(wl_display_get_registry(wl), &reg_l, NULL);
  if (wl_display_roundtrip(wl) >= 0 && seat && mgr) {
    struct ext_data_control_device_v1 *dev = ext_data_control_manager_v1_get_data_device(mgr, seat);
    ext_data_control_device_v1_add_listener(dev, &dev_l, NULL);
    wl_display_roundtrip(wl); settled = 1; /* what was copied before we started stays private */
    return dev;
  }
  wl_display_disconnect(wl); wl = NULL; return NULL;
}
static void wl_run(struct ext_data_control_device_v1 *dev) {
  for (;;) {
    while (wl_display_prepare_read(wl) != 0) if (wl_display_dispatch_pending(wl) < 0) return;
    wl_display_flush(wl);
    struct pollfd p[2] = { { wl_display_get_fd(wl), POLLIN, 0 }, { wake_fd, POLLIN, 0 } };
    if (poll(p, 2, -1) < 0 || !p[0].revents) wl_display_cancel_read(wl); else if (wl_display_read_events(wl) < 0) return;
    if (wl_display_dispatch_pending(wl) < 0) return;
    if (p[1].revents) {
      size_t n = 0; char *t = take_out(&n); held_text *h = t ? malloc(sizeof *h) : NULL;
      if (!h) { free(t); continue; }
      *h = (held_text){ t, n };
      struct ext_data_control_source_v1 *s = ext_data_control_manager_v1_create_data_source(mgr);
      ext_data_control_source_v1_add_listener(s, &src_l, h);
      static const char *const m[] = { "text/plain;charset=utf-8", "text/plain", "UTF8_STRING", "STRING", "TEXT", MINE };
      for (int i = 0; i < 6; i++) ext_data_control_source_v1_offer(s, m[i]);
      ext_data_control_device_v1_set_selection(dev, s);
    }
  }
}

/* ---- X11 ---- */
static xcb_connection_t *x; static xcb_window_t xw; static uint8_t xf_ev;
enum { A_CLIP, A_UTF8, A_TARGETS, A_PROP, A_SECRET, A_INCR, A_N }; static xcb_atom_t at[A_N];
static int x_start(void) {
  if (!getenv("DISPLAY") || !bv_dl_xcb() || !bv_dl_xcb_xfixes()) return 0;
  x = xcb_connect(NULL, NULL);
  if (xcb_connection_has_error(x)) { xcb_disconnect(x); return 0; }
  static const char *const names[] = { "CLIPBOARD", "UTF8_STRING", "TARGETS", "BLOODVNC_CLIP", SECRET, "INCR" };
  for (int i = 0; i < A_N; i++) { xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(x, xcb_intern_atom(x, 0, (uint16_t)strlen(names[i]), names[i]), NULL); if (r) at[i] = r->atom; free(r); }
  xcb_query_extension_reply_t *q = xcb_query_extension_reply(x, xcb_query_extension(x, 6, "XFIXES"), NULL);
  if (!q || !q->present) { free(q); xcb_disconnect(x); return 0; }
  xf_ev = q->first_event; free(q);
  free(xcb_xfixes_query_version_reply(x, xcb_xfixes_query_version(x, 5, 0), NULL));
  xcb_screen_t *s = xcb_setup_roots_iterator(xcb_get_setup(x)).data;
  xw = xcb_generate_id(x);
  xcb_create_window(x, 0, xw, s->root, 0, 0, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_ONLY, s->root_visual, 0, NULL);
  xcb_xfixes_select_selection_input(x, xw, at[A_CLIP], XCB_XFIXES_SELECTION_EVENT_MASK_SET_SELECTION_OWNER);
  xcb_flush(x);
  return 1;
}
static void x_serve(xcb_selection_request_event_t *r, const char *t, size_t n) {
  xcb_atom_t prop = r->property ? r->property : r->target;
  if (r->target == at[A_TARGETS]) { xcb_atom_t l[] = { at[A_TARGETS], at[A_UTF8] }; xcb_change_property(x, XCB_PROP_MODE_REPLACE, r->requestor, prop, XCB_ATOM_ATOM, 32, 2, l); }
  else if (r->target == at[A_UTF8] && t && n < (size_t)xcb_get_maximum_request_length(x) * 4 - 64) xcb_change_property(x, XCB_PROP_MODE_REPLACE, r->requestor, prop, at[A_UTF8], 8, (uint32_t)n, t);
  else prop = 0;
  xcb_selection_notify_event_t e = { .response_type = XCB_SELECTION_NOTIFY, .time = r->time, .requestor = r->requestor, .selection = r->selection, .target = r->target, .property = prop };
  xcb_send_event(x, 0, r->requestor, 0, (const char *)&e);
}
static void x_run(void) {
  char *mine = NULL; size_t mine_n = 0;
  for (;;) {
    xcb_generic_event_t *e;
    while ((e = xcb_poll_for_event(x))) {
      int t = e->response_type & 0x7f;
      if (t == xf_ev) { /* new owner: ask what it has first */
        xcb_xfixes_selection_notify_event_t *s = (void *)e;
        if (s->owner && s->owner != xw) xcb_convert_selection(x, xw, at[A_CLIP], at[A_TARGETS], at[A_PROP], s->timestamp);
      } else if (t == XCB_SELECTION_NOTIFY && ((xcb_selection_notify_event_t *)e)->property) {
        xcb_selection_notify_event_t *s = (void *)e;
        xcb_get_property_reply_t *p = xcb_get_property_reply(x, xcb_get_property(x, 1, xw, at[A_PROP], XCB_ATOM_ANY, 0, MAX_TEXT / 4), NULL);
        int n = p ? xcb_get_property_value_length(p) : 0;
        if (n && s->target == at[A_TARGETS] && p->format == 32) {
          xcb_atom_t *a = xcb_get_property_value(p); int text = 0, secret = 0;
          for (int i = 0; i < n / 4; i++) { text |= a[i] == at[A_UTF8]; secret |= a[i] == at[A_SECRET]; }
          if (text && !secret) xcb_convert_selection(x, xw, at[A_CLIP], at[A_UTF8], at[A_PROP], s->time);
        } else if (n && s->target == at[A_UTF8] && p->type != at[A_INCR] && !p->bytes_after) {
          char *c = malloc((size_t)n + 1);
          if (c) { memcpy(c, xcb_get_property_value(p), (size_t)n); deliver(c, (size_t)n); }
        }
        free(p);
      } else if (t == XCB_SELECTION_REQUEST) x_serve((void *)e, mine, mine_n);
      free(e);
    }
    xcb_flush(x);
    if (xcb_connection_has_error(x)) { free(mine); return; }
    struct pollfd p[2] = { { xcb_get_file_descriptor(x), POLLIN, 0 }, { wake_fd, POLLIN, 0 } };
    poll(p, 2, -1);
    if (p[1].revents) { size_t n = 0; char *t = take_out(&n); if (t) { free(mine); mine = t; mine_n = n; xcb_set_selection_owner(x, xw, at[A_CLIP], XCB_CURRENT_TIME); } }
  }
}

static void *worker(void *arg) {
  struct ext_data_control_device_v1 *dev = wl_start(); int xs = !dev && x_start();
  pthread_mutex_lock(&lock); state = dev || xs ? 1 : -1; pthread_cond_broadcast(&changed); pthread_mutex_unlock(&lock);
  if (dev) wl_run(dev); else if (xs) x_run();
  pthread_mutex_lock(&lock); state = -1; pthread_cond_broadcast(&changed); pthread_mutex_unlock(&lock);
  return NULL;
}
static int start(void) { /* lock held */
  static int begun;
  if (!begun) {
    pthread_condattr_t a; pthread_condattr_init(&a); pthread_condattr_setclock(&a, CLOCK_MONOTONIC); pthread_cond_init(&changed, &a);
    pthread_t t; begun = 1; wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (pthread_create(&t, NULL, worker, NULL)) state = -1; else pthread_detach(t);
  }
  while (!state) pthread_cond_wait(&changed, &lock);
  return state > 0 ? 0 : bv_set_error(BV_E_UNSUPPORTED, "this desktop doesn't let apps share the clipboard");
}

API int32_t bv_clipboard_next(uint32_t ms, uint8_t *buf, size_t cap) {
  uint64_t end = bv_now() + ms * 1000000ull; struct timespec ts = { (time_t)(end / 1000000000u), (long)(end % 1000000000u) };
  pthread_mutex_lock(&lock);
  int32_t r = start();
  while (!r && !in_new && state > 0 && pthread_cond_timedwait(&changed, &lock, &ts) == 0) {}
  if (!r && in_new) { r = bv_put(buf, cap, in_text, in_len); if (r >= 0) { in_new = 0; free(in_text); in_text = NULL; } }
  pthread_mutex_unlock(&lock);
  return r;
}
API int32_t bv_clipboard_set(const uint8_t *text, size_t len) {
  if (len > MAX_TEXT) return BV_E_INVALID;
  char *t = malloc(len + 1); if (!t) return BV_E_FAIL;
  memcpy(t, text, len);
  pthread_mutex_lock(&lock);
  int32_t r = start();
  if (r < 0) free(t); else { free(out_text); out_text = t; out_len = len; out_new = 1; uint64_t v = 1; if (write(wake_fd, &v, 8) < 0) {} }
  pthread_mutex_unlock(&lock);
  return r;
}
