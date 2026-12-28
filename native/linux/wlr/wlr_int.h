/* Shared by the wlroots host's files. */
#ifndef BV_WLR_INT_H
#define BV_WLR_INT_H
#include "bv_codec.h"
#include "bv_linux.h"
#include "ext-image-capture-source-v1-client.h"
#include "ext-image-copy-capture-v1-client.h"
#include "linux-dmabuf-v1-client.h"
#include "virtual-keyboard-unstable-v1-client.h"
#include "wlr-virtual-pointer-unstable-v1-client.h"
#include "xdg-output-unstable-v1-client.h"
#include <gbm.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/types.h>
#include <wayland-client.h>

BV_HOST_BACKEND(bv_wlr)

#define MAX_OUT 16
#define MAX_STREAM 8

typedef struct {
  uint32_t id; struct wl_output *o; struct zxdg_output_v1 *x; char name[64];
  int w, h, mhz, transform, lx, ly, lw, lh; /* mode size, then place and size in the layout */
} output;
/* Each blocking call has its own Wayland connection, so threads never wait for each other. */
typedef struct {
  struct wl_display *d; struct wl_registry *reg; struct wl_seat *seat; uint32_t caps; struct wl_shm *shm;
  struct zxdg_output_manager_v1 *xom; struct zwp_linux_dmabuf_v1 *dmabuf;
  struct ext_image_copy_capture_manager_v1 *copy; struct ext_output_image_capture_source_manager_v1 *src;
  struct zwlr_virtual_pointer_manager_v1 *vpm; struct zwp_virtual_keyboard_manager_v1 *vkm;
  output out[MAX_OUT];
} conn;

int wlr_dial(conn *c);
void wlr_hang_up(conn *c);
void wlr_watch_outputs(conn *c);
output *wlr_find(conn *c, uint32_t id);
/* Sleeps until the compositor or `wake` has something. 0 timeout, 1 ready, -1 connection lost. */
int wlr_nap(conn *c, int wake, int64_t ms);
int64_t wlr_ms_left(uint64_t end);

/* One capture session with one buffer. The buffer keeps its picture, so the compositor only copies
 * what changed. */
typedef struct {
  struct ext_image_copy_capture_session_v1 *ses; struct ext_image_copy_capture_frame_v1 *fr;
  int batch, fresh, stopped, w, h; uint32_t shm_fmt; /* DRM fourcc, 0 none */
  uint32_t fmt; uint64_t mods[64]; int nmod; dev_t dev; int have_dev;
  struct wl_buffer *buf; uint8_t *px; size_t len; struct gbm_bo *bo; bvc_dmabuf dma;
  enum { NONE, WAITING, READY, FAILED } state; int why, transform, x0, y0, x1, y1;
} grab;

void wlr_listen(grab *g);
void wlr_ask(grab *g);
void wlr_settle(grab *g);
void wlr_drop_buffer(grab *g);
void wlr_end_session(grab *g);
int wlr_shm_buffer(conn *c, grab *g);
int wlr_gpu_buffer(conn *c, grab *g, struct gbm_device *gbm, int linear);

typedef struct {
  uint64_t id; int refs, closing; /* under the stream list's lock */
  bv_stream_config cfg; uint32_t out_id; _Atomic int w, h; /* upright size */
  int wake; atomic_int want_key, stop; _Atomic uint32_t kbps, fps; uint32_t hz;
  pthread_mutex_t cap_lock, cur_lock;
  /* picture */
  conn c; grab g; struct gbm_device *gbm; int gbm_fd, level; char node[64]; uint8_t *bgrx;
  bvc_encoder *enc; int codec, enc_t, hw, resized, tries; uint32_t cur_kbps; uint64_t next_id, last_ns;
  bv_frame pend; bvc_packet pkt; int has_pend;
  /* cursor */
  conn k; grab cg; struct wl_pointer *ptr; struct ext_image_copy_capture_cursor_session_v1 *cs;
  int inside, cx, cy, hx, hy, moved; uint8_t *img; bv_cursor last; uint64_t serial;
} stream;

stream *wlr_hold(uint64_t id);
void wlr_release(stream *s);
void wlr_begin_cursor(stream *s);

/* Input has its own connection too; the monitor list is read from it. */
int32_t wlr_input_open(void);
void wlr_input_close(void);
int32_t wlr_monitors(char *out, size_t n);
#endif
