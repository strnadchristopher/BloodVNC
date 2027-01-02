/* Cursor, pointer and keyboard for the wlroots host. */
#include "wlr_int.h"
#include <drm_fourcc.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>

#define MAX_TEXT 64

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static conn in;
static struct zwlr_virtual_pointer_v1 *vp; static struct zwp_virtual_keyboard_v1 *vk, *vtext;
static struct xkb_context *xctx; static struct xkb_keymap *xmap; static struct xkb_state *xst;
static uint32_t mods[4], locks[BV_LOCKS]; static uint8_t held[32], held_btn;

/* ---- cursor ---- */
static void c_enter(void *d, struct ext_image_copy_capture_cursor_session_v1 *c) { stream *s = d; s->inside = 1; s->moved = 1; }
static void c_leave(void *d, struct ext_image_copy_capture_cursor_session_v1 *c) { stream *s = d; s->inside = 0; s->moved = 1; }
static void c_pos(void *d, struct ext_image_copy_capture_cursor_session_v1 *c, int32_t x, int32_t y) { stream *s = d; s->cx = x; s->cy = y; s->moved = 1; }
static void c_hot(void *d, struct ext_image_copy_capture_cursor_session_v1 *c, int32_t x, int32_t y) { stream *s = d; s->hx = x; s->hy = y; }
static const struct ext_image_copy_capture_cursor_session_v1_listener cs_l = { c_enter, c_leave, c_pos, c_hot };

/* Does nothing on a seat with no pointer; the cursor call tries again later. */
void wlr_begin_cursor(stream *s) {
  output *o = wlr_find(&s->k, s->out_id);
  if (!o || !(s->k.caps & WL_SEAT_CAPABILITY_POINTER)) return;
  struct ext_image_capture_source_v1 *src = ext_output_image_capture_source_manager_v1_create_source(s->k.src, o->o);
  s->ptr = wl_seat_get_pointer(s->k.seat);
  s->cs = ext_image_copy_capture_manager_v1_create_pointer_cursor_session(s->k.copy, src, s->ptr);
  ext_image_copy_capture_cursor_session_v1_add_listener(s->cs, &cs_l, s);
  s->cg.ses = ext_image_copy_capture_cursor_session_v1_get_capture_session(s->cs);
  wlr_listen(&s->cg);
  ext_image_capture_source_v1_destroy(src);
}
static int32_t cursor(stream *s, uint64_t end, uint64_t known, bv_cursor *info, uint8_t *buf, size_t cap) {
  grab *g = &s->cg;
  for (;;) {
    if (s->stop) return bv_set_error(BV_E_GONE, "the stream was stopped");
    if (!s->cs) wlr_begin_cursor(s);
    if (g->state == READY) {
      wlr_settle(g); free(s->img); s->img = malloc(g->len);
      if (!s->img) return BV_E_FAIL;
      memcpy(s->img, g->px, g->len); s->serial++;
      if (g->shm_fmt == DRM_FORMAT_ABGR8888 || g->shm_fmt == DRM_FORMAT_XBGR8888)
        for (size_t i = 0; i < g->len; i += 4) { uint8_t t = s->img[i]; s->img[i] = s->img[i + 2]; s->img[i + 2] = t; }
      s->last.width = (uint32_t)(g->len / 4 / (size_t)(g->h ? g->h : 1)); s->last.height = (uint32_t)g->h;
      s->last.hot_x = (uint32_t)(s->hx < 0 ? 0 : s->hx); s->last.hot_y = (uint32_t)(s->hy < 0 ? 0 : s->hy);
    } else if (g->state == FAILED) wlr_settle(g);
    if (g->ses && !g->stopped && g->state != WAITING) {
      if (g->fresh) { wlr_drop_buffer(g); g->fresh = 0; if (g->w > 0 && g->h > 0) wlr_shm_buffer(&s->k, g); }
      if (g->buf && s->inside) wlr_ask(g);
    }
    if (s->serial && (s->moved || s->serial != known)) {
      int w = s->w, h = s->h, x = s->cx, y = s->cy; bv_cursor o = s->last;
      o.serial = s->serial; o.visible = s->inside && x >= 0 && y >= 0 && x < w && y < h;
      o.x = x < 0 ? 0 : x >= w ? 65535 : (int32_t)((x * 65535ll + (w - 1) / 2) / (w - 1));
      o.y = y < 0 ? 0 : y >= h ? 65535 : (int32_t)((y * 65535ll + (h - 1) / 2) / (h - 1));
      size_t n = (size_t)o.width * o.height * 4;
      if (o.serial != known && n > cap) return BV_E_SPACE;
      s->moved = 0; *info = o;
      if (o.serial == known) return 1;
      memcpy(buf, s->img, n);
      return (int32_t)n;
    }
    int64_t left = wlr_ms_left(end);
    if (!left) { wl_display_flush(s->k.d); return 0; }
    /* The wake fd belongs to the capture thread, so look at `stop` twice a second instead. */
    if (wlr_nap(&s->k, -1, left > 500 ? 500 : left) < 0) return bv_set_error(BV_E_GONE, "the compositor went away");
  }
}
int32_t bv_wlr_host_cursor(uint64_t id, uint32_t ms, uint64_t known, bv_cursor *info, uint8_t *buf, size_t cap) {
  uint64_t end = bv_now() + ms * 1000000ull; stream *s = wlr_hold(id);
  if (!s) return BV_E_GONE;
  pthread_mutex_lock(&s->cur_lock);
  int32_t r = cursor(s, end, known, info, buf, cap);
  pthread_mutex_unlock(&s->cur_lock);
  wlr_release(s);
  return r;
}

