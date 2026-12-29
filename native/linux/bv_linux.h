/* Shared by the Linux backends. */
#ifndef BV_LINUX_H
#define BV_LINUX_H
#include "bloodvnc.h"
#include <stdarg.h>
#include <time.h>

int32_t bv_set_error(int32_t code, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static inline uint64_t bv_now(void) {
  struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}
/* Copies text out by the ABI's rule: length, or BV_E_SPACE. */
int32_t bv_put(uint8_t *buf, size_t cap, const char *s, size_t n);
/* USB HID usage (page 7) to Linux evdev key code, 0 when there is none. X11 key codes are evdev + 8. */
uint32_t bv_hid_to_evdev(uint32_t hid);

/* 1 when the library could be loaded (see dlstubs.sh). */
int bv_dl_va(void); int bv_dl_va_drm(void); int bv_dl_drm(void); int bv_dl_gbm(void);
int bv_dl_xcb(void); int bv_dl_xcb_shm(void); int bv_dl_xcb_damage(void); int bv_dl_xcb_xfixes(void);
int bv_dl_xcb_randr(void); int bv_dl_xcb_xtest(void); int bv_dl_xcb_xinput(void);
int bv_dl_xkbcommon(void); int bv_dl_wayland_client(void); int bv_dl_systemd(void); int bv_dl_pipewire(void);

/* sign.c: the "someone is connected" picture on X11 and layer-shell compositors. w = 0 takes it away. */
int32_t bv_linux_sign(uint32_t w, uint32_t h, const uint8_t *bgra, size_t len);

/* xserver.c: while a Hyprland desktop is shared, keeps its X server reachable for programs that need X11. */
void bv_x_open(int is_hypr); void bv_x_close(void); void bv_x_watched(int on);

/* Every host backend exports the bv_host_* functions under its own prefix. */
#define BV_HOST_BACKEND(p) \
  int32_t p##_host_open(void); void p##_host_close(void); \
  int32_t p##_host_sessions(uint8_t *, size_t); int32_t p##_host_sessions_wait(uint32_t); \
  int32_t p##_host_stream_start(const bv_stream_config *, uint64_t *); \
  int32_t p##_host_stream_next(uint64_t, uint32_t, bv_frame *, uint8_t *, size_t); \
  int32_t p##_host_stream_recover(uint64_t, uint64_t); int32_t p##_host_stream_tune(uint64_t, uint32_t, uint32_t); \
  int32_t p##_host_stream_stop(uint64_t); \
  int32_t p##_host_cursor(uint64_t, uint32_t, uint64_t, bv_cursor *, uint8_t *, size_t); \
  int32_t p##_host_input(uint64_t, const bv_input *, size_t); int32_t p##_host_presence(const uint8_t *, size_t); \
  int32_t p##_host_features(uint64_t);
#endif
