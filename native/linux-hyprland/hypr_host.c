/* Hyprland host: captures a monitor or a workspace into GPU memory, encodes it there, and injects input.
 *
 * Capture    ext-image-copy-capture. The compositor answers only when the picture changed.
 * Workspaces One a monitor is showing is captured from that monitor. A hidden one, or one wanted at another
 *            size, is borrowed onto a temporary headless output and put back afterwards.
 * Restore    A small guard process holds a pipe to us. It puts the layout back when we die, even by SIGKILL.
 * Threads    Video, cursor and input each have their own Wayland connection and lock, so none waits for another. */
#include "bv_codec.h"
#include "bv_linux.h"
#include <drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <gbm.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xf86drm.h>
#include <xkbcommon/xkbcommon.h>
#include "ext-image-capture-source-v1-client.h"
#include "ext-image-copy-capture-v1-client.h"
#include "linux-dmabuf-v1-client.h"
#include "virtual-keyboard-unstable-v1-client.h"
#include "wlr-virtual-pointer-unstable-v1-client.h"

int bv_dl_gbm(void);
#define PREFIX "BloodVNC-"
#define COUNT(a) (sizeof(a) / sizeof *(a))

/* ---- Hyprland's control socket ---------------------------------------------------------------- */
static struct sockaddr_un ctl_addr, ev_addr;

/* Async-signal-safe: the guard runs it after fork. Returns the reply's length, or -1. */
static ssize_t ctl_raw(const char *cmd, size_t len, char *out, size_t cap) {
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0); size_t n = 0; ssize_t r = -1;
  if (fd < 0) return -1;
  if (connect(fd, (struct sockaddr *)&ctl_addr, sizeof ctl_addr) == 0 && write(fd, cmd, len) == (ssize_t)len)
    while (n < cap && ((r = read(fd, out + n, cap - n)) > 0 || (r < 0 && errno == EINTR))) if (r > 0) n += (size_t)r;
  close(fd);
  return r < 0 ? -1 : (ssize_t)n;
}
/* Malloc'd reply, or NULL. */
static char *ctl(const char *fmt, ...) {
  char cmd[4096]; va_list ap; va_start(ap, fmt); int n = vsnprintf(cmd, sizeof cmd, fmt, ap); va_end(ap);
  enum { CAP = 1 << 20 }; char *out = n < (int)sizeof cmd ? malloc(CAP) : NULL; if (!out) return NULL;
  ssize_t r = ctl_raw(cmd, (size_t)n, out, CAP - 1);
  if (r < 0) { free(out); return NULL; }
  out[r] = 0; return realloc(out, (size_t)r + 1);
}
static int ctl_ok(const char *cmd) { char *r = ctl("%s", cmd); int ok = r && !strncmp(r, "ok", 2); free(r); return ok; }
static int events_open(void) {
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  if (fd >= 0 && connect(fd, (struct sockaddr *)&ev_addr, sizeof ev_addr) < 0) { close(fd); fd = -1; }
  return fd;
}

/* ---- Just enough JSON to read hyprctl's replies ------------------------------------------------ */
static const char *js_skip(const char *p) { /* past one value */
  int depth = 0;
  for (; *p; p++) {
    if (*p == '"') { for (p++; *p && *p != '"'; p++) if (*p == '\\' && p[1]) p++; if (!*p) return p; if (!depth) return p + 1; }
    else if (*p == '{' || *p == '[') depth++;
    else if (*p == '}' || *p == ']') { if (!depth) return p; if (!--depth) return p + 1; }
    else if (*p == ',' && !depth) return p;
  }
  return p;
}
static const char *js_ws(const char *p) { while (*p == ' ' || *p == '\n' || *p == '\t' || *p == '\r' || *p == ',') p++; return p; }
static const char *js_get(const char *o, const char *key) { /* value of key in the object at o */
  size_t n = strlen(key); if (!o || *(o = js_ws(o)) != '{') return NULL;
  for (o = js_ws(o + 1); *o == '"'; o = js_ws(js_skip(o))) {
    int hit = !strncmp(o + 1, key, n) && o[1 + n] == '"';
    o = js_ws(js_skip(o)); if (*o != ':') return NULL;
    o = js_ws(o + 1); if (hit) return o;
  }
  return NULL;
}
static const char *js_first(const char *a) { if (!a || *(a = js_ws(a)) != '[') return NULL; a = js_ws(a + 1); return *a == '{' ? a : NULL; }
static const char *js_next(const char *e) { e = js_ws(js_skip(e)); return *e == '{' ? e : NULL; }
static double js_num(const char *o, const char *key) { const char *v = js_get(o, key); return v ? strtod(v, NULL) : 0; }
static int js_true(const char *o, const char *key) { const char *v = js_get(o, key); return v && *v == 't'; }
/* Copies a string still escaped, so it can go straight into other JSON. */
static const char *js_str(const char *o, const char *key, char *out, size_t cap) {
  const char *v = js_get(o, key); size_t n = 0; *out = 0;
  if (!v || *v != '"') return out;
  const char *e = js_skip(v) - 1; v++;
  while (v < e) { size_t k = *v == '\\' ? (v[1] == 'u' ? 6 : 2) : 1; if (n + k >= cap || v + k > e) break; memcpy(out + n, v, k); n += k; v += k; }
  while (n && ((unsigned char)out[n - 1] & 0xC0) == 0x80 && ((unsigned char)*v & 0xC0) == 0x80) n--; /* no half characters */
  out[n] = 0; return out;
}

/* ---- Wayland connection ------------------------------------------------------------------------ */
typedef struct { struct wl_output *o; uint32_t global; char name[64]; } output;
typedef struct {
  struct wl_display *d; struct wl_registry *reg; struct wl_seat *seat; struct wl_shm *shm;
  struct zwp_linux_dmabuf_v1 *dma;
  struct ext_output_image_capture_source_manager_v1 *src; struct ext_image_copy_capture_manager_v1 *copy;
  struct zwlr_virtual_pointer_manager_v1 *vptr; struct zwp_virtual_keyboard_manager_v1 *vkbd;
  output out[16];
} conn;

static void o_geo(void *d, struct wl_output *o, int32_t a, int32_t b, int32_t c, int32_t e, int32_t f, const char *g, const char *h, int32_t i) {}
static void o_mode(void *d, struct wl_output *o, uint32_t a, int32_t b, int32_t c, int32_t e) {}
static void o_done(void *d, struct wl_output *o) {}
static void o_scale(void *d, struct wl_output *o, int32_t s) {}
static void o_name(void *d, struct wl_output *o, const char *n) { snprintf(((output *)d)->name, sizeof ((output *)d)->name, "%s", n); }
static void o_desc(void *d, struct wl_output *o, const char *n) {}
static const struct wl_output_listener output_l = { o_geo, o_mode, o_done, o_scale, o_name, o_desc };

static void r_add(void *data, struct wl_registry *r, uint32_t id, const char *i, uint32_t v) {
  conn *c = data;
#define BIND(field, iface, ver) if (!strcmp(i, iface.name)) { if (!c->field) c->field = wl_registry_bind(r, id, &iface, v < (ver) ? v : (ver)); return; }
  BIND(seat, wl_seat_interface, 5) BIND(shm, wl_shm_interface, 1) BIND(dma, zwp_linux_dmabuf_v1_interface, 3)
  BIND(src, ext_output_image_capture_source_manager_v1_interface, 1) BIND(copy, ext_image_copy_capture_manager_v1_interface, 1)
  BIND(vptr, zwlr_virtual_pointer_manager_v1_interface, 2) BIND(vkbd, zwp_virtual_keyboard_manager_v1_interface, 1)
#undef BIND
  if (!strcmp(i, wl_output_interface.name) && v >= 4)
    for (size_t k = 0; k < COUNT(c->out); k++) if (!c->out[k].o) {
      c->out[k] = (output){ wl_registry_bind(r, id, &wl_output_interface, 4), id, "" };
      wl_output_add_listener(c->out[k].o, &output_l, &c->out[k]); break;
    }
}
static void r_del(void *data, struct wl_registry *r, uint32_t id) {
  conn *c = data;
  for (size_t k = 0; k < COUNT(c->out); k++) if (c->out[k].o && c->out[k].global == id) { wl_output_release(c->out[k].o); c->out[k].o = NULL; }
}
static const struct wl_registry_listener reg_l = { r_add, r_del };

static void conn_close(conn *c) { if (c->d) wl_display_disconnect(c->d); memset(c, 0, sizeof *c); } /* the compositor drops our objects */
static int conn_open(conn *c) {
  memset(c, 0, sizeof *c);
  if (!(c->d = wl_display_connect(NULL))) return -1;
  c->reg = wl_display_get_registry(c->d); wl_registry_add_listener(c->reg, &reg_l, c);
  if (wl_display_roundtrip(c->d) < 0 || wl_display_roundtrip(c->d) < 0) { conn_close(c); return -1; }
  return 0;
}
static struct wl_output *conn_output(conn *c, const char *name) {
  for (size_t k = 0; k < COUNT(c->out); k++) if (c->out[k].o && !strcmp(c->out[k].name, name)) return c->out[k].o;
  return NULL;
}
/* Sleeps until Wayland, `wake` or `extra` has something, then handles Wayland's part. -1 when the connection died. */
static int conn_wait(conn *c, int wake, int extra, int64_t ns) {
  while (wl_display_prepare_read(c->d)) if (wl_display_dispatch_pending(c->d) < 0) return -1; else ns = 0;
  if (wl_display_flush(c->d) < 0 && errno != EAGAIN) { wl_display_cancel_read(c->d); return -1; }
  struct pollfd p[3] = { { wl_display_get_fd(c->d), POLLIN, 0 }, { wake, POLLIN, 0 }, { extra, POLLIN, 0 } };
  if (ns < 0) ns = 0;
  struct timespec t = { ns / 1000000000, ns % 1000000000 };
  int n = ppoll(p, 3, &t, NULL);
  if (n > 0 && p[0].revents) { if (wl_display_read_events(c->d) < 0) return -1; } else wl_display_cancel_read(c->d);
  return wl_display_dispatch_pending(c->d) < 0 ? -1 : 0;
}