/* ---- open ---- */
static void key_map(void *d, struct wl_keyboard *k, uint32_t f, int32_t fd, uint32_t n) {
  char *p = f == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 ? mmap(NULL, n, PROT_READ, MAP_PRIVATE, fd, 0) : MAP_FAILED;
  if (p != MAP_FAILED) {
    if (!xmap) xmap = xkb_keymap_new_from_buffer(xctx, p, strnlen(p, n), XKB_KEYMAP_FORMAT_TEXT_V1, 0);
    munmap(p, n);
  }
  close(fd);
}
static void k_enter(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *f, struct wl_array *a) {}
static void k_leave(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *f) {}
static void k_key(void *d, struct wl_keyboard *k, uint32_t s, uint32_t t, uint32_t c, uint32_t v) {}
static void k_mods(void *d, struct wl_keyboard *k, uint32_t s, uint32_t a, uint32_t b, uint32_t c, uint32_t g) {}
static void k_rep(void *d, struct wl_keyboard *k, int32_t r, int32_t w) {}
static const struct wl_keyboard_listener kb_l = { key_map, k_enter, k_leave, k_key, k_mods, k_rep };

static void set_keymap(struct zwp_virtual_keyboard_v1 *k, const char *text) {
  size_t n = strlen(text) + 1; int fd = memfd_create("keymap", MFD_CLOEXEC);
  if (fd < 0) return;
  if (write(fd, text, n) == (ssize_t)n) zwp_virtual_keyboard_v1_keymap(k, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, (uint32_t)n);
  wl_display_flush(in.d); close(fd);
}
void wlr_input_close(void) {
  pthread_mutex_lock(&lock);
  if (xst) xkb_state_unref(xst);
  if (xmap) xkb_keymap_unref(xmap);
  if (xctx) xkb_context_unref(xctx);
  xst = NULL; xmap = NULL; xctx = NULL; vp = NULL; vk = vtext = NULL;
  memset(held, 0, sizeof held); memset(mods, 0, sizeof mods); held_btn = 0;
  wlr_hang_up(&in);
  pthread_mutex_unlock(&lock);
}
int32_t wlr_input_open(void) {
  int32_t r = wlr_dial(&in);
  if (r < 0) return r;
  if (!in.copy || !in.src || !in.vpm || !in.vkm || !in.seat || !in.shm) {
    wlr_input_close();
    return bv_set_error(BV_E_UNSUPPORTED, "this compositor doesn't offer direct screen capture and input");
  }
  /* Type with the layout the person already uses. */
  xctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
  struct wl_keyboard *kb = in.caps & WL_SEAT_CAPABILITY_KEYBOARD ? wl_seat_get_keyboard(in.seat) : NULL;
  if (kb) { wl_keyboard_add_listener(kb, &kb_l, NULL); wl_display_roundtrip(in.d); wl_keyboard_release(kb); }
  if (!xmap) xmap = xkb_keymap_new_from_names(xctx, NULL, 0);
  xst = xmap ? xkb_state_new(xmap) : NULL;
  char *text = xmap ? xkb_keymap_get_as_string(xmap, XKB_KEYMAP_FORMAT_TEXT_V1) : NULL;
  if (!xst || !text) { free(text); wlr_input_close(); return bv_set_error(BV_E_FAIL, "no usable keyboard layout"); }
  vk = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(in.vkm, in.seat); set_keymap(vk, text); free(text);
  bv_lock_mods(xmap, locks);
  vp = zwlr_virtual_pointer_manager_v1_create_virtual_pointer(in.vpm, in.seat);
  if (wl_display_roundtrip(in.d) < 0) { wlr_input_close(); return bv_set_error(BV_E_PERMISSION, "the compositor refused remote input"); }
  return 0;
}
int32_t wlr_monitors(char *out, size_t cap) {
  int k = 0, n = 0; out[0] = 0;
  pthread_mutex_lock(&lock);
  int r = in.d ? wl_display_roundtrip(in.d) : -1;
  if (r >= 0) { wlr_watch_outputs(&in); r = wl_display_roundtrip(in.d); }
  for (int i = 0; r >= 0 && i < MAX_OUT; i++) {
    const output *o = &in.out[i];
    if (!o->o || !o->w || !o->lw || (size_t)k + 400 > cap) continue;
    int w = o->transform & 1 ? o->h : o->w, h = o->transform & 1 ? o->w : o->h;
    k += snprintf(out + k, cap - (size_t)k, "%s{\"id\":%u,\"name\":\"%s\",\"x\":%d,\"y\":%d,\"width\":%d,\"height\":%d,\"scale\":%.3f,\"transform\":%d,\"refresh\":%d,\"primary\":%s}",
                  n ? "," : "", o->id, o->name, o->lx, o->ly, w, h, (double)w / o->lw, o->transform, o->mhz ? (o->mhz + 500) / 1000 : 60, n ? "false" : "true");
    n++;
  }
  pthread_mutex_unlock(&lock);
  return r < 0 ? bv_set_error(BV_E_GONE, "the compositor went away") : 0;
}

