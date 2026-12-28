/* Wayland connection, monitors, and capture sessions for the wlroots host. */
#include "wlr_int.h"
#include <drm_fourcc.h>
#include <errno.h>
#include <poll.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/* ---- monitors ---- */
static void o_geo(void *d, struct wl_output *w, int32_t x, int32_t y, int32_t pw, int32_t ph, int32_t s, const char *mk, const char *mo, int32_t t) { ((output *)d)->transform = t & 7; }
static void o_mode(void *d, struct wl_output *w, uint32_t f, int32_t W, int32_t H, int32_t r) {
  output *o = d;
  if (f & WL_OUTPUT_MODE_CURRENT) { o->w = W; o->h = H; o->mhz = r; }
}
static void o_done(void *d, struct wl_output *w) {}
static void o_scale(void *d, struct wl_output *w, int32_t s) {}
static void o_name(void *d, struct wl_output *w, const char *n) { /* only what is safe inside JSON */
  output *o = d; int k = 0;
  for (; *n && k < 63; n++) if (*n >= ' ' && *n != '"' && *n != '\\' && (unsigned char)*n < 127) o->name[k++] = *n;
  o->name[k] = 0;
}
static void o_desc(void *d, struct wl_output *w, const char *n) {}
static const struct wl_output_listener out_l = { o_geo, o_mode, o_done, o_scale, o_name, o_desc };
static void x_pos(void *d, struct zxdg_output_v1 *x, int32_t X, int32_t Y) { output *o = d; o->lx = X; o->ly = Y; }
static void x_size(void *d, struct zxdg_output_v1 *x, int32_t W, int32_t H) { output *o = d; o->lw = W; o->lh = H; }
static void x_done(void *d, struct zxdg_output_v1 *x) {}
static void x_str(void *d, struct zxdg_output_v1 *x, const char *s) {}
static const struct zxdg_output_v1_listener xo_l = { x_pos, x_size, x_done, x_str, x_str };
static void s_caps(void *d, struct wl_seat *s, uint32_t c) { ((conn *)d)->caps = c; }
static void s_name(void *d, struct wl_seat *s, const char *n) {}
static const struct wl_seat_listener seat_l = { s_caps, s_name };