/* ---- Streams ------------------------------------------------------------------------------------ */
typedef struct {
  struct ext_image_capture_source_v1 *src; struct ext_image_copy_capture_session_v1 *ses; struct ext_image_copy_capture_frame_v1 *frame;
  uint32_t nw, nh; uint32_t fmt; uint64_t mods[64]; int nmods; int shm_ok; dev_t dev; /* what the compositor asks for */
  int changed, ready, failed, stopped; uint64_t stamp;
} capture;

typedef struct {
  uint64_t id; int slot; atomic_int dead; int wake; bv_stream_config cfg;
  char out[64], ws[64];        /* output being captured; workspace followed, "" for a monitor */
  int64_t monitor_id;
  /* video */
  pthread_mutex_t mu; conn c; capture cap; int ev; char evbuf[4096]; size_t evn; int stale;
  struct gbm_device *gbm; int drm; struct { struct gbm_bo *bo; struct wl_buffer *buf; bvc_dmabuf dma; } b[2]; int cur; uint8_t *shm; /* b[cur] is the one to capture into; shm uses only b[0] */ size_t shm_len; int linear, use_shm;
  uint32_t w, h, ew, eh; bvc_encoder *enc; int codec, resized, encoded;
  bvc_packet pend; int has_pend; bv_frame info; uint64_t frame_id, last_ns; int backoff;
  atomic_int want_key, want_kbps, max_fps; int kbps;
  /* borrowed output */
  int guard_fd; pid_t guard; char undo[4096], home[64], focus[64]; int shown, px, py;
  char woke[64]; uint64_t lost; /* a screen we turned on; when the monitor vanished */
  /* cursor */
  atomic_int cagain; /* the monitor came back: open the pointer capture again */
  pthread_mutex_t cmu; conn cc; capture ccap; struct ext_image_copy_capture_cursor_session_v1 *cs; struct wl_buffer *cbuf; uint8_t *cpix; size_t ccap_len;
  uint32_t cw, ch, chw, chh; uint8_t *cimg; int cx, cy, chx, chy, cvis, cmoved, painted, wasrel; uint64_t cserial; double lx, ly, lw, lh; char cout[64];
  /* input, guarded by in.mu */
  struct zwlr_virtual_pointer_v1 *ptr; char pout[64]; uint8_t keys[768]; uint32_t buttons; int32_t accx, accy; atomic_int rel; /* rel: the viewer has captured the pointer */
} stream;

static stream *slots[8]; static pthread_mutex_t table = PTHREAD_MUTEX_INITIALIZER; static uint64_t next_id = 1;
static atomic_int users[COUNT(slots)];
static struct { pthread_mutex_t mu; conn c; struct zwp_virtual_keyboard_v1 *kb, *text; struct xkb_context *xkb; struct xkb_keymap *map; struct xkb_state *st; } in = { .mu = PTHREAD_MUTEX_INITIALIZER };

static stream *hold(uint64_t id) {
  stream *s = NULL; pthread_mutex_lock(&table);
  for (size_t i = 0; i < COUNT(slots); i++) if (slots[i] && slots[i]->id == id && !slots[i]->dead) { s = slots[i]; users[i]++; }
  pthread_mutex_unlock(&table);
  return s;
}
static void drop(stream *s) { users[s->slot]--; }
#define HOLD(s, id) stream *s = hold(id); if (!s) return bv_set_error(BV_E_GONE, "the stream has ended")

/* ---- Borrowing a workspace ---------------------------------------------------------------------- */
/* Lua string literal, so a workspace name can't end the string or, with a ';', the batched command. */
static const char *lua_q(const char *s, char *out, size_t cap) {
  size_t n = 0; out[n++] = '"';
  for (; *s && n + 6 < cap; s++) if (*s == '"' || *s == '\\' || *s == ';' || (unsigned char)*s < 32) n += (size_t)snprintf(out + n, cap - n, "\\%03d", (unsigned char)*s); else out[n++] = *s;
  out[n++] = '"'; out[n] = 0; return out;
}
/* Runs `undo` once the pipe closes without a goodbye byte. Only async-signal-safe calls after fork. */
static int guard_start(stream *s) {
  int p[2]; if (pipe2(p, O_CLOEXEC) < 0) return -1;
  size_t len = strlen(s->undo); pid_t pid = fork();
  if (pid < 0) { close(p[0]); close(p[1]); return -1; }
  if (pid == 0) {
    setsid();
    struct sigaction ign = { .sa_handler = SIG_IGN }; int sig[] = { SIGTERM, SIGINT, SIGHUP, SIGPIPE, SIGQUIT };
    for (size_t i = 0; i < COUNT(sig); i++) sigaction(sig[i], &ign, NULL);
    sigset_t none; sigemptyset(&none); sigprocmask(SIG_SETMASK, &none, NULL);
    if (p[0] != 3) dup2(p[0], 3);
    close_range(4, ~0u, 0); int nul = open("/dev/null", O_RDWR); for (int i = 0; i < 3; i++) dup2(nul, i);
    char b, r[512]; ssize_t n; while ((n = read(3, &b, 1)) < 0 && errno == EINTR) {}
    if (n == 0) ctl_raw(s->undo, len, r, sizeof r);
    _exit(0);
  }
  close(p[0]); s->guard_fd = p[1]; s->guard = pid;
  return 0;
}
static void give_back(stream *s) {
  if (!s->undo[0]) return;
  char *r = ctl("%s", s->undo); s->undo[0] = 0;
  if (!r || strstr(r, "rror")) fprintf(stderr, "bloodvnc: putting the layout back: %.300s\n", r ? r : "no answer");
  free(r);
  if (s->guard_fd >= 0) { if (write(s->guard_fd, "k", 1) < 0) {} close(s->guard_fd); s->guard_fd = -1; while (waitpid(s->guard, NULL, 0) < 0 && errno == EINTR) {} }
}
/* Shows workspace `ws` on a headless output at w x h. s->home is the monitor it lives on, s->focus the one in use. */
static int32_t borrow(stream *s, const char *ws, uint32_t w, uint32_t h, double fps, double scale) {
  char name[64], qw[160], qh[160], qf[160], cmd[1024];
  snprintf(name, sizeof name, PREFIX "%d-%d", (int)getpid(), s->slot + 1); lua_q(ws, qw, sizeof qw); lua_q(s->home, qh, sizeof qh); lua_q(s->focus, qf, sizeof qf);
  /* One request, so it can't stop half way. A workspace its monitor was showing is shown there again, unless
   * someone has picked another since. Hyprland centres the pointer when an output goes, so that is put back too. */
  snprintf(s->undo, sizeof s->undo,
    "[[BATCH]]eval local a=hl.get_active_monitor() local ours=a and a.name==\"%s\" local w=hl.get_workspace(%s) local h=hl.get_monitor(%s) "
    "if h and w and w.monitor and w.monitor.name==\"%s\" then local v=h.active_workspace hl.dispatch(hl.dsp.workspace.move({workspace=%s,monitor=%s})) "
    "if %s and v and (v.windows==0 or v.id==bloodvnc_fill%d) then h:set_workspace(%s) "
    "elseif v then h:set_workspace(v.id>0 and tostring(v.id) or \"name:\"..v.name) end end " /* moving the workspace in use also shows it */
    "if ours then hl.dispatch(hl.dsp.focus({monitor=%s})) end "
    "local p=hl.get_cursor_pos() bloodvnc_x,bloodvnc_y=p.x,p.y if ours or p.x>=20000 then bloodvnc_x,bloodvnc_y=%d,%d end "
    ";output remove %s;eval hl.dispatch(hl.dsp.cursor.move({x=bloodvnc_x,y=bloodvnc_y}))",
    name, qw, qh, name, qw, qh, s->shown ? "true" : "false", s->slot, qw, qf, s->px, s->py, name);
  if (guard_start(s) < 0) { s->undo[0] = 0; return bv_set_error(BV_E_FAIL, "couldn't start the layout guard"); }
  /* Far from every real monitor, so a local mouse can't wander onto it. */
  snprintf(cmd, sizeof cmd, "eval hl.monitor({output=\"%s\",mode=\"%ux%u@%.0f\",position=\"%dx%d\",scale=%.3f})", name, w, h, fps, 20000 + s->slot * 8000, 20000 + (int)getpid() % 16 * 5000, scale);
  if (!ctl_ok(cmd)) goto fail;
  snprintf(cmd, sizeof cmd, "output create headless %s", name); if (!ctl_ok(cmd)) goto fail;
  snprintf(cmd, sizeof cmd, "eval local m=hl.get_monitor(\"%s\") if not m then error(\"no output\") end m:set_workspace(%s) "
    "local v=hl.get_monitor(%s).active_workspace bloodvnc_fill%d=v and v.id", name, qw, qh, s->slot);
  for (int i = 0; !ctl_ok(cmd); i++) { if (i == 50) goto fail; usleep(10000); }
  snprintf(s->out, sizeof s->out, "%s", name);
  return 0;
fail:
  give_back(s);
  return bv_set_error(BV_E_FAIL, "Hyprland refused a temporary output");
}

