/* The small "someone is connected" picture, for desktops where no tray or sharing sign can be relied on:
 * X11, and Wayland compositors with layer-shell (sway, labwc). One at the top of every monitor, above
 * full-screen windows; clicks go through it. The caller draws it, at twice normal size. */
#include "bv_linux.h"
#include "wlr-layer-shell-unstable-v1-client.h"
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xcb/randr.h>
#include <xcb/xcb.h>
#include <xcb/xfixes.h>

#define MAX_MON 16
#define GAP 8
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t thread; static int running, quit_fd = -1, w, h;
static uint8_t *pic;

/* Sleeps for the connection or the quit signal. 1 the connection has something, 0 timeout, -1 quit. */
static int nap(int fd, int ms) {
  struct pollfd p[2] = { { fd, POLLIN, 0 }, { quit_fd, POLLIN, 0 } };
  int r = poll(p, 2, ms);
  return p[1].revents || (r < 0 && errno != EINTR) ? -1 : r > 0;
}

/* ---- Wayland ---- */
typedef struct { uint32_t id; struct wl_output *o; struct wl_surface *s; struct zwlr_layer_surface_v1 *l; } mon;
static struct { struct wl_display *d; struct wl_compositor *comp; struct wl_shm *shm; struct zwlr_layer_shell_v1 *shell; struct wl_buffer *buf; mon m[MAX_MON]; } wl;

static void take_off(mon *m) {
  if (m->l) zwlr_layer_surface_v1_destroy(m->l);
  if (m->s) wl_surface_destroy(m->s);
  m->l = NULL; m->s = NULL;
}
static void l_configure(void *d, struct zwlr_layer_surface_v1 *l, uint32_t serial, uint32_t W, uint32_t H) {
  mon *m = d;
  zwlr_layer_surface_v1_ack_configure(l, serial);
  wl_surface_attach(m->s, wl.buf, 0, 0); wl_surface_damage(m->s, 0, 0, w, h); wl_surface_commit(m->s);
}
static void l_closed(void *d, struct zwlr_layer_surface_v1 *l) { take_off(d); }
static const struct zwlr_layer_surface_v1_listener layer_l = { l_configure, l_closed };
static void put_on(mon *m) {
  if (!wl.buf || m->s) return;
  m->s = wl_compositor_create_surface(wl.comp);
  m->l = zwlr_layer_shell_v1_get_layer_surface(wl.shell, m->s, m->o, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "bloodvnc-sign");
  zwlr_layer_surface_v1_add_listener(m->l, &layer_l, m);
  zwlr_layer_surface_v1_set_size(m->l, (uint32_t)w / 2, (uint32_t)h / 2);
  zwlr_layer_surface_v1_set_anchor(m->l, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP);
  zwlr_layer_surface_v1_set_margin(m->l, GAP, 0, 0, 0);
  struct wl_region *none = wl_compositor_create_region(wl.comp);
  wl_surface_set_input_region(m->s, none); wl_region_destroy(none);
  wl_surface_set_buffer_scale(m->s, 2); wl_surface_commit(m->s);
}
static void on_global(void *d, struct wl_registry *r, uint32_t n, const char *i, uint32_t v) {
  if (!strcmp(i, "wl_compositor") && v >= 3) wl.comp = wl_registry_bind(r, n, &wl_compositor_interface, 3);
  else if (!strcmp(i, "wl_shm")) wl.shm = wl_registry_bind(r, n, &wl_shm_interface, 1);
  else if (!strcmp(i, "zwlr_layer_shell_v1")) wl.shell = wl_registry_bind(r, n, &zwlr_layer_shell_v1_interface, 1);
  else if (!strcmp(i, "wl_output"))
    for (mon *m = wl.m; m < wl.m + MAX_MON; m++) if (!m->o) { m->id = n; m->o = wl_registry_bind(r, n, &wl_output_interface, 1); put_on(m); break; }
}
static void on_gone(void *d, struct wl_registry *r, uint32_t n) {
  for (mon *m = wl.m; m < wl.m + MAX_MON; m++) if (m->o && m->id == n) { take_off(m); wl_output_destroy(m->o); m->o = NULL; }
}
static const struct wl_registry_listener reg_l = { on_global, on_gone };
static void way_close(void) { if (wl.d) wl_display_disconnect(wl.d); memset(&wl, 0, sizeof wl); }
static int32_t way_open(void) {
  if (!bv_dl_wayland_client() || !(wl.d = wl_display_connect(NULL))) return bv_set_error(BV_E_FAIL, "can't reach the Wayland compositor");
  wl_registry_add_listener(wl_display_get_registry(wl.d), &reg_l, NULL);
  size_t len = (size_t)w * h * 4; int fd; void *p;
  if (wl_display_roundtrip(wl.d) < 0 || !wl.comp || !wl.shm || !wl.shell) { way_close(); return bv_set_error(BV_E_UNSUPPORTED, "this compositor can't show a sign (no layer-shell)"); }
  if ((fd = memfd_create("bloodvnc-sign", MFD_CLOEXEC)) < 0 || ftruncate(fd, (off_t)len) < 0 || (p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0)) == MAP_FAILED) {
    if (fd >= 0) close(fd);
    way_close(); return bv_set_error(BV_E_FAIL, "no memory for the sign");
  }
  memcpy(p, pic, len); munmap(p, len);
  struct wl_shm_pool *pool = wl_shm_create_pool(wl.shm, fd, (int32_t)len);
  wl.buf = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4, WL_SHM_FORMAT_ARGB8888);
  wl_shm_pool_destroy(pool); close(fd);
  for (mon *m = wl.m; m < wl.m + MAX_MON; m++) if (m->o) put_on(m);
  if (wl_display_roundtrip(wl.d) < 0 || wl_display_roundtrip(wl.d) < 0) { way_close(); return bv_set_error(BV_E_FAIL, "the compositor refused the sign"); }
  return 0;
}
static void *way_run(void *arg) {
  for (;;) {
    while (wl_display_prepare_read(wl.d) != 0) if (wl_display_dispatch_pending(wl.d) < 0) return NULL;
    wl_display_flush(wl.d);
    int r = nap(wl_display_get_fd(wl.d), -1);
    if (r <= 0) wl_display_cancel_read(wl.d); else if (wl_display_read_events(wl.d) < 0) return NULL;
    if (r < 0 || wl_display_dispatch_pending(wl.d) < 0) return NULL;
  }
}