/* ---- connection ---- */
static void on_global(void *d, struct wl_registry *r, uint32_t n, const char *i, uint32_t v) {
  conn *c = d;
#define BIND(field, iface, ver) \
  else if (!strcmp(i, #iface) && !c->field) c->field = wl_registry_bind(r, n, &iface##_interface, v < (ver) ? v : (ver))
  if (!strcmp(i, "wl_output")) {
    for (int k = 0; k < MAX_OUT; k++) {
      output *o = &c->out[k];
      if (o->o) continue;
      *o = (output){ .id = n, .o = wl_registry_bind(r, n, &wl_output_interface, v < 4 ? v : 4) };
      wl_output_add_listener(o->o, &out_l, o);
      break;
    }
  }
  BIND(seat, wl_seat, 5);
  BIND(shm, wl_shm, 1);
  BIND(xom, zxdg_output_manager_v1, 3);
  BIND(dmabuf, zwp_linux_dmabuf_v1, 3);
  BIND(copy, ext_image_copy_capture_manager_v1, 1);
  BIND(src, ext_output_image_capture_source_manager_v1, 1);
  BIND(vpm, zwlr_virtual_pointer_manager_v1, 2);
  BIND(vkm, zwp_virtual_keyboard_manager_v1, 1);
}
static void on_gone(void *d, struct wl_registry *r, uint32_t n) {
  output *o = wlr_find(d, n);
  if (!o) return;
  if (o->x) zxdg_output_v1_destroy(o->x);
  wl_output_destroy(o->o); *o = (output){ 0 };
}
static const struct wl_registry_listener reg_l = { on_global, on_gone };

output *wlr_find(conn *c, uint32_t id) {
  for (int k = 0; k < MAX_OUT; k++) if (c->out[k].o && c->out[k].id == id) return &c->out[k];
  return NULL;
}
void wlr_hang_up(conn *c) { if (c->d) wl_display_disconnect(c->d); memset(c, 0, sizeof *c); }
void wlr_watch_outputs(conn *c) {
  for (int k = 0; k < MAX_OUT; k++) if (c->out[k].o && !c->out[k].x && c->xom) {
    c->out[k].x = zxdg_output_manager_v1_get_xdg_output(c->xom, c->out[k].o);
    zxdg_output_v1_add_listener(c->out[k].x, &xo_l, &c->out[k]);
  }
}
int wlr_dial(conn *c) {
  memset(c, 0, sizeof *c);
  if (!(c->d = wl_display_connect(NULL))) return bv_set_error(BV_E_FAIL, "can't reach the Wayland compositor");
  c->reg = wl_display_get_registry(c->d); wl_registry_add_listener(c->reg, &reg_l, c);
  if (wl_display_roundtrip(c->d) >= 0) {
    if (c->seat) wl_seat_add_listener(c->seat, &seat_l, c);
    wlr_watch_outputs(c);
    if (wl_display_roundtrip(c->d) >= 0) return 0;
  }
  wlr_hang_up(c);
  return bv_set_error(BV_E_FAIL, "the Wayland compositor hung up");
}
int64_t wlr_ms_left(uint64_t end) { uint64_t n = bv_now(); return n >= end ? 0 : (int64_t)((end - n + 999999) / 1000000); }
int wlr_nap(conn *c, int wake, int64_t ms) {
  int n;
  while (wl_display_prepare_read(c->d) != 0) {
    if ((n = wl_display_dispatch_pending(c->d)) < 0) return -1;
    if (n) return 1;
  }
  if (wl_display_flush(c->d) < 0 && errno != EAGAIN) { wl_display_cancel_read(c->d); return -1; }
  struct pollfd p[2] = { { wl_display_get_fd(c->d), POLLIN, 0 }, { wake, POLLIN, 0 } };
  int r = poll(p, wake >= 0 ? 2 : 1, ms > 0x7fffffff ? 0x7fffffff : (int)ms), interrupted = r < 0 && errno == EINTR;
  if (r > 0 && p[0].revents) { if (wl_display_read_events(c->d) < 0) return -1; } else wl_display_cancel_read(c->d);
  if (wl_display_dispatch_pending(c->d) < 0) return -1;
  if (r > 0 && wake >= 0 && p[1].revents) { uint64_t v; if (read(wake, &v, 8) < 0 && errno != EAGAIN) return -1; }
  return r < 0 ? (interrupted ? 1 : -1) : r > 0;
}

/* ---- capture sessions ---- */
static int rank(uint32_t f) {
  static const uint32_t want[] = { DRM_FORMAT_XRGB8888, DRM_FORMAT_ARGB8888, DRM_FORMAT_XBGR8888, DRM_FORMAT_ABGR8888, DRM_FORMAT_XRGB2101010, DRM_FORMAT_XBGR2101010 };
  for (int i = 0; i < 6; i++) if (want[i] == f) return 6 - i;
  return 0;
}
static void begin(grab *g) { if (!g->batch) { g->batch = 1; g->shm_fmt = 0; g->fmt = 0; g->nmod = 0; } }
static void g_size(void *d, struct ext_image_copy_capture_session_v1 *s, uint32_t w, uint32_t h) { grab *g = d; begin(g); g->w = w > 16384 ? 0 : (int)w; g->h = h > 16384 ? 0 : (int)h; }
static void g_shm(void *d, struct ext_image_copy_capture_session_v1 *s, uint32_t f) {
  grab *g = d; begin(g);
  f = f == WL_SHM_FORMAT_ARGB8888 ? DRM_FORMAT_ARGB8888 : f == WL_SHM_FORMAT_XRGB8888 ? DRM_FORMAT_XRGB8888 : f;
  if (rank(f) > 2 && rank(f) > rank(g->shm_fmt)) g->shm_fmt = f; /* 8-bit only */
}
static void g_dev(void *d, struct ext_image_copy_capture_session_v1 *s, struct wl_array *a) {
  grab *g = d; begin(g);
  if (a->size == sizeof g->dev) { memcpy(&g->dev, a->data, sizeof g->dev); g->have_dev = 1; }
}
static void g_fmt(void *d, struct ext_image_copy_capture_session_v1 *s, uint32_t f, struct wl_array *a) {
  grab *g = d; begin(g);
  if (rank(f) <= rank(g->fmt)) return;
  g->fmt = f; g->nmod = (int)(a->size / 8);
  if (g->nmod > 64) g->nmod = 64;
  memcpy(g->mods, a->data, (size_t)g->nmod * 8);
}
static void g_done(void *d, struct ext_image_copy_capture_session_v1 *s) { grab *g = d; g->batch = 0; g->fresh = 1; }
static void g_stop(void *d, struct ext_image_copy_capture_session_v1 *s) { ((grab *)d)->stopped = 1; }
static const struct ext_image_copy_capture_session_v1_listener ses_l = { g_size, g_shm, g_dev, g_fmt, g_done, g_stop };

static void f_turn(void *d, struct ext_image_copy_capture_frame_v1 *f, uint32_t t) { ((grab *)d)->transform = (int)t & 7; }
static void f_damage(void *d, struct ext_image_copy_capture_frame_v1 *f, int32_t x, int32_t y, int32_t w, int32_t h) {
  grab *g = d;
  if (x < g->x0) g->x0 = x;
  if (y < g->y0) g->y0 = y;
  if (x + w > g->x1) g->x1 = x + w;
  if (y + h > g->y1) g->y1 = y + h;
}
static void f_time(void *d, struct ext_image_copy_capture_frame_v1 *f, uint32_t a, uint32_t b, uint32_t c) {}
static void f_ready(void *d, struct ext_image_copy_capture_frame_v1 *f) { ((grab *)d)->state = READY; }
static void f_failed(void *d, struct ext_image_copy_capture_frame_v1 *f, uint32_t why) { grab *g = d; g->state = FAILED; g->why = (int)why; }
static const struct ext_image_copy_capture_frame_v1_listener fr_l = { f_turn, f_damage, f_time, f_ready, f_failed };

void wlr_listen(grab *g) { g->x1 = -1; ext_image_copy_capture_session_v1_add_listener(g->ses, &ses_l, g); }
void wlr_ask(grab *g) {
  g->fr = ext_image_copy_capture_session_v1_create_frame(g->ses);
  ext_image_copy_capture_frame_v1_add_listener(g->fr, &fr_l, g);
  ext_image_copy_capture_frame_v1_attach_buffer(g->fr, g->buf);
  if (g->x1 < 0) ext_image_copy_capture_frame_v1_damage_buffer(g->fr, 0, 0, g->w, g->h); /* a new buffer */
  ext_image_copy_capture_frame_v1_capture(g->fr);
  g->x0 = g->w; g->y0 = g->h; g->x1 = g->y1 = 0; g->state = WAITING;
}
void wlr_settle(grab *g) { if (g->fr) ext_image_copy_capture_frame_v1_destroy(g->fr); g->fr = NULL; g->state = NONE; }
void wlr_drop_buffer(grab *g) {
  if (g->buf) wl_buffer_destroy(g->buf);
  if (g->px) munmap(g->px, g->len);
  if (g->bo) { for (int i = 0; i < g->dma.planes; i++) close(g->dma.fd[i]); gbm_bo_destroy(g->bo); }
  g->buf = NULL; g->px = NULL; g->bo = NULL; g->x1 = -1;
}
void wlr_end_session(grab *g) {
  wlr_settle(g); wlr_drop_buffer(g);
  if (g->ses) ext_image_copy_capture_session_v1_destroy(g->ses);
  memset(g, 0, sizeof *g);
}
int wlr_shm_buffer(conn *c, grab *g) {
  int fd; g->len = (size_t)g->w * g->h * 4;
  if (!g->shm_fmt || !c->shm || g->len > INT32_MAX || (fd = memfd_create("bloodvnc", MFD_CLOEXEC)) < 0) return -1;
  void *p = ftruncate(fd, (off_t)g->len) < 0 ? MAP_FAILED : mmap(NULL, g->len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (p == MAP_FAILED) { close(fd); return -1; }
  g->px = p;
  uint32_t f = g->shm_fmt == DRM_FORMAT_ARGB8888 ? WL_SHM_FORMAT_ARGB8888 : g->shm_fmt == DRM_FORMAT_XRGB8888 ? WL_SHM_FORMAT_XRGB8888 : g->shm_fmt;
  struct wl_shm_pool *pool = wl_shm_create_pool(c->shm, fd, (int32_t)g->len);
  g->buf = wl_shm_pool_create_buffer(pool, 0, g->w, g->h, g->w * 4, f);
  wl_shm_pool_destroy(pool); close(fd);
  return 0;
}
int wlr_gpu_buffer(conn *c, grab *g, struct gbm_device *gbm, int linear) {
  uint64_t mod[64]; int n = 0;
  if (!gbm || !g->fmt || !c->dmabuf) return -1;
  for (int i = 0; i < g->nmod; i++)
    if (g->mods[i] != DRM_FORMAT_MOD_INVALID && (!linear || g->mods[i] == DRM_FORMAT_MOD_LINEAR)) mod[n++] = g->mods[i];
  if (!n || !(g->bo = gbm_bo_create_with_modifiers2(gbm, (uint32_t)g->w, (uint32_t)g->h, g->fmt, mod, (unsigned)n, GBM_BO_USE_RENDERING))) return -1;
  g->dma = (bvc_dmabuf){ .width = g->w, .height = g->h, .fourcc = g->fmt, .modifier = gbm_bo_get_modifier(g->bo) };
  struct zwp_linux_buffer_params_v1 *p = zwp_linux_dmabuf_v1_create_params(c->dmabuf);
  for (int i = 0, k = gbm_bo_get_plane_count(g->bo); i < k && i < 4; i++) {
    g->dma.fd[i] = gbm_bo_get_fd_for_plane(g->bo, i);
    g->dma.offset[i] = gbm_bo_get_offset(g->bo, i); g->dma.stride[i] = gbm_bo_get_stride_for_plane(g->bo, i);
    if (g->dma.fd[i] < 0) { zwp_linux_buffer_params_v1_destroy(p); wlr_drop_buffer(g); return -1; }
    g->dma.planes++;
    zwp_linux_buffer_params_v1_add(p, g->dma.fd[i], (uint32_t)i, g->dma.offset[i], g->dma.stride[i], (uint32_t)(g->dma.modifier >> 32), (uint32_t)g->dma.modifier);
  }
  g->buf = zwp_linux_buffer_params_v1_create_immed(p, g->w, g->h, g->fmt, 0);
  zwp_linux_buffer_params_v1_destroy(p);
  return 0;
}