static void wake_screen(stream *s, const char *mon, const char *name) {
  char q[160]; if (!js_get(mon, "dpmsStatus") || js_true(mon, "dpmsStatus")) return;
  free(ctl("eval hl.dispatch(hl.dsp.dpms({action=\"on\",monitor=%s}))", lua_q(name, q, sizeof q)));
  snprintf(s->woke, sizeof s->woke, "%s", name);
  char *mons = ctl("j/monitors"), *pos = ctl("j/cursorpos"); s->px = (int)js_num(pos, "x"); s->py = (int)js_num(pos, "y"); s->focus[0] = 0;
  for (const char *m = js_first(mons); m; m = js_next(m)) if (js_true(m, "focused")) js_str(m, "name", s->focus, sizeof s->focus);
  free(mons); free(pos);
}
/* Turns a screen we woke back off, unless someone has unlocked the computer or another stream shows it. */
static void sleep_screen(stream *s) {
  char q[160]; if (!s->woke[0]) return;
  pthread_mutex_lock(&table); int busy = 0;
  for (size_t i = 0; i < COUNT(slots); i++) if (slots[i] && slots[i] != s && !strcmp(slots[i]->out, s->woke)) { snprintf(slots[i]->woke, sizeof s->woke, "%s", s->woke); busy = 1; }
  pthread_mutex_unlock(&table);
  char *lock = ctl("j/locked");
  if (!busy && js_true(lock, "locked")) free(ctl("eval hl.dispatch(hl.dsp.dpms({action=\"off\",monitor=%s}))", lua_q(s->woke, q, sizeof q)));
  free(lock);
}
static const char *monitor_by(const char *mons, const char *name, int64_t id) {
  char n[64];
  for (const char *m = js_first(mons); m; m = js_next(m)) if (name ? !strcmp(js_str(m, "name", n, sizeof n), name) : (int64_t)js_num(m, "id") == id) return m;
  return NULL;
}
static int shows(const char *mon, const char *ws) { char n[64]; return mon && !strcmp(js_str(js_get(mon, "activeWorkspace"), "name", n, sizeof n), ws); }

/* Decides which output to capture, borrowing one if needed. */
static int32_t resolve(stream *s) {
  char home[64], *mons, *wss; int32_t r = BV_E_GONE; const char *m, *w; int tries = 0;
again:
  mons = ctl("j/monitors"); wss = ctl("j/workspaces"); m = w = NULL;
  if (!mons || !wss) { r = bv_set_error(BV_E_GONE, "Hyprland isn't answering"); goto out; }
  if (s->cfg.target_kind != BV_TARGET_WORKSPACE) { /* DESKTOP is the monitor in use: four screens in one picture would be unreadable */
    if (s->cfg.target_kind == BV_TARGET_MONITOR) m = monitor_by(mons, NULL, s->cfg.target_id);
    else for (m = js_first(mons); m && !js_true(m, "focused"); m = js_next(m)) {}
    if (!m) { bv_set_error(r, "that monitor is gone"); goto out; }
    js_str(m, "name", s->out, sizeof s->out); wake_screen(s, m, s->out); r = 0; goto out;
  }
  for (w = js_first(wss); w && (int64_t)js_num(w, "id") != s->cfg.target_id; w = js_next(w)) {}
  if (!w) { bv_set_error(r, "that workspace is gone"); goto out; }
  js_str(w, "name", s->ws, sizeof s->ws); js_str(w, "monitor", home, sizeof home); m = monitor_by(mons, home, 0);
  s->shown = shows(m, s->ws); s->focus[0] = 0; char *pos = ctl("j/cursorpos"); s->px = (int)js_num(pos, "x"); s->py = (int)js_num(pos, "y"); free(pos);
  for (const char *q = js_first(mons); q; q = js_next(q)) if (js_true(q, "focused")) js_str(q, "name", s->focus, sizeof s->focus);
  if (!strncmp(home, PREFIX, sizeof PREFIX - 1)) { /* a stream has it already, often this viewer's last one: take it over, and remember its real home */
    int found = 0; pthread_mutex_lock(&table);
    for (size_t i = 0; i < COUNT(slots) && !found; i++) if (slots[i] && slots[i] != s && !strcmp(slots[i]->out, home)) {
      stream *o = slots[i]; found = 1; s->shown = o->shown; snprintf(home, sizeof home, "%s", o->home);
      if (!strncmp(s->focus, PREFIX, sizeof PREFIX - 1)) { snprintf(s->focus, sizeof s->focus, "%s", o->focus); s->px = o->px; s->py = o->py; }
    }
    pthread_mutex_unlock(&table);
    if (!found && tries++ < 20) { free(mons); free(wss); usleep(50000); goto again; } /* it's being put back right now */
    if (!found) { r = bv_set_error(BV_E_FAIL, "another host is showing that workspace"); goto out; }
    m = monitor_by(mons, home, 0);
  }
  if (!m) { bv_set_error(r, "that workspace has no monitor"); goto out; }
  snprintf(s->home, sizeof s->home, "%s", home); if (!s->focus[0]) snprintf(s->focus, sizeof s->focus, "%s", home);
  if (shows(m, s->ws) && !(s->cfg.flags & BV_STREAM_DETACHED)) { snprintf(s->out, sizeof s->out, "%s", home); wake_screen(s, m, home); r = 0; goto out; }
  uint32_t W = (uint32_t)js_num(m, "width"), H = (uint32_t)js_num(m, "height"); double sc = js_num(m, "scale"), fps = js_num(m, "refreshRate");
  if ((int)js_num(m, "transform") & 1) { uint32_t t = W; W = H; H = t; }
  if (s->cfg.width && s->cfg.height) { W = s->cfg.width; H = s->cfg.height; sc = 1; }
  if (s->cfg.scale_milli) sc = s->cfg.scale_milli / 1000.0;
  if (s->max_fps) fps = s->max_fps;
  if (W > 7680) W = 7680;
  if (H > 4320) H = 4320;
  if (W < 320) W = 320;
  if (H < 200) H = 200;
  r = borrow(s, s->ws, W & ~1u, H & ~1u, fps < 1 ? 60 : fps, sc > 0 ? sc : 1);
out:
  free(mons); free(wss); return r;
}

/* ---- Capture ------------------------------------------------------------------------------------- */
static int fmt_rank(uint32_t f) {
  switch (f) { case DRM_FORMAT_XRGB8888: return 6; case DRM_FORMAT_ARGB8888: return 5; case DRM_FORMAT_XBGR8888: return 4; case DRM_FORMAT_ABGR8888: return 3;
    case DRM_FORMAT_XRGB2101010: return 2; case DRM_FORMAT_XBGR2101010: return 1; }
  return 0;
}
static void s_size(void *d, struct ext_image_copy_capture_session_v1 *x, uint32_t w, uint32_t h) { capture *c = d; c->nw = w; c->nh = h; }
static void s_shm(void *d, struct ext_image_copy_capture_session_v1 *x, uint32_t f) { if (f == WL_SHM_FORMAT_XRGB8888 || f == WL_SHM_FORMAT_ARGB8888) ((capture *)d)->shm_ok = (int)f + 1; }
static void s_dev(void *d, struct ext_image_copy_capture_session_v1 *x, struct wl_array *a) { if (a->size == sizeof(dev_t)) memcpy(&((capture *)d)->dev, a->data, sizeof(dev_t)); }
static void s_fmt(void *d, struct ext_image_copy_capture_session_v1 *x, uint32_t f, struct wl_array *m) {
  capture *c = d; if (fmt_rank(f) < fmt_rank(c->fmt) || !fmt_rank(f)) return;
  c->fmt = f; c->nmods = 0; uint64_t *v;
  wl_array_for_each(v, m) if (c->nmods < (int)COUNT(c->mods)) c->mods[c->nmods++] = *v;
}
static void s_done(void *d, struct ext_image_copy_capture_session_v1 *x) { ((capture *)d)->changed = 1; }
static void s_stop(void *d, struct ext_image_copy_capture_session_v1 *x) { ((capture *)d)->stopped = 1; }
static const struct ext_image_copy_capture_session_v1_listener ses_l = { s_size, s_shm, s_dev, s_fmt, s_done, s_stop };
static void f_tr(void *d, struct ext_image_copy_capture_frame_v1 *f, uint32_t t) {}
static void f_dmg(void *d, struct ext_image_copy_capture_frame_v1 *f, int32_t x, int32_t y, int32_t w, int32_t h) {}
static void f_time(void *d, struct ext_image_copy_capture_frame_v1 *f, uint32_t hi, uint32_t lo, uint32_t ns) { ((capture *)d)->stamp = (((uint64_t)hi << 32) | lo) * 1000000000ull + ns; }
static void f_ready(void *d, struct ext_image_copy_capture_frame_v1 *f) { ((capture *)d)->ready = 1; }
static void f_fail(void *d, struct ext_image_copy_capture_frame_v1 *f, uint32_t why) {
  ((capture *)d)->failed = 1; if (why == EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_STOPPED) ((capture *)d)->stopped = 1;
}
static const struct ext_image_copy_capture_frame_v1_listener frame_l = { f_tr, f_dmg, f_time, f_ready, f_fail };