/* ---- X11. No transparency without a compositing manager, so the window is cut to the picture's shape. ---- */
static struct { xcb_connection_t *c; xcb_screen_t *s; xcb_window_t win[MAX_MON]; int n, w, h; uint8_t rr; xcb_pixmap_t pix; xcb_rectangle_t *cut; int ncut; } x;

static int x_big(void) { /* are the desktop's letters drawn at double size? */
  xcb_get_property_reply_t *r = xcb_get_property_reply(x.c, xcb_get_property(x.c, 0, x.s->root, XCB_ATOM_RESOURCE_MANAGER, XCB_ATOM_STRING, 0, 16384), NULL);
  int big = 0;
  if (r) {
    int n = xcb_get_property_value_length(r); char *t = malloc((size_t)n + 1);
    if (t) { memcpy(t, xcb_get_property_value(r), (size_t)n); t[n] = 0; char *k = strstr(t, "Xft.dpi:"); big = k && atoi(k + 8) >= 168; free(t); }
    free(r);
  }
  return big;
}
static void x_place(void) {
  while (x.n) xcb_destroy_window(x.c, x.win[--x.n]);
  xcb_randr_get_monitors_reply_t *r = xcb_randr_get_monitors_reply(x.c, xcb_randr_get_monitors(x.c, x.s->root, 1), NULL);
  xcb_randr_monitor_info_iterator_t it = { 0 };
  if (r) it = xcb_randr_get_monitors_monitors_iterator(r);
  xcb_randr_monitor_info_t whole = { .width = x.s->width_in_pixels, .height = x.s->height_in_pixels };
  do {
    const xcb_randr_monitor_info_t *m = it.rem ? it.data : &whole;
    xcb_window_t v = x.win[x.n++] = xcb_generate_id(x.c);
    uint32_t val[] = { x.pix, 1, XCB_EVENT_MASK_VISIBILITY_CHANGE };
    xcb_create_window(x.c, XCB_COPY_FROM_PARENT, v, x.s->root, (int16_t)(m->x + (m->width - x.w) / 2), (int16_t)(m->y + (x.w == w ? 2 * GAP : GAP)), (uint16_t)x.w, (uint16_t)x.h, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT, XCB_CW_BACK_PIXMAP | XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK, val);
    xcb_change_property(x.c, XCB_PROP_MODE_REPLACE, v, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8, 13, "BloodVNC sign");
    xcb_xfixes_region_t a = xcb_generate_id(x.c), b = xcb_generate_id(x.c);
    xcb_xfixes_create_region(x.c, a, (uint32_t)x.ncut, x.cut); xcb_xfixes_create_region(x.c, b, 0, NULL);
    xcb_xfixes_set_window_shape_region(x.c, v, 0 /* bounding */, 0, 0, a); xcb_xfixes_set_window_shape_region(x.c, v, 2 /* input */, 0, 0, b);
    xcb_xfixes_destroy_region(x.c, a); xcb_xfixes_destroy_region(x.c, b);
    xcb_map_window(x.c, v);
    if (it.rem) xcb_randr_monitor_info_next(&it);
  } while (it.rem && x.n < MAX_MON);
  free(r); xcb_flush(x.c);
}
static void x_close(void) { if (x.c) xcb_disconnect(x.c); free(x.cut); memset(&x, 0, sizeof x); }
static int32_t x_open(void) {
  int n = 0;
  if (!bv_dl_xcb() || !bv_dl_xcb_xfixes() || !bv_dl_xcb_randr()) return bv_set_error(BV_E_UNSUPPORTED, "the X11 libraries aren't installed");
  x.c = xcb_connect(NULL, &n);
  if (xcb_connection_has_error(x.c)) { x_close(); return bv_set_error(BV_E_FAIL, "can't reach the X server"); }
  xcb_screen_iterator_t it = xcb_setup_roots_iterator(xcb_get_setup(x.c));
  while (n-- && it.rem > 1) xcb_screen_next(&it);
  x.s = it.data;
  xcb_xfixes_query_version_reply_t *f = xcb_xfixes_query_version_reply(x.c, xcb_xfixes_query_version(x.c, 5, 0), NULL);
  xcb_query_extension_reply_t *e = xcb_query_extension_reply(x.c, xcb_query_extension(x.c, 5, "RANDR"), NULL);
  int ok = f && f->major_version >= 2 && e && e->present && (x.s->root_depth == 24 || x.s->root_depth == 32);
  if (ok) x.rr = e->first_event;
  free(f); free(e);
  if (!ok) { x_close(); return bv_set_error(BV_E_UNSUPPORTED, "this X server can't show a sign"); }
  free(xcb_randr_query_version_reply(x.c, xcb_randr_query_version(x.c, 1, 5), NULL));

  int k = x_big() ? 1 : 2; x.w = w / k; x.h = h / k;
  uint8_t *px = malloc((size_t)x.w * x.h * 4); x.cut = malloc((size_t)x.h * sizeof *x.cut);
  if (!px || !x.cut) { free(px); x_close(); return bv_set_error(BV_E_FAIL, "no memory for the sign"); }
  for (int r = 0; r < x.h; r++) {
    int a = x.w, b = 0;
    for (int c = 0; c < x.w; c++) {
      int sum[4] = { 0 }; uint8_t *o = px + ((size_t)r * x.w + c) * 4;
      for (int i = 0; i < k * k; i++) { const uint8_t *s = pic + ((size_t)(r * k + i / k) * w + c * k + i % k) * 4; for (int j = 0; j < 4; j++) sum[j] += s[j]; }
      for (int j = 0; j < 3; j++) { int v = sum[3] ? sum[j] * 255 / sum[3] : 0; o[j] = (uint8_t)(v > 255 ? 255 : v); }
      o[3] = 255;
      if (sum[3] / (k * k) >= 128) { if (c < a) a = c; b = c + 1; }
    }
    if (b > a) x.cut[x.ncut++] = (xcb_rectangle_t){ (int16_t)a, (int16_t)r, (uint16_t)(b - a), 1 };
  }
  x.pix = xcb_generate_id(x.c); xcb_gcontext_t gc = xcb_generate_id(x.c);
  xcb_create_pixmap(x.c, x.s->root_depth, x.pix, x.s->root, (uint16_t)x.w, (uint16_t)x.h); xcb_create_gc(x.c, gc, x.pix, 0, NULL);
  for (int r = 0; r < x.h; r += 8) { /* in strips, below the request size limit */
    int rows = x.h - r < 8 ? x.h - r : 8;
    xcb_put_image(x.c, XCB_IMAGE_FORMAT_Z_PIXMAP, x.pix, gc, (uint16_t)x.w, (uint16_t)rows, 0, (int16_t)r, 0, x.s->root_depth, (uint32_t)(rows * x.w * 4), px + (size_t)r * x.w * 4);
  }
  free(px);
  xcb_randr_select_input(x.c, x.s->root, XCB_RANDR_NOTIFY_MASK_SCREEN_CHANGE | XCB_RANDR_NOTIFY_MASK_CRTC_CHANGE);
  x_place();
  free(xcb_get_input_focus_reply(x.c, xcb_get_input_focus(x.c), NULL)); /* wait until it is up */
  if (xcb_connection_has_error(x.c)) { x_close(); return bv_set_error(BV_E_FAIL, "the X server refused the sign"); }
  return 0;
}
static void *x_run(void *arg) {
  uint64_t raised = 0; int covered = 0, moved = 0;
  for (;;) {
    xcb_generic_event_t *e;
    while ((e = xcb_poll_for_event(x.c))) {
      uint8_t t = e->response_type & 127;
      if (t == XCB_VISIBILITY_NOTIFY) covered |= ((xcb_visibility_notify_event_t *)e)->state != XCB_VISIBILITY_UNOBSCURED;
      else if (t == x.rr || t == x.rr + 1) moved = 1;
      free(e);
    }
    if (xcb_connection_has_error(x.c)) return NULL;
    uint64_t now = bv_now(); int wait = -1;
    if (moved) { x_place(); moved = covered = 0; }
    if (covered) { /* back on top, at most twice a second so two such windows can't fight */
      if (now - raised >= 500000000) { for (int i = 0; i < x.n; i++) xcb_configure_window(x.c, x.win[i], XCB_CONFIG_WINDOW_STACK_MODE, &(uint32_t){ XCB_STACK_MODE_ABOVE }); xcb_flush(x.c); raised = now; covered = 0; }
      else wait = (int)((500000000 - (now - raised)) / 1000000) + 1;
    }
    if (nap(xcb_get_file_descriptor(x.c), wait) < 0) return NULL;
  }
}

