/* Picks the host backend for the running session and forwards bv_host_* to it. */
#include "bv_linux.h"
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

BV_HOST_BACKEND(bv_hypr) BV_HOST_BACKEND(bv_wlr) BV_HOST_BACKEND(bv_portal) BV_HOST_BACKEND(bv_x11) BV_HOST_BACKEND(bv_login)

typedef struct {
  const char *name;
  int32_t (*open)(void); void (*close)(void);
  int32_t (*sessions)(uint8_t *, size_t); int32_t (*sessions_wait)(uint32_t);
  int32_t (*start)(const bv_stream_config *, uint64_t *);
  int32_t (*next)(uint64_t, uint32_t, bv_frame *, uint8_t *, size_t);
  int32_t (*recover)(uint64_t, uint64_t); int32_t (*tune)(uint64_t, uint32_t, uint32_t); int32_t (*stop)(uint64_t);
  int32_t (*cursor)(uint64_t, uint32_t, uint64_t, bv_cursor *, uint8_t *, size_t);
  int32_t (*input)(uint64_t, const bv_input *, size_t); int32_t (*presence)(const uint8_t *, size_t);
  int32_t (*features)(uint64_t);
} backend;
__attribute__((weak)) int32_t bv_hypr_host_features(uint64_t stream) { return 0; }
#define B(n, p) { n, p##_host_open, p##_host_close, p##_host_sessions, p##_host_sessions_wait, p##_host_stream_start, \
  p##_host_stream_next, p##_host_stream_recover, p##_host_stream_tune, p##_host_stream_stop, p##_host_cursor, p##_host_input, p##_host_presence, p##_host_features }
/* build.sh sets BV_HAVE_* for the backends in the tree. */
static const backend all[] = {
#ifdef BV_HAVE_HYPR
  B("hyprland", bv_hypr),
#else
  { "hyprland" },
#endif
  B("wlroots", bv_wlr),
#ifdef BV_HAVE_PORTAL
  B("wayland", bv_portal),
#else
  { "wayland" },
#endif
  B("x11", bv_x11),
  B("login", bv_login) }; /* only when the system service asks for it */
static const backend *cur;

/* A host started outside the session (service, ssh) has no display variables: find the user's own. */
static void find_session(void) {
  const char *rt = getenv("XDG_RUNTIME_DIR"); char p[300], q[600]; struct stat st;
  if (getenv("WAYLAND_DISPLAY") || getenv("DISPLAY")) return;
  if (!rt) { snprintf(p, sizeof p, "/run/user/%u", (unsigned)getuid()); if (stat(p, &st) < 0 || st.st_uid != getuid()) return; setenv("XDG_RUNTIME_DIR", p, 1); rt = getenv("XDG_RUNTIME_DIR"); }
  DIR *d = opendir(rt); struct dirent *e;
  while (d && (e = readdir(d)))
    if (!strncmp(e->d_name, "wayland-", 8) && !strstr(e->d_name, ".lock")) { setenv("WAYLAND_DISPLAY", e->d_name, 1); break; }
  if (d) closedir(d);
  if (!getenv("HYPRLAND_INSTANCE_SIGNATURE")) {
    snprintf(p, sizeof p, "%s/hypr", rt); time_t newest = 0;
    d = opendir(p);
    while (d && (e = readdir(d))) {
      if (e->d_name[0] == '.') continue;
      snprintf(q, sizeof q, "%s/%s/.socket.sock", p, e->d_name);
      if (stat(q, &st) == 0 && st.st_mtime >= newest) { newest = st.st_mtime; setenv("HYPRLAND_INSTANCE_SIGNATURE", e->d_name, 1); }
    }
    if (d) closedir(d);
  }
}

#define API __attribute__((visibility("default")))
API int32_t bv_host_open(void) {
  if (cur) return 0;
  const char *want = getenv("BV_BACKEND"); /* tests pick one */
  if (!want || strcmp(want, "login")) find_session();
  int wl = getenv("WAYLAND_DISPLAY") != NULL, ok[5] = { getenv("HYPRLAND_INSTANCE_SIGNATURE") != NULL && wl, wl, wl, !wl && getenv("DISPLAY"), 0 };
  int32_t r = bv_set_error(BV_E_UNSUPPORTED, "no graphical session found");
  for (int i = 0; i < 5; i++) {
    if (!all[i].open || (want ? strcmp(want, all[i].name) != 0 : !ok[i])) continue;
    if ((r = all[i].open()) >= 0) { cur = &all[i];
      /* Only Hyprland. Sway makes no spare socket to repair from, and its X server starts just from being looked at. */
      if (!strcmp(cur->name, "hyprland")) bv_x_open(1);
      return r; }
  }
  return r;
}
#define NEED if (!cur) return bv_set_error(BV_E_INVALID, "the host isn't open")
/* Named here, not in sign.c, so the weak fallback in common/runtime.c can never win over it. */
API int32_t bv_host_sign(uint32_t w, uint32_t h, const uint8_t *bgra, size_t len) { return bv_linux_sign(w, h, bgra, len); }
API void bv_host_close(void) { bv_linux_sign(0, 0, NULL, 0); bv_x_close(); if (cur) cur->close(); cur = NULL; }
API int32_t bv_host_sessions(uint8_t *b, size_t c) { NEED; return cur->sessions(b, c); }
API int32_t bv_host_sessions_wait(uint32_t t) { NEED; return cur->sessions_wait(t); }
API int32_t bv_host_stream_start(const bv_stream_config *c, uint64_t *s) { NEED; return cur->start(c, s); }
API int32_t bv_host_stream_next(uint64_t s, uint32_t t, bv_frame *i, uint8_t *b, size_t c) { NEED; return cur->next(s, t, i, b, c); }
API int32_t bv_host_stream_recover(uint64_t s, uint64_t g) { NEED; return cur->recover(s, g); }
API int32_t bv_host_stream_tune(uint64_t s, uint32_t k, uint32_t f) { NEED; return cur->tune(s, k, f); }
API int32_t bv_host_stream_stop(uint64_t s) { NEED; return cur->stop(s); }
API int32_t bv_host_cursor(uint64_t s, uint32_t t, uint64_t k, bv_cursor *i, uint8_t *b, size_t c) { NEED; return cur->cursor(s, t, k, i, b, c); }
API int32_t bv_host_input(uint64_t s, const bv_input *e, size_t n) { NEED; return cur->input(s, e, n); }
API int32_t bv_host_features(uint64_t s) { return cur ? cur->features(s) : 0; }
API int32_t bv_host_presence(const uint8_t *w, size_t n) { NEED; int32_t r = cur->presence(w, n); bv_x_watched(n > 0); return r; }