static void cap_arm(capture *c, struct wl_buffer *b, uint32_t w, uint32_t h) {
  c->ready = c->failed = 0; c->stamp = 0;
  c->frame = ext_image_copy_capture_session_v1_create_frame(c->ses); ext_image_copy_capture_frame_v1_add_listener(c->frame, &frame_l, c);
  ext_image_copy_capture_frame_v1_attach_buffer(c->frame, b);
  ext_image_copy_capture_frame_v1_damage_buffer(c->frame, 0, 0, (int)w, (int)h);
  ext_image_copy_capture_frame_v1_capture(c->frame);
}
static void cap_disarm(capture *c) { if (c->frame) ext_image_copy_capture_frame_v1_destroy(c->frame); c->frame = NULL; c->ready = c->failed = 0; }
static struct wl_buffer *shm_buffer(conn *c, uint32_t w, uint32_t h, uint32_t fmt, uint8_t **pix, size_t *len) {
  *len = (size_t)w * h * 4; int fd = memfd_create("bloodvnc", MFD_CLOEXEC); struct wl_buffer *b = NULL;
  if (fd < 0 || ftruncate(fd, (off_t)*len) < 0) { if (fd >= 0) close(fd); return NULL; }
  *pix = mmap(NULL, *len, PROT_READ, MAP_SHARED, fd, 0);
  if (*pix != MAP_FAILED) {
    struct wl_shm_pool *p = wl_shm_create_pool(c->shm, fd, (int)*len);
    b = wl_shm_pool_create_buffer(p, 0, (int)w, (int)h, (int)w * 4, fmt); wl_shm_pool_destroy(p);
  } else *pix = NULL;
  close(fd); return b;
}
static void buffers_free(stream *s) {
  cap_disarm(&s->cap);
  if (s->shm) munmap(s->shm, s->shm_len);
  for (int k = 0; k < 2; k++) {
    if (s->b[k].buf) wl_buffer_destroy(s->b[k].buf);
    for (int i = 0; i < s->b[k].dma.planes; i++) close(s->b[k].dma.fd[i]);
    if (s->b[k].bo) gbm_bo_destroy(s->b[k].bo);
  }
  memset(s->b, 0, sizeof s->b); s->shm = NULL; s->cur = 0;
}
static int gpu_buffer(stream *s, int k) {
  capture *c = &s->cap; uint64_t lin = DRM_FORMAT_MOD_LINEAR;
  struct gbm_bo *bo = gbm_bo_create_with_modifiers2(s->gbm, s->w, s->h, c->fmt, s->linear ? &lin : c->mods, s->linear ? 1 : (unsigned)c->nmods, GBM_BO_USE_RENDERING);
  if (!(s->b[k].bo = bo)) return -1;
  bvc_dmabuf *b = &s->b[k].dma; *b = (bvc_dmabuf){ .width = (int)s->w, .height = (int)s->h, .fourcc = c->fmt, .modifier = gbm_bo_get_modifier(bo) };
  struct zwp_linux_buffer_params_v1 *p = zwp_linux_dmabuf_v1_create_params(s->c.dma); int n = gbm_bo_get_plane_count(bo);
  for (int i = 0; i < n && i < 4; i++) {
    b->fd[i] = gbm_bo_get_fd_for_plane(bo, i); b->offset[i] = gbm_bo_get_offset(bo, i); b->stride[i] = gbm_bo_get_stride_for_plane(bo, i); b->planes++;
    zwp_linux_buffer_params_v1_add(p, b->fd[i], (uint32_t)i, b->offset[i], b->stride[i], (uint32_t)(b->modifier >> 32), (uint32_t)b->modifier);
  }
  s->b[k].buf = zwp_linux_buffer_params_v1_create_immed(p, (int)s->w, (int)s->h, c->fmt, 0); zwp_linux_buffer_params_v1_destroy(p);
  return 0;
}
static int gpu_open(stream *s) {
  if (s->gbm) return 0;
  drmDevicePtr dev = NULL;
  if (!bv_dl_gbm() || !bv_dl_drm() || drmGetDeviceFromDevId(s->cap.dev, 0, &dev) < 0) return -1;
  if (dev->available_nodes & (1 << DRM_NODE_RENDER)) s->drm = open(dev->nodes[DRM_NODE_RENDER], O_RDWR | O_CLOEXEC);
  drmFreeDevice(&dev);
  return s->drm >= 0 && (s->gbm = gbm_create_device(s->drm)) ? 0 : -1;
}
static int buffers_alloc(stream *s) {
  capture *c = &s->cap; buffers_free(s);
  if (!c->nw || !c->nh) return -1;
  if (s->w != c->nw || s->h != c->nh || !s->enc) {
    s->w = c->nw; s->h = c->nh; double k = 1;
    if (s->cfg.width && s->cfg.height && !s->undo[0]) k = fmin(1, fmin((double)s->cfg.width / s->w, (double)s->cfg.height / s->h));
    s->ew = (uint32_t)lround(s->w * k) & ~1u; s->eh = (uint32_t)lround(s->h * k) & ~1u;
    bvc_enc_close(s->enc); s->enc = NULL; s->resized = 1; s->encoded = 0;
  }
  if (!s->use_shm && c->fmt && s->c.dma && gpu_open(s) == 0 && gpu_buffer(s, 0) == 0) { gpu_buffer(s, 1); return 0; } /* works with one, only slower under load */
  if (!c->shm_ok || !s->c.shm) return -1;
  s->use_shm = 1; s->b[0].buf = shm_buffer(&s->c, s->w, s->h, (uint32_t)c->shm_ok - 1, &s->shm, &s->shm_len);
  return s->b[0].buf ? 0 : -1;
}
static int enc_open(stream *s) {
  int order[2] = { BVC_HEVC, BVC_H264 }; char err[160] = "no codec in common", node[64]; char *rn = s->drm >= 0 ? drmGetRenderDeviceNameFromFd(s->drm) : NULL;
  snprintf(node, sizeof node, "%s", rn ? rn : "/dev/dri/renderD128"); free(rn);
  for (int hw = 1; hw >= 0 && !s->enc; hw--) for (int i = 0; i < 2 && !s->enc; i++) {
    if (!(s->cfg.codecs & (order[i] == BVC_HEVC ? BV_CODEC_HEVC : BV_CODEC_H264)) || (!hw && !s->use_shm)) continue;
    bvc_enc_config c = { .codec = order[i], .backend = s->use_shm ? (hw ? BVC_AUTO : BVC_SOFTWARE) : BVC_VAAPI, .width = (int)s->ew, .height = (int)s->eh,
      .fps = s->max_fps ? s->max_fps : 60, .kbps = s->kbps, .render_node = node };
    if ((s->enc = bvc_enc_open(&c, err, sizeof err))) s->codec = order[i];
  }
  return s->enc ? 0 : bv_set_error(BV_E_UNSUPPORTED, "no video encoder: %.150s", err);
}
static void capture_close(stream *s) { buffers_free(s); conn_close(&s->c); memset(&s->cap, 0, sizeof s->cap); }
static int32_t capture_open(stream *s) {
  if (conn_open(&s->c) < 0) return bv_set_error(BV_E_GONE, "Hyprland isn't answering");
  struct wl_output *o = conn_output(&s->c, s->out);
  if (!o || !s->c.src || !s->c.copy) return bv_set_error(o ? BV_E_UNSUPPORTED : BV_E_GONE, o ? "this Hyprland can't share its screen" : "that monitor is gone");
  s->cap.src = ext_output_image_capture_source_manager_v1_create_source(s->c.src, o);
  s->cap.ses = ext_image_copy_capture_manager_v1_create_session(s->c.copy, s->cap.src, s->cfg.flags & BV_STREAM_CURSOR_IN_VIDEO ? 1 : 0);
  ext_image_copy_capture_session_v1_add_listener(s->cap.ses, &ses_l, &s->cap);
  if (wl_display_roundtrip(s->c.d) < 0 || s->cap.stopped || !s->cap.changed) return bv_set_error(BV_E_FAIL, "Hyprland didn't start the capture");
  return 0;
}

/* A followed workspace can be switched away locally; then it has to be borrowed instead. */
static void read_events(stream *s) {
  ssize_t n;
  while (s->ev >= 0 && (n = read(s->ev, s->evbuf + s->evn, sizeof s->evbuf - 1 - s->evn)) != 0) {
    if (n < 0) return;
    s->evn += (size_t)n; s->evbuf[s->evn] = 0; char *p = s->evbuf, *e;
    for (; (e = strchr(p, '\n')); p = e + 1) if (!strncmp(p, "workspace>>", 11) || !strncmp(p, "moveworkspace>>", 15) || !strncmp(p, "focusedmon>>", 12)) s->stale = 1;
    s->evn = strlen(p); memmove(s->evbuf, p, s->evn + 1); if (s->evn > sizeof s->evbuf / 2) s->evn = 0;
  }
}
static int32_t follow(stream *s) {
  char *mons = ctl("j/monitors"); int ok = !mons || shows(monitor_by(mons, s->out, 0), s->ws); free(mons); s->stale = 0;
  if (ok) return 0;
  capture_close(s); give_back(s);
  int32_t r = resolve(s); return r < 0 ? r : capture_open(s);
}