/* w = 0 takes the sign away. */
int32_t bv_linux_sign(uint32_t W, uint32_t H, const uint8_t *bgra, size_t len) {
  if (W && (!bgra || !H || W > 2048 || H > 512 || W % 2 || H % 2 || len != (size_t)W * H * 4)) return bv_set_error(BV_E_INVALID, "bad sign picture");
  int32_t r = 0;
  pthread_mutex_lock(&lock);
  if (running) { uint64_t one = 1; if (write(quit_fd, &one, 8) < 0) {} pthread_join(thread, NULL); running = 0; way_close(); x_close(); }
  if (quit_fd >= 0) close(quit_fd);
  quit_fd = -1; free(pic); pic = NULL;
  if (W) {
    w = (int)W; h = (int)H; pic = malloc(len); quit_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    int way = getenv("WAYLAND_DISPLAY") != NULL;
    if (!pic || quit_fd < 0) r = bv_set_error(BV_E_FAIL, "no memory for the sign");
    else { memcpy(pic, bgra, len); r = way ? way_open() : getenv("DISPLAY") ? x_open() : bv_set_error(BV_E_UNSUPPORTED, "no desktop to show a sign on"); }
    if (r >= 0) { running = pthread_create(&thread, NULL, way ? way_run : x_run, NULL) == 0; if (!running) { way_close(); x_close(); r = bv_set_error(BV_E_FAIL, "can't start the sign"); } }
  }
  pthread_mutex_unlock(&lock);
  return r;
}