/* ---- input ---- */
static uint32_t stamp(void) { return (uint32_t)(bv_now() / 1000000); }
static void send_mods(void) {
  uint32_t m[4] = { xkb_state_serialize_mods(xst, XKB_STATE_MODS_DEPRESSED), xkb_state_serialize_mods(xst, XKB_STATE_MODS_LATCHED),
                    xkb_state_serialize_mods(xst, XKB_STATE_MODS_LOCKED), xkb_state_serialize_layout(xst, XKB_STATE_LAYOUT_EFFECTIVE) };
  if (memcmp(m, mods, sizeof m)) { memcpy(mods, m, sizeof m); zwp_virtual_keyboard_v1_modifiers(vk, m[0], m[1], m[2], m[3]); }
}
static void key(uint32_t code, int down) { /* evdev code */
  uint8_t bit = (uint8_t)(1 << (code & 7));
  if (code > 247 || !!(held[code >> 3] & bit) == down) return;
  held[code >> 3] ^= bit;
  zwp_virtual_keyboard_v1_key(vk, stamp(), code, (uint32_t)down);
  xkb_state_update_key(xst, code + 8, down ? XKB_KEY_DOWN : XKB_KEY_UP);
  send_mods();
}
/* Typed characters use a second keyboard whose keys are exactly those characters, whatever the layout. */
static void type_text(const uint32_t *cp, int n) {
  char map[16384]; int k = 0;
#define PUT(...) k += snprintf(map + k, sizeof map - (size_t)k, __VA_ARGS__)
  PUT("xkb_keymap {\nxkb_keycodes \"b\" { minimum = 8; maximum = 255;\n");
  for (int i = 0; i < n; i++) PUT("<K%d> = %d;\n", i, i + 9);
  PUT("};\nxkb_types \"b\" { include \"complete\" };\nxkb_compatibility \"b\" { include \"complete\" };\nxkb_symbols \"b\" {\n");
  for (int i = 0; i < n; i++) {
    if (cp[i] == '\n' || cp[i] == '\r' || cp[i] == '\t') PUT("key <K%d> { [ %s ] };\n", i, cp[i] == '\t' ? "Tab" : "Return");
    else PUT("key <K%d> { [ U%04X ] };\n", i, cp[i]);
  }
  PUT("};\n};\n");
  if (!vtext) vtext = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(in.vkm, in.seat);
  set_keymap(vtext, map);
  for (int i = 0; i < n; i++) for (uint32_t down = 1; down < 2; down--) zwp_virtual_keyboard_v1_key(vtext, stamp(), (uint32_t)i + 1, down);
}
static void button(uint32_t b, int down) {
  static const uint32_t code[] = { 0, 0x110, 0x112, 0x111, 0x113, 0x114 }; uint8_t bit = (uint8_t)(1 << b);
  if (!!(held_btn & bit) == down) return;
  held_btn ^= bit; zwlr_virtual_pointer_v1_button(vp, stamp(), code[b], (uint32_t)down);
}
static void scroll(uint32_t axis, int v) {
  if (!v) return;
  if (v % 120 == 0) {
    zwlr_virtual_pointer_v1_axis_source(vp, WL_POINTER_AXIS_SOURCE_WHEEL);
    zwlr_virtual_pointer_v1_axis_discrete(vp, stamp(), axis, wl_fixed_from_int(v / 8), v / 120);
  } else {
    zwlr_virtual_pointer_v1_axis_source(vp, WL_POINTER_AXIS_SOURCE_CONTINUOUS);
    zwlr_virtual_pointer_v1_axis(vp, stamp(), axis, wl_fixed_from_double(v / 8.0));
  }
}
/* A position on one monitor, as a share of the whole layout, aimed at the pixel's centre. */
static void point(const output *o, const bv_input *e) {
  int x0 = 1 << 30, y0 = 1 << 30, x1 = -(1 << 30), y1 = -(1 << 30);
  for (int i = 0; i < MAX_OUT; i++) if (in.out[i].o && in.out[i].lw) {
    const output *q = &in.out[i];
    if (q->lx < x0) x0 = q->lx;
    if (q->ly < y0) y0 = q->ly;
    if (q->lx + q->lw > x1) x1 = q->lx + q->lw;
    if (q->ly + q->lh > y1) y1 = q->ly + q->lh;
  }
  int w = o->transform & 1 ? o->h : o->w, h = o->transform & 1 ? o->w : o->h;
  double x = (e->x < 0 ? 0 : e->x > 65535 ? 65535 : e->x) / 65535.0, y = (e->y < 0 ? 0 : e->y > 65535 ? 65535 : e->y) / 65535.0;
  x = o->lx - x0 + (x * (w - 1) + 0.5) / w * o->lw; y = o->ly - y0 + (y * (h - 1) + 0.5) / h * o->lh;
  zwlr_virtual_pointer_v1_motion_absolute(vp, stamp(), (uint32_t)(x * 256), (uint32_t)(y * 256), (uint32_t)(x1 - x0) * 256, (uint32_t)(y1 - y0) * 256);
}
int32_t bv_wlr_host_input(uint64_t id, const bv_input *ev, size_t n) {
  uint32_t target = 0, text[MAX_TEXT]; int nt = 0;
  if (id) { stream *s = wlr_hold(id); if (!s) return BV_E_GONE; target = s->out_id; wlr_release(s); }
  pthread_mutex_lock(&lock);
  if (!in.d || wlr_nap(&in, -1, 0) < 0) { pthread_mutex_unlock(&lock); return bv_set_error(BV_E_GONE, "the compositor went away"); }
  wlr_watch_outputs(&in);
  const output *o = wlr_find(&in, target);
  if (o && !o->lw) o = NULL;
  for (size_t i = 0; i < n; i++) {
    const bv_input *e = &ev[i]; int moved = 1;
    if (nt && (e->type != BV_IN_TEXT || nt == MAX_TEXT)) { type_text(text, nt); nt = 0; }
    switch (e->type) {
    case BV_IN_MOVE: if (o) point(o, e); break;
    case BV_IN_REL_MOVE: zwlr_virtual_pointer_v1_motion(vp, stamp(), e->x / 256, e->y / 256); break; /* 16.16 to 24.8 */
    case BV_IN_BUTTON:
      if (e->code < 1 || e->code > 5) { moved = 0; break; }
      if (o && !(e->flags & BV_IN_NO_POS)) { point(o, e); zwlr_virtual_pointer_v1_frame(vp); }
      button(e->code, e->value != 0); break;
    case BV_IN_SCROLL: scroll(WL_POINTER_AXIS_VERTICAL_SCROLL, e->y); scroll(WL_POINTER_AXIS_HORIZONTAL_SCROLL, e->x); break;
    case BV_IN_KEY: { /* apps repeat held keys themselves */
      uint32_t c = bv_hid_to_evdev(e->code);
      if (c && e->value != 2) key(c, e->value != 0);
      moved = 0; break;
    }
    case BV_IN_TEXT:
      if ((e->code >= 0x20 && e->code != 0x7f && e->code <= 0x10ffff) || e->code == '\n' || e->code == '\r' || e->code == '\t') text[nt++] = e->code;
      moved = 0; break;
    case BV_IN_RELEASE_ALL:
      for (uint32_t k = 0; k < 248; k++) key(k, 0);
      for (uint32_t b = 1; b <= 5; b++) button(b, 0);
      if (bv_lock_state(xst, locks, 0, BV_LOCKS_NONE)) send_mods(); /* this keyboard outlives the viewer, so its Caps Lock would too */
      break;
    case BV_IN_LOCKS: if (bv_lock_state(xst, locks, e->code, (uint32_t)e->value & 7)) send_mods(); moved = 0; break;
    default: moved = 0;
    }
    if (moved) zwlr_virtual_pointer_v1_frame(vp);
  }
  if (nt) type_text(text, nt);
  int r = wl_display_flush(in.d);
  pthread_mutex_unlock(&lock);
  return r < 0 && errno != EAGAIN ? bv_set_error(BV_E_GONE, "the compositor went away") : 0;
}