static void encode_now(stream *s) {
  int key = atomic_exchange(&s->want_key, 0) || !s->encoded; uint64_t t = bv_now(); int r = -1;
  if (!s->enc && enc_open(s) < 0) { cap_disarm(&s->cap); s->backoff = 100; return; }
  uint64_t stamp = s->cap.stamp ? s->cap.stamp : t, gap = s->max_fps ? 1000000000ull / (unsigned)s->max_fps : 0; const bvc_dmabuf *dma = &s->b[s->cur].dma;
  cap_disarm(&s->cap);
  /* When a game fills the GPU, the compositor's copy and our colour conversion each wait a long turn for it. Asking for
   * the next copy now lets both wait at once. Only when encoding is what holds us up, so the frame rate limit still holds. */
  if (!s->use_shm && s->b[1].buf && s->encoded && s->info.encode_ns > gap) {
    s->cur ^= 1; cap_arm(&s->cap, s->b[s->cur].buf, s->w, s->h); wl_display_flush(s->c.d);
  }
  if (s->use_shm) r = bvc_enc_pixels(s->enc, s->shm, (int)s->w * 4, (int)s->w, (int)s->h, NULL, 0, (int64_t)s->frame_id, key, &s->pend);
  else r = bvc_enc_dmabuf(s->enc, dma, (int64_t)s->frame_id, key, &s->pend);
  if (r < 0) { /* this GPU can't read that layout: plain linear next, then through memory */
    if (key) s->want_key = 1;
    if (s->use_shm) { s->backoff++; return; }
    if (s->linear) s->use_shm = 1;
    s->linear = 1; bvc_enc_close(s->enc); s->enc = NULL; s->cap.changed = 1; return;
  }
  s->info.capture_ns = stamp; s->info.encode_ns = bv_now() - t; s->has_pend = s->encoded = 1; s->backoff = 0;
}
static int32_t emit(stream *s, bv_frame *info, uint8_t *buf, size_t cap) {
  if (s->pend.size > cap) return bv_set_error(BV_E_SPACE, "frame needs %zu bytes", s->pend.size);
  memcpy(buf, s->pend.data, s->pend.size); s->has_pend = 0;
  uint64_t id = ++s->frame_id;
  *info = (bv_frame){ .id = id, .capture_ns = s->info.capture_ns, .encode_ns = s->info.encode_ns, .width = s->ew, .height = s->eh,
    .codec = s->codec == BVC_HEVC ? BV_CODEC_HEVC : BV_CODEC_H264, .flags = s->pend.key ? BV_FRAME_KEY : 0, .ref_id_lo = s->pend.key ? 0 : (uint32_t)(id - 1) };
  if (s->pend.key && s->resized) { if (id > 1) info->flags |= BV_FRAME_RESIZED; s->resized = 0; }
  return (int32_t)s->pend.size;
}

int32_t bv_hypr_host_stream_next(uint64_t id, uint32_t timeout_ms, bv_frame *info, uint8_t *buf, size_t cap) {
  HOLD(s, id); int32_t r = 0; uint64_t end = bv_now() + timeout_ms * 1000000ull;
  pthread_mutex_lock(&s->mu);
  for (;;) {
    if (s->dead) { r = BV_E_GONE; break; }
    if (s->has_pend) { r = emit(s, info, buf, cap); break; }
    int k = atomic_exchange(&s->want_kbps, 0);
    if (k && k != s->kbps) { s->kbps = k; if (s->enc) bvc_enc_set_rate(s->enc, k, 0); }
    if (s->want_key && s->encoded && s->enc) {
      uint64_t t = bv_now(); s->want_key = 0;
      if (bvc_enc_repeat(s->enc, (int64_t)s->frame_id, 1, &s->pend) == 0) { s->has_pend = 1; s->info.capture_ns = t; s->info.encode_ns = bv_now() - t; continue; }
    }
    if (s->stale && !s->undo[0] && (r = follow(s)) < 0) break;
    if (s->cap.stopped || s->lost) { /* many monitors drop off for a moment as they wake, so give it time to come back */
      if (!s->lost) s->lost = bv_now();
      if (!s->undo[0] && bv_now() - s->lost < 5000000000ull) {
        capture_close(s);
        if (capture_open(s) == 0) {
          s->lost = 0; s->want_key = 1; s->backoff = 0;
          if (s->woke[0] && s->focus[0]) { /* dropping off moved the focus and pointer elsewhere */
            char q[160]; free(ctl("eval hl.dispatch(hl.dsp.focus({monitor=%s})) hl.dispatch(hl.dsp.cursor.move({x=%d,y=%d}))", lua_q(s->focus, q, sizeof q), s->px, s->py)); s->focus[0] = 0;
          }
          pthread_mutex_lock(&in.mu); s->pout[0] = 0; pthread_mutex_unlock(&in.mu);
          atomic_store(&s->cagain, 1); continue;
        }
        if (bv_now() >= end) break;
        usleep(50000); continue;
      }
      r = bv_set_error(BV_E_GONE, "the monitor was turned off or removed"); break;
    }
    if (s->cap.changed) {
      s->cap.changed = 0;
      if (buffers_alloc(s) < 0) { r = bv_set_error(BV_E_FAIL, "couldn't make a capture buffer"); break; }
    }
    if (s->backoff > 20) { r = bv_last_error(NULL, 0) < 0 ? BV_E_FAIL : BV_E_FAIL; s->backoff = 0; break; }
    uint64_t now = bv_now(); int64_t left = (int64_t)(end - now);
    if (!s->cap.frame) {
      uint64_t gap = s->max_fps ? 1000000000ull / (unsigned)s->max_fps : 0, at = s->last_ns + gap - gap / 8;
      if (gap && now < at) { if (left <= 0) break; if (conn_wait(&s->c, s->wake, s->ev, (int64_t)(at - now) < left ? (int64_t)(at - now) : left) < 0) { r = BV_E_GONE; break; } read_events(s); continue; }
      cap_arm(&s->cap, s->b[s->cur].buf, s->w, s->h);
    }
    if (conn_wait(&s->c, s->wake, s->ev, left) < 0) { r = bv_set_error(BV_E_GONE, "lost the connection to Hyprland"); break; }
    read_events(s);
    if (s->cap.ready) { s->last_ns = bv_now(); encode_now(s); continue; }
    if (s->cap.failed) { cap_disarm(&s->cap); s->backoff++; usleep(5000); }
    if (left <= 0) break;
  }
  pthread_mutex_unlock(&s->mu); drop(s);
  return r;
}
int32_t bv_hypr_host_stream_recover(uint64_t id, uint64_t last_good) { HOLD(s, id); s->want_key = 1; eventfd_write(s->wake, 1); eventfd_t v; eventfd_read(s->wake, &v); drop(s); return 0; }
int32_t bv_hypr_host_stream_tune(uint64_t id, uint32_t kbps, uint32_t fps) {
  HOLD(s, id); if (kbps) s->want_kbps = (int)kbps; if (fps) s->max_fps = (int)fps; drop(s); return 0;
}

/* ---- Cursor --------------------------------------------------------------------------------------- */
static void c_enter(void *d, struct ext_image_copy_capture_cursor_session_v1 *x) { stream *s = d; s->cvis = 1; s->cmoved = 1; }
static void c_leave(void *d, struct ext_image_copy_capture_cursor_session_v1 *x) { stream *s = d; s->cvis = 0; s->cmoved = 1; }
static void c_pos(void *d, struct ext_image_copy_capture_cursor_session_v1 *x, int32_t a, int32_t b) { stream *s = d; s->cx = a; s->cy = b; s->cmoved = 1; }
static void c_hot(void *d, struct ext_image_copy_capture_cursor_session_v1 *x, int32_t a, int32_t b) { stream *s = d; s->chx = a; s->chy = b; }
static const struct ext_image_copy_capture_cursor_session_v1_listener cur_l = { c_enter, c_leave, c_pos, c_hot };

static void cursor_close(stream *s) {
  cap_disarm(&s->ccap); if (s->cbuf) wl_buffer_destroy(s->cbuf); if (s->cpix) munmap(s->cpix, s->ccap_len);
  s->cbuf = NULL; s->cpix = NULL; s->cs = NULL; conn_close(&s->cc); memset(&s->ccap, 0, sizeof s->ccap);
}
/* With a software cursor Hyprland paints the pointer into the monitor's picture, whatever the capture asks for. That is a setting,
 * but also happens by itself, for example when the graphics card can't show the pointer. */
static int painted(stream *s) {
  char *r = ctl("j/getoption cursor:no_hardware_cursors"); int yes = r && js_num(r, "int") == 1; free(r);
  if (yes) return 1;
  r = ctl("j/monitors"); const char *m = monitor_by(r ? r : "", s->cout, 0), *v = m ? js_get(m, "directScanoutBlockedBy") : NULL;
  if (v && *v == '[') { const char *sw = strstr(v, "\"SW\""), *end = strchr(v, ']'); yes = sw && end && sw < end; }
  free(r); return yes;
}
static int32_t cursor_open(stream *s) {
  snprintf(s->cout, sizeof s->cout, "%s", s->out);
  char *mons = ctl("j/monitors"); const char *m = monitor_by(mons ? mons : "", s->cout, 0);
  if (m) {
    double sc = js_num(m, "scale"); if (sc <= 0) sc = 1;
    s->lx = js_num(m, "x"); s->ly = js_num(m, "y"); s->lw = js_num(m, "width") / sc; s->lh = js_num(m, "height") / sc;
    if ((int)js_num(m, "transform") & 1) { double t = s->lw; s->lw = s->lh; s->lh = t; }
  }
  free(mons);
  if (!m || conn_open(&s->cc) < 0) return bv_set_error(BV_E_GONE, "that monitor is gone");
  struct wl_output *o = conn_output(&s->cc, s->cout);
  if (!o || !s->cc.seat || !s->cc.src || !s->cc.copy) return bv_set_error(BV_E_UNSUPPORTED, "no cursor capture");
  s->ccap.src = ext_output_image_capture_source_manager_v1_create_source(s->cc.src, o);
  s->cs = ext_image_copy_capture_manager_v1_create_pointer_cursor_session(s->cc.copy, s->ccap.src, wl_seat_get_pointer(s->cc.seat));
  ext_image_copy_capture_cursor_session_v1_add_listener(s->cs, &cur_l, s);
  s->ccap.ses = ext_image_copy_capture_cursor_session_v1_get_capture_session(s->cs);
  ext_image_copy_capture_session_v1_add_listener(s->ccap.ses, &ses_l, &s->ccap);
  return wl_display_roundtrip(s->cc.d) < 0 ? bv_set_error(BV_E_GONE, "Hyprland isn't answering") : 0;
}
/* A new picture arrived in shared memory: keep it only if it really differs. */
static void cursor_take(stream *s) {
  size_t n = (size_t)s->cw * s->ch * 4;
  if (!s->cimg || s->cserial == 0 || s->chw != s->cw || s->chh != s->ch || memcmp(s->cimg, s->cpix, n)) {
    uint8_t *p = realloc(s->cimg, n); if (!p) return;
    s->cimg = p; memcpy(p, s->cpix, n); s->chw = s->cw; s->chh = s->ch; s->cserial++;
  }
}
int32_t bv_hypr_host_cursor(uint64_t id, uint32_t timeout_ms, uint64_t known, bv_cursor *info, uint8_t *buf, size_t cap) {
  HOLD(s, id); int32_t r = 0; uint64_t end = bv_now() + timeout_ms * 1000000ull;
  pthread_mutex_lock(&s->cmu);
  for (;;) {
    if (s->dead) { r = BV_E_GONE; break; }
    if ((atomic_exchange(&s->cagain, 0) || strcmp(s->cout, s->out)) && s->cc.d) cursor_close(s);
    if (!s->cc.d && (r = cursor_open(s)) < 0) { cursor_close(s); break; }
    capture *c = &s->ccap; size_t n = (size_t)s->chw * s->chh * 4;
    int fresh = s->cimg && s->cserial && s->cserial != known, rel = atomic_load(&s->rel);
    if ((rel && s->cvis) != s->wasrel) { s->wasrel = rel && s->cvis; s->painted = s->wasrel && painted(s); s->cmoved = 1; }
    if (fresh || s->cmoved) {
      if (fresh && n > cap) { r = BV_E_SPACE; break; }
      double W = s->lw > 1 ? s->lw - 1 : 1, H = s->lh > 1 ? s->lh - 1 : 1;
      *info = (bv_cursor){ .serial = s->cserial, .x = (int32_t)lround(fmin(fmax(s->cx / W, 0), 1) * 65535), .y = (int32_t)lround(fmin(fmax(s->cy / H, 0), 1) * 65535),
        .visible = s->cvis && !s->painted, /* a captured viewer draws the pointer too: don't show two */
        .width = s->chw, .height = s->chh, .hot_x = (uint32_t)(s->chx > 0 ? s->chx : 0), .hot_y = (uint32_t)(s->chy > 0 ? s->chy : 0) };
      s->cmoved = 0; r = 1; if (fresh) { memcpy(buf, s->cimg, n); r = (int32_t)n; }
      break;
    }
    if (c->changed && c->nw && c->nh && c->shm_ok) {
      c->changed = 0; cap_disarm(c);
      if (s->cbuf && (s->cw != c->nw || s->ch != c->nh)) { wl_buffer_destroy(s->cbuf); munmap(s->cpix, s->ccap_len); s->cbuf = NULL; s->cpix = NULL; }
      s->cw = c->nw; s->ch = c->nh;
      if (!s->cbuf) s->cbuf = shm_buffer(&s->cc, s->cw, s->ch, (uint32_t)c->shm_ok - 1, &s->cpix, &s->ccap_len);
    }
    if (s->cbuf && !c->frame && !c->stopped) cap_arm(c, s->cbuf, s->cw, s->ch);
    int64_t left = (int64_t)(end - bv_now());
    if (conn_wait(&s->cc, s->wake, -1, left) < 0) { r = BV_E_GONE; break; }
    if (c->ready) { cursor_take(s); cap_disarm(c); }
    else if (c->failed) { cap_disarm(c); usleep(5000); }
    if (left <= 0) break; /* also while captures keep failing, as they do once the monitor is gone */
  }
  pthread_mutex_unlock(&s->cmu); drop(s);
  return r;
}

/* ---- Input ----------------------------------------------------------------------------------------- */
static uint32_t ms(void) { return (uint32_t)(bv_now() / 1000000); }
static void send_keymap(struct zwp_virtual_keyboard_v1 *kb, const char *txt) {
  size_t n = strlen(txt) + 1; int fd = memfd_create("bloodvnc-keys", MFD_CLOEXEC);
  if (fd >= 0 && write(fd, txt, n) == (ssize_t)n) zwp_virtual_keyboard_v1_keymap(kb, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, (uint32_t)n);
  if (fd >= 0) close(fd);
}
static void opt(const char *name, char *out, size_t cap) { char *r = ctl("j/getoption input:%s", name); js_str(r, "str", out, cap); if (!strcmp(out, "[[EMPTY]]")) *out = 0; free(r); }
static int32_t input_open(void) {
  if (in.c.d) return 0;
  char l[128], v[128], o[256], m[128], u[128];
  if (conn_open(&in.c) < 0) return bv_set_error(BV_E_GONE, "Hyprland isn't answering");
  if (!in.c.vptr || !in.c.vkbd || !in.c.seat || !bv_dl_xkbcommon()) { conn_close(&in.c); return bv_set_error(BV_E_UNSUPPORTED, "Hyprland doesn't accept remote input"); }
  opt("kb_layout", l, sizeof l); opt("kb_variant", v, sizeof v); opt("kb_options", o, sizeof o); opt("kb_model", m, sizeof m); opt("kb_rules", u, sizeof u);
  in.xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
  struct xkb_rule_names names = { u, m, l, v, o }, us = { .layout = "us" };
  if (!(in.map = xkb_keymap_new_from_names(in.xkb, &names, 0))) in.map = xkb_keymap_new_from_names(in.xkb, &us, 0);
  if (!in.map) { conn_close(&in.c); return bv_set_error(BV_E_FAIL, "no keyboard layout"); }
  in.st = xkb_state_new(in.map); in.kb = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(in.c.vkbd, in.c.seat);
  char *t = xkb_keymap_get_as_string(in.map, XKB_KEYMAP_FORMAT_TEXT_V1); send_keymap(in.kb, t); free(t);
  return 0;
}
static void input_close(void) {
  conn_close(&in.c); xkb_state_unref(in.st); xkb_keymap_unref(in.map); xkb_context_unref(in.xkb); in.st = NULL; in.map = NULL; in.xkb = NULL; in.kb = in.text = NULL;
}
static void key(uint32_t code, int down) {
  zwp_virtual_keyboard_v1_key(in.kb, ms(), code, down ? 1 : 0);
  if (xkb_state_update_key(in.st, code + 8, down ? XKB_KEY_DOWN : XKB_KEY_UP))
    zwp_virtual_keyboard_v1_modifiers(in.kb, xkb_state_serialize_mods(in.st, XKB_STATE_MODS_DEPRESSED), xkb_state_serialize_mods(in.st, XKB_STATE_MODS_LATCHED),
      xkb_state_serialize_mods(in.st, XKB_STATE_MODS_LOCKED), xkb_state_serialize_layout(in.st, XKB_STATE_LAYOUT_EFFECTIVE));
}
static void type(uint32_t ch) { /* a second keyboard whose only key is this character */
  char map[512], sym[64];
  if (ch == '\n' || ch == '\r' || ch == '\t') { uint32_t c = ch == '\t' ? 15 : 28; key(c, 1); key(c, 0); return; }
  if (ch < 32 || ch > 0x10ffff || !xkb_keysym_get_name(xkb_utf32_to_keysym(ch), sym, sizeof sym)) return;
  if (!in.text) in.text = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(in.c.vkbd, in.c.seat);
  snprintf(map, sizeof map, "xkb_keymap { xkb_keycodes { minimum = 8; maximum = 9; <K1> = 9; }; xkb_types { include \"complete\" }; "
    "xkb_compatibility { include \"complete\" }; xkb_symbols { key <K1> { [ %s ] }; }; };", sym);
  send_keymap(in.text, map); zwp_virtual_keyboard_v1_key(in.text, ms(), 1, 1); zwp_virtual_keyboard_v1_key(in.text, ms(), 1, 0);
}
static const uint32_t btn[6] = { 0, 0x110, 0x112, 0x111, 0x113, 0x114 };
static void release_all(stream *s) {
  for (uint32_t k = 0; k < COUNT(s->keys); k++) if (s->keys[k]) { key(k, 0); s->keys[k] = 0; }
  if (s->ptr) for (int b = 1; b < 6; b++) if (s->buttons >> b & 1) { zwlr_virtual_pointer_v1_button(s->ptr, ms(), btn[b], 0); zwlr_virtual_pointer_v1_frame(s->ptr); }
  s->buttons = 0; s->accx = s->accy = s->rel = 0;
}
static void move_to(stream *s, int32_t x, int32_t y) { /* the middle of the pixel, so rounding can't land next door */
  uint32_t W = s->ew ? s->ew : 65536, H = s->eh ? s->eh : 65536; int64_t cx = x < 0 ? 0 : x > 65535 ? 65535 : x, cy = y < 0 ? 0 : y > 65535 ? 65535 : y;
  uint32_t px = (uint32_t)((cx * (W - 1) + 32767) / 65535), py = (uint32_t)((cy * (H - 1) + 32767) / 65535);
  zwlr_virtual_pointer_v1_motion_absolute(s->ptr, ms(), 2 * px + 1, 2 * py + 1, 2 * W, 2 * H); zwlr_virtual_pointer_v1_frame(s->ptr);
}
/* Relative movement is in Hyprland's layout pixels: rotation and scale don't apply, just as for a real mouse. A game that locks
 * the pointer gets the movement itself; one that confines it is held to its own area by Hyprland. */
static void move_by(stream *s, int32_t x, int32_t y) {
  int64_t ax = (int64_t)s->accx + x, ay = (int64_t)s->accy + y; wl_fixed_t dx = (wl_fixed_t)(ax / 256), dy = (wl_fixed_t)(ay / 256);
  s->accx = (int32_t)(ax - (int64_t)dx * 256); s->accy = (int32_t)(ay - (int64_t)dy * 256); s->rel = 1;
  if (!dx && !dy) return;
  zwlr_virtual_pointer_v1_motion(s->ptr, ms(), dx, dy); zwlr_virtual_pointer_v1_frame(s->ptr);
}
/* With no game holding it, the pointer could walk onto a monitor the viewer can't see. Bring it back to the edge it left by.
 * Only asks Hyprland where it is when the last report was at an edge or outside. */
static void stay_in(stream *s) {
  double x = s->cx, y = s->cy, W = s->lw, H = s->lh;
  if (W < 2 || H < 2 || strcmp(s->cout, s->out) || (s->cvis && x > 2 && y > 2 && x < W - 3 && y < H - 3)) return;
  wl_display_roundtrip(in.c.d); char *pos = ctl("j/cursorpos"); if (!pos) return;
  x = js_num(pos, "x") - s->lx; y = js_num(pos, "y") - s->ly; free(pos);
  if (x >= 0 && y >= 0 && x < W && y < H) return;
  move_to(s, (int32_t)lround(fmin(fmax(x / (W - 1), 0), 1) * 65535), (int32_t)lround(fmin(fmax(y / (H - 1), 0), 1) * 65535));
}
static void scroll(stream *s, uint32_t axis, int32_t v) {
  if (!v) return;
  zwlr_virtual_pointer_v1_axis_source(s->ptr, v % 120 ? WL_POINTER_AXIS_SOURCE_CONTINUOUS : WL_POINTER_AXIS_SOURCE_WHEEL);
  if (v % 120) zwlr_virtual_pointer_v1_axis(s->ptr, ms(), axis, wl_fixed_from_double(v * 15.0 / 120)); /* touchpads and fine wheels */
  else zwlr_virtual_pointer_v1_axis_discrete(s->ptr, ms(), axis, wl_fixed_from_int(v / 8), v / 120);
  zwlr_virtual_pointer_v1_frame(s->ptr);
}
int32_t bv_hypr_host_input(uint64_t id, const bv_input *e, size_t n) {
  HOLD(s, id); pthread_mutex_lock(&in.mu); int32_t r = input_open();
  if (r >= 0 && (!s->ptr || strcmp(s->pout, s->out))) {
    if (s->ptr) zwlr_virtual_pointer_v1_destroy(s->ptr);
    wl_display_roundtrip(in.c.d); wl_display_roundtrip(in.c.d); struct wl_output *o = conn_output(&in.c, s->out); s->ptr = NULL;
    if (!o) r = bv_set_error(BV_E_GONE, "that monitor is gone");
    else { s->ptr = zwlr_virtual_pointer_manager_v1_create_virtual_pointer_with_output(in.c.vptr, in.c.seat, o); snprintf(s->pout, sizeof s->pout, "%s", s->out); }
  }
  for (; r >= 0 && n; n--, e++) switch (e->type) {
    case BV_IN_MOVE: s->rel = 0; move_to(s, e->x, e->y); break;
    case BV_IN_REL_MOVE: move_by(s, e->x, e->y); break;
    case BV_IN_BUTTON:
      if (e->code < 1 || e->code > 5) break;
      if (!(e->flags & BV_IN_NO_POS)) move_to(s, e->x, e->y);
      zwlr_virtual_pointer_v1_button(s->ptr, ms(), btn[e->code], e->value ? 1 : 0); zwlr_virtual_pointer_v1_frame(s->ptr);
      if (e->value) s->buttons |= 1u << e->code; else s->buttons &= ~(1u << e->code);
      break;
    case BV_IN_SCROLL: scroll(s, WL_POINTER_AXIS_VERTICAL_SCROLL, e->y); scroll(s, WL_POINTER_AXIS_HORIZONTAL_SCROLL, e->x); break;
    case BV_IN_KEY: { uint32_t k = bv_hid_to_evdev(e->code); if (!k || k >= COUNT(s->keys) || e->value == 2 || s->keys[k] == !!e->value) break; key(k, e->value); s->keys[k] = !!e->value; break; }
    case BV_IN_TEXT: type(e->code); break;
    case BV_IN_RELEASE_ALL: release_all(s); break;
  }
  if (r >= 0 && s->rel) stay_in(s);
  if (in.c.d && (wl_display_flush(in.c.d) < 0 && errno != EAGAIN)) { input_close(); s->ptr = NULL; r = bv_set_error(BV_E_GONE, "lost the connection to Hyprland"); }
  else if (in.c.d) conn_wait(&in.c, -1, -1, 0); /* take in output changes and keymaps */
  pthread_mutex_unlock(&in.mu); drop(s);
  return r;
}

/* ---- Start and stop ---------------------------------------------------------------------------------- */
static void stream_free(stream *s) {
  s->dead = 1; eventfd_write(s->wake, 1);
  while (users[s->slot]) usleep(1000);
  pthread_mutex_lock(&in.mu);
  if (in.c.d) { release_all(s); if (s->ptr) zwlr_virtual_pointer_v1_destroy(s->ptr); wl_display_flush(in.c.d); }
  pthread_mutex_unlock(&in.mu);
  cursor_close(s); free(s->cimg); if (s->c.d) capture_close(s); give_back(s); sleep_screen(s);
  bvc_enc_close(s->enc); if (s->gbm) gbm_device_destroy(s->gbm); if (s->drm >= 0) close(s->drm);
  if (s->ev >= 0) close(s->ev);
  close(s->wake); pthread_mutex_lock(&table); slots[s->slot] = NULL; pthread_mutex_unlock(&table); free(s);
}
int32_t bv_hypr_host_stream_start(const bv_stream_config *cfg, uint64_t *id) {
  if (cfg->target_kind == BV_TARGET_LOGIN) return bv_set_error(BV_E_UNSUPPORTED, "this session is already signed in");
  if (!(cfg->codecs & (BV_CODEC_H264 | BV_CODEC_HEVC))) return bv_set_error(BV_E_UNSUPPORTED, "no codec in common");
  stream *s = calloc(1, sizeof *s); if (!s) return BV_E_FAIL;
  s->cfg = *cfg; s->max_fps = (int)cfg->max_fps; s->kbps = (int)cfg->bitrate_kbps; s->guard_fd = s->drm = s->ev = -1; s->wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  pthread_mutex_init(&s->mu, NULL); pthread_mutex_init(&s->cmu, NULL);
  pthread_mutex_lock(&table); s->slot = -1;
  for (int i = 0; i < (int)COUNT(slots) && s->slot < 0; i++) if (!slots[i]) { s->slot = i; s->id = next_id++; s->dead = 1; slots[i] = s; users[i] = 0; }
  pthread_mutex_unlock(&table);
  if (s->slot < 0) { close(s->wake); free(s); return bv_set_error(BV_E_FAIL, "too many streams"); }
  if (cfg->target_kind == BV_TARGET_WORKSPACE) s->ev = events_open();
  int32_t r = resolve(s); if (r >= 0) r = capture_open(s);
  if (r < 0) { stream_free(s); return r; }
  *id = s->id; s->dead = 0; return 0;
}
int32_t bv_hypr_host_stream_stop(uint64_t id) {
  stream *s = NULL; pthread_mutex_lock(&table); /* only one caller gets to free it */
  for (size_t i = 0; i < COUNT(slots); i++) if (slots[i] && slots[i]->id == id && !atomic_exchange(&slots[i]->dead, 1)) s = slots[i];
  pthread_mutex_unlock(&table);
  if (!s) return bv_set_error(BV_E_GONE, "the stream has ended");
  stream_free(s); return 0;
}

/* ---- Session list ------------------------------------------------------------------------------------- */
static int watch = -1; static pthread_mutex_t watch_mu = PTHREAD_MUTEX_INITIALIZER;
static atomic_int locked = -1; /* -1: not asked yet. Hyprland sends no event for it, so sessions_wait looks each time it is called. */
static void look_locked(void) { char *l = ctl("j/locked"); locked = !l || js_true(l, "locked"); free(l); }

int32_t bv_hypr_host_sessions(uint8_t *buf, size_t cap) {
  char *mons = ctl("j/monitors"), *wss = ctl("j/workspaces"), *lock = ctl("j/locked"), *out = NULL; size_t n = 0; int32_t r;
  char a[64], b[64], t[256]; int asleep = 1, first = 1;
  if (!mons || !wss) { r = bv_set_error(BV_E_GONE, "Hyprland isn't answering"); goto done; }
  FILE *f = open_memstream(&out, &n);
  for (const char *m = js_first(mons); m; m = js_next(m)) if (js_true(m, "dpmsStatus")) asleep = 0;
  fprintf(f, "{\"backend\":\"hyprland\",\"state\":\"%s\",\"monitors\":[", js_true(lock, "locked") ? "locked" : asleep ? "asleep" : "ready");
  for (const char *m = js_first(mons); m; m = js_next(m)) {
    if (!strncmp(js_str(m, "name", a, sizeof a), PREFIX, sizeof PREFIX - 1)) continue;
    double sc = js_num(m, "scale"), w = js_num(m, "width"), h = js_num(m, "height"), x = js_num(m, "x"), y = js_num(m, "y"); int tr = (int)js_num(m, "transform");
    if (tr & 1) { double q = w; w = h; h = q; }
    fprintf(f, "%s{\"id\":%d,\"name\":\"%s\",\"x\":%.0f,\"y\":%.0f,\"width\":%.0f,\"height\":%.0f,\"scale\":%.3f,\"transform\":%d,\"refresh\":%.0f,\"primary\":%s}",
      first ? "" : ",", (int)js_num(m, "id"), a, x, y, w, h, sc, tr, js_num(m, "refreshRate"), x == 0 && y == 0 ? "true" : "false"); first = 0;
  }
  fputs("],\"workspaces\":[", f); first = 1;
  for (const char *w = js_first(wss); w; w = js_next(w)) {
    const char *m = monitor_by(mons, js_str(w, "monitor", b, sizeof b), 0); int id = (int)js_num(w, "id"), mine = !strncmp(b, PREFIX, sizeof PREFIX - 1), wins = (int)js_num(w, "windows");
    if (mine && !wins) continue;
    js_str(w, "name", a, sizeof a);
    fprintf(f, "%s{\"id\":%d,\"name\":\"%s\",\"monitor\":%d,\"visible\":%s,\"windows\":%d,\"title\":\"%s\"}", first ? "" : ",", id, a, mine || !m ? -1 : (int)js_num(m, "id"),
      !mine && shows(m, a) ? "true" : "false", wins, js_str(w, "lastwindowtitle", t, sizeof t)); first = 0;
  }
  fputs("]}", f); fclose(f);
  r = bv_put(buf, cap, out, n);
done:
  free(mons); free(wss); free(lock); free(out); return r;
}
int32_t bv_hypr_host_sessions_wait(uint32_t timeout_ms) {
  static const char *const want[] = { "workspace", "createworkspace", "destroyworkspace", "moveworkspace", "renameworkspace", "monitoradded", "monitorremoved", "openwindow", "closewindow", "movewindow", "configreloaded" };
  char b[8192]; int hit = 0; uint64_t end = bv_now() + timeout_ms * 1000000ull;
  pthread_mutex_lock(&watch_mu);
  if (watch < 0) watch = events_open();
  while (watch >= 0 && !hit) {
    int64_t left = ((int64_t)(end - bv_now()) + 999999) / 1000000; struct pollfd p = { watch, POLLIN, 0 };
    if (left < 0 || poll(&p, 1, (int)left) <= 0) break;
    ssize_t n = read(watch, b, sizeof b - 1);
    if (n <= 0) { close(watch); watch = -1; break; }
    b[n] = 0;
    for (char *q = b, *e; q && *q; q = (e = strchr(q, '\n')) ? e + 1 : NULL)
      for (size_t i = 0; i < COUNT(want); i++) { size_t k = strlen(want[i]); if (!strncmp(q, want[i], k) && !strncmp(q + k, ">>", 2)) hit = 1; }
  }
  int gone = watch < 0; pthread_mutex_unlock(&watch_mu);
  look_locked();
  return gone ? bv_set_error(BV_E_GONE, "Hyprland isn't answering") : hit;
}
int32_t bv_hypr_host_features(uint64_t id) {
  stream *s = hold(id); if (!s) return 0;
  drop(s); if (locked < 0) look_locked();
  return locked ? 0 : BV_FEATURE_RELATIVE; /* nothing on the lock screen wants it */
}
int32_t bv_hypr_host_presence(const uint8_t *who, size_t len) {
  char w[64]; size_t n = 0;
  for (size_t i = 0; i < len && n < sizeof w - 1; i++) if (who[i] >= 32 && who[i] != ';') w[n++] = (char)who[i];
  w[n] = 0;
  if (n) free(ctl("notify 1 6000 0 %s is connected with BloodVNC", w));
  return 0;
}

/* For ../linux/xserver.c. Reading its settings again makes Hyprland start an X server it should have and hasn't. That also
 * drops the rule and the globals a borrowed output depends on, so never while a stream exists; new ones wait for `table`. */
int bv_hypr_x_start(void) {
  char *o = ctl("getoption xwayland:enabled"); if (!o) return -1;
  int off = strstr(o, "int: 0") || strstr(o, "bool: false"), on = strstr(o, "int: 1") || strstr(o, "bool: true"); free(o);
  if (off || !on) return off ? 0 : -1;
  int busy = 0, ok = 0; pthread_mutex_lock(&table);
  for (size_t i = 0; i < COUNT(slots); i++) busy |= slots[i] != NULL;
  if (!busy) ok = ctl_ok("reload");
  pthread_mutex_unlock(&table);
  return busy ? 2 : ok ? 1 : -1;
}
void bv_hypr_notice(const char *text) { free(ctl("notify 0 12000 0 %s", text)); }

/* ---- Open and close -------------------------------------------------------------------------------------- */
int32_t bv_hypr_host_open(void) {
  const char *rt = getenv("XDG_RUNTIME_DIR"), *sig = getenv("HYPRLAND_INSTANCE_SIGNATURE"); char n[64];
  if (!rt || !sig || !bv_dl_wayland_client()) return bv_set_error(BV_E_UNSUPPORTED, "no Hyprland session");
  ctl_addr.sun_family = ev_addr.sun_family = AF_UNIX;
  if (snprintf(ctl_addr.sun_path, sizeof ctl_addr.sun_path, "%s/hypr/%s/.socket.sock", rt, sig) >= (int)sizeof ctl_addr.sun_path ||
      snprintf(ev_addr.sun_path, sizeof ev_addr.sun_path, "%s/hypr/%s/.socket2.sock", rt, sig) >= (int)sizeof ev_addr.sun_path) return bv_set_error(BV_E_INVALID, "runtime path too long");
  char *st = ctl("j/status"), kind[16]; js_str(st, "configProvider", kind, sizeof kind); int lua = !strcmp(kind, "lua"); free(st);
  if (!lua) return bv_set_error(BV_E_UNSUPPORTED, "needs Hyprland 0.57 or newer with a Lua config");
  conn c; if (conn_open(&c) < 0) return bv_set_error(BV_E_GONE, "Hyprland isn't answering");
  int ok = c.src && c.copy && c.vptr && c.vkbd; conn_close(&c);
  if (!ok) return bv_set_error(BV_E_UNSUPPORTED, "this Hyprland can't share its screen");
  char *mons = ctl("j/monitors"); int pid; /* left over only if a host and its guard were both killed; never touch a live host's */
  for (const char *m = js_first(mons); m; m = js_next(m))
    if (sscanf(js_str(m, "name", n, sizeof n), PREFIX "%d-", &pid) == 1 && pid > 0 && kill(pid, 0) < 0 && errno == ESRCH) free(ctl("output remove %s", n));
  free(mons); return 0;
}
void bv_hypr_host_close(void) {
  for (size_t i = 0; i < COUNT(slots); i++) if (slots[i]) bv_hypr_host_stream_stop(slots[i]->id);
  pthread_mutex_lock(&in.mu); if (in.c.d) input_close(); pthread_mutex_unlock(&in.mu);
  pthread_mutex_lock(&watch_mu); if (watch >= 0) close(watch); watch = -1; pthread_mutex_unlock(&watch_mu);
}
