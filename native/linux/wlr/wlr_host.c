/* Host for wlroots compositors and others with the same protocols: ext-image-copy-capture for the
 * picture and cursor, virtual pointer and keyboard for input. No permission prompt. */
#include "wlr_int.h"
#include <drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <xf86drm.h>

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER, ses_lock = PTHREAD_MUTEX_INITIALIZER;
static stream *streams[MAX_STREAM]; static uint64_t next_stream = 1;
static conn ses; static int ses_wake = -1; static uint64_t ses_seen;

static void poke(int fd) { uint64_t v = 1; if (write(fd, &v, 8) < 0) {} }

/* ---- open, sessions ---- */
void bv_wlr_host_close(void) {
  uint64_t ids[MAX_STREAM]; int n = 0;
  pthread_mutex_lock(&lock);
  for (int i = 0; i < MAX_STREAM; i++) if (streams[i]) ids[n++] = streams[i]->id;
  pthread_mutex_unlock(&lock);
  while (n) bv_wlr_host_stream_stop(ids[--n]);
  if (ses_wake >= 0) poke(ses_wake);
  pthread_mutex_lock(&ses_lock);
  wlr_hang_up(&ses);
  if (ses_wake >= 0) close(ses_wake);
  ses_wake = -1; ses_seen = 0;
  pthread_mutex_unlock(&ses_lock);
  wlr_input_close();
}
int32_t bv_wlr_host_open(void) {
  if (!bv_dl_wayland_client() || !bv_dl_xkbcommon()) return bv_set_error(BV_E_UNSUPPORTED, "the Wayland libraries aren't installed");
  int32_t r = wlr_input_open();
  if (r < 0) return r;
  if ((r = wlr_dial(&ses)) < 0) { wlr_input_close(); return r; }
  ses_wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  return 0;
}
int32_t bv_wlr_host_sessions(uint8_t *buf, size_t cap) {
  char m[7000], s[8192]; int32_t r = wlr_monitors(m, sizeof m);
  if (r < 0) return r;
  int k = snprintf(s, sizeof s, "{\"backend\":\"wlroots\",\"state\":\"ready\",\"monitors\":[%s],\"workspaces\":[]}", m);
  return bv_put(buf, cap, s, (size_t)k);
}
int32_t bv_wlr_host_sessions_wait(uint32_t ms) {
  uint64_t end = bv_now() + ms * 1000000ull; int32_t r = 0;
  pthread_mutex_lock(&ses_lock);
  while (ses.d) {
    uint64_t sum = 14695981039346656037ull;
    wlr_watch_outputs(&ses);
    for (int i = 0; i < MAX_OUT; i++) if (ses.out[i].o) {
      const output *o = &ses.out[i]; int v[] = { (int)o->id, o->w, o->h, o->transform, o->lx, o->ly, o->lw, o->lh };
      for (int j = 0; j < 8; j++) sum = (sum ^ (uint32_t)v[j]) * 1099511628211ull;
    }
    r = ses_seen && sum != ses_seen; ses_seen = sum;
    int64_t left = wlr_ms_left(end);
    if (r || !left) break;
    if (wlr_nap(&ses, ses_wake, left) < 0) { r = bv_set_error(BV_E_GONE, "the compositor went away"); break; }
  }
  pthread_mutex_unlock(&ses_lock);
  return r;
}

/* ---- streams ---- */
stream *wlr_hold(uint64_t id) {
  stream *s = NULL;
  pthread_mutex_lock(&lock);
  for (int i = 0; i < MAX_STREAM; i++) if (streams[i] && streams[i]->id == id && !streams[i]->closing) { s = streams[i]; s->refs++; }
  pthread_mutex_unlock(&lock);
  if (!s) bv_set_error(BV_E_GONE, "no such stream");
  return s;
}
static void destroy(stream *s) {
  bvc_enc_close(s->enc);
  if (s->c.d) wlr_end_session(&s->g);
  if (s->k.d) wlr_end_session(&s->cg);
  wlr_hang_up(&s->c); wlr_hang_up(&s->k);
  if (s->gbm) gbm_device_destroy(s->gbm);
  if (s->gbm_fd >= 0) close(s->gbm_fd);
  if (s->wake >= 0) close(s->wake);
  pthread_mutex_destroy(&s->cap_lock); pthread_mutex_destroy(&s->cur_lock);
  free(s->bgrx); free(s->img); free(s);
}
void wlr_release(stream *s) {
  pthread_mutex_lock(&lock);
  int gone = --s->refs == 0;
  if (gone) for (int i = 0; i < MAX_STREAM; i++) if (streams[i] == s) streams[i] = NULL;
  pthread_mutex_unlock(&lock);
  if (gone) destroy(s);
}

static int open_encoder(stream *s, int t) {
  int W = t & 1 ? s->g.h : s->g.w, H = t & 1 ? s->g.w : s->g.h, w = W & ~1, h = H & ~1; char err[200] = "";
  double kx = s->cfg.width ? (double)s->cfg.width / W : 1, ky = s->cfg.height ? (double)s->cfg.height / H : 1, k = kx < ky ? kx : ky;
  if (k < 1) { w = (int)(W * k + 0.5) & ~1; h = (int)(H * k + 0.5) & ~1; }
  if (w < 16) w = 16;
  if (h < 16) h = 16;
  bvc_enc_close(s->enc); s->enc = NULL;
  bvc_enc_config c = { .width = w, .height = h, .fps = (int)s->fps, .kbps = (int)s->kbps, .transform = t, .render_node = s->node[0] ? s->node : NULL };
  if (s->cfg.codecs & BV_CODEC_HEVC) {
    static const int hw[] = { BVC_VAAPI, BVC_NVENC };
    c.codec = BVC_HEVC; s->codec = BV_CODEC_HEVC;
    for (int i = 0; i < 2 && !s->enc; i++) { c.backend = hw[i]; s->enc = bvc_enc_open(&c, err, sizeof err); }
  }
  if (!s->enc && (s->cfg.codecs & BV_CODEC_H264)) {
    c.codec = BVC_H264; c.backend = BVC_AUTO; s->codec = BV_CODEC_H264;
    s->enc = bvc_enc_open(&c, err, sizeof err);
  }
  if (!s->enc) return bv_set_error(BV_E_UNSUPPORTED, "no encoder for this client: %s", err);
  s->hw = strstr(bvc_enc_name(s->enc), "vaapi") != NULL;
  s->cur_kbps = s->kbps; s->pend.width = (uint32_t)w; s->pend.height = (uint32_t)h;
  s->has_pend = 0; s->enc_t = t; s->w = W; s->h = H;
  return 0;
}
static int await_limits(conn *c, grab *g) {
  uint64_t end = bv_now() + 2000000000ull;
  while (!g->fresh && !g->stopped && wlr_ms_left(end)) if (wlr_nap(c, -1, wlr_ms_left(end)) < 0) break;
  return g->fresh && !g->stopped && g->w > 0 && g->h > 0 ? 0 : bv_set_error(BV_E_GONE, "the compositor won't share that monitor");
}
static int begin_session(stream *s) {
  output *o = wlr_find(&s->c, s->out_id);
  if (!o) return bv_set_error(BV_E_GONE, "that monitor is gone");
  wlr_end_session(&s->g);
  struct ext_image_capture_source_v1 *src = ext_output_image_capture_source_manager_v1_create_source(s->c.src, o->o);
  s->g.ses = ext_image_copy_capture_manager_v1_create_session(s->c.copy, src, s->cfg.flags & BV_STREAM_CURSOR_IN_VIDEO ? EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_OPTIONS_PAINT_CURSORS : 0);
  wlr_listen(&s->g);
  ext_image_capture_source_v1_destroy(src);
  return await_limits(&s->c, &s->g);
}
/* The GPU the compositor draws with; capture buffers and the encoder must use the same one. */
static void open_gpu(stream *s) {
  drmDevicePtr d = NULL;
  if (!s->g.have_dev || !bv_dl_drm() || !bv_dl_gbm() || drmGetDeviceFromDevId(s->g.dev, 0, &d) != 0) return;
  if (d->available_nodes & (1 << DRM_NODE_RENDER) && strlen(d->nodes[DRM_NODE_RENDER]) < sizeof s->node) {
    strcpy(s->node, d->nodes[DRM_NODE_RENDER]);
    if ((s->gbm_fd = open(s->node, O_RDWR | O_CLOEXEC)) >= 0) s->gbm = gbm_create_device(s->gbm_fd);
  }
  drmFreeDevice(&d);
}
/* level 0: any GPU layout, 1: linear GPU memory, 2: shared memory */
static int make_buffer(stream *s) {
  wlr_drop_buffer(&s->g); s->g.fresh = 0;
  if (s->level < 2 && !s->hw) s->level = 2;
  for (; s->level < 2; s->level++) if (wlr_gpu_buffer(&s->c, &s->g, s->gbm, s->level) == 0) return 0;
  return wlr_shm_buffer(&s->c, &s->g) == 0 ? 0 : bv_set_error(BV_E_FAIL, "no capture buffer this compositor and GPU both accept");
}

int32_t bv_wlr_host_stream_start(const bv_stream_config *cfg, uint64_t *out) {
  if (cfg->target_kind != BV_TARGET_DESKTOP && cfg->target_kind != BV_TARGET_MONITOR) return bv_set_error(BV_E_UNSUPPORTED, "this compositor shares monitors only");
  stream *s = calloc(1, sizeof *s); int32_t r; output *o = NULL; int n = 0;
  if (!s) return BV_E_FAIL;
  s->cfg = *cfg; s->refs = 1; s->next_id = 1; s->kbps = cfg->bitrate_kbps; s->gbm_fd = -1;
  s->wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  pthread_mutex_init(&s->cap_lock, NULL); pthread_mutex_init(&s->cur_lock, NULL);
  if ((r = wlr_dial(&s->c)) < 0 || (r = wlr_dial(&s->k)) < 0) goto fail;
  if (cfg->target_kind == BV_TARGET_MONITOR) o = wlr_find(&s->c, (uint32_t)cfg->target_id);
  else for (int i = 0; i < MAX_OUT; i++) if (s->c.out[i].o) { o = &s->c.out[i]; n++; }
  if (n > 1) { r = bv_set_error(BV_E_UNSUPPORTED, "pick one monitor: this compositor can't send several as one picture"); goto fail; }
  if (!o) { r = bv_set_error(BV_E_GONE, "that monitor is gone"); goto fail; }
  s->out_id = o->id; s->hz = o->mhz > 1000 ? (uint32_t)(o->mhz + 500) / 1000 : 60; s->fps = cfg->max_fps ? cfg->max_fps : s->hz;
  if ((r = begin_session(s)) < 0) goto fail;
  open_gpu(s);
  if ((r = open_encoder(s, o->transform)) < 0 || (r = make_buffer(s)) < 0) goto fail;
  wlr_begin_cursor(s); wl_display_flush(s->k.d);
  pthread_mutex_lock(&lock);
  int i = 0; while (i < MAX_STREAM && streams[i]) i++;
  if (i < MAX_STREAM) { s->id = next_stream++; streams[i] = s; *out = s->id; }
  pthread_mutex_unlock(&lock);
  if (i < MAX_STREAM) return 0;
  r = bv_set_error(BV_E_FAIL, "too many streams");
fail:
  destroy(s);
  return r;
}

/* Encodes the captured buffer. */
static int encode(stream *s, uint64_t t0, int key) {
  grab *g = &s->g; int64_t pts = (int64_t)(t0 / 1000);
  if (g->bo) return bvc_enc_dmabuf(s->enc, &g->dma, pts, key, &s->pkt);
  bvc_rect d = { g->x0 < 0 ? 0 : g->x0, g->y0 < 0 ? 0 : g->y0, 0, 0 };
  d.w = (g->x1 > g->w ? g->w : g->x1) - d.x; d.h = (g->y1 > g->h ? g->h : g->y1) - d.y;
  if (d.w <= 0 || d.h <= 0) d = (bvc_rect){ 0, 0, g->w, g->h };
  const uint8_t *px = g->px;
  if (g->shm_fmt == DRM_FORMAT_XBGR8888 || g->shm_fmt == DRM_FORMAT_ABGR8888) { /* the encoder wants BGRX */
    if (!s->bgrx) { s->bgrx = malloc(g->len); d = (bvc_rect){ 0, 0, g->w, g->h }; if (!s->bgrx) return -1; }
    for (int y = d.y; y < d.y + d.h; y++) {
      const uint32_t *a = (const uint32_t *)g->px + (size_t)y * g->w; uint32_t *b = (uint32_t *)s->bgrx + (size_t)y * g->w;
      for (int x = d.x; x < d.x + d.w; x++) b[x] = (a[x] & 0xff00ff00) | (a[x] & 0xff) << 16 | (a[x] >> 16 & 0xff);
    }
    px = s->bgrx;
  }
  return bvc_enc_pixels(s->enc, px, g->w * 4, g->w, g->h, &d, 1, pts, key, &s->pkt);
}
/* Drops to a simpler buffer kind and starts the session again. */
static int step_down(stream *s, const char *why) {
  if (++s->tries > 20) return bv_set_error(BV_E_FAIL, "%s", why);
  if (s->level < 2) s->level++; else usleep(50000);
  int r = begin_session(s);
  return r < 0 ? r : make_buffer(s);
}
/* Gets one encoded frame into s->pkt. 1 when there is one, 0 on timeout. */
static int32_t fill(stream *s, uint64_t end) {
  grab *g = &s->g; int r;
  for (;;) {
    if (s->stop) return bv_set_error(BV_E_GONE, "the stream was stopped");
    if (g->stopped) return bv_set_error(BV_E_GONE, "that monitor is gone");
    if (s->kbps != s->cur_kbps) { bvc_enc_set_rate(s->enc, (int)s->kbps, 0); s->cur_kbps = s->kbps; }
    if (g->state == FAILED) {
      int why = g->why; wlr_settle(g);
      if (why == EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_STOPPED) { g->stopped = 1; continue; }
      if (why == EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS && !g->fresh && (r = await_limits(&s->c, g)) < 0) return r;
      if (!g->fresh && (r = step_down(s, "the compositor can't copy that monitor")) < 0) return r;
    }
    if (g->fresh && g->state != WAITING) { /* the monitor changed size or format */
      wlr_settle(g); free(s->bgrx); s->bgrx = NULL;
      if ((r = open_encoder(s, s->enc_t)) < 0 || (r = make_buffer(s)) < 0) return r;
      s->resized = 1;
    }
    uint64_t now = bv_now(); int key = s->want_key;
    if (g->state == READY) {
      if (g->transform != s->enc_t) { if ((r = open_encoder(s, g->transform)) < 0) return r; s->resized = s->next_id > 1; }
      r = encode(s, now, key); wlr_settle(g);
      if (r < 0) { /* this GPU can't read that layout */
        if ((r = open_encoder(s, s->enc_t)) < 0 || (r = step_down(s, "encoding failed")) < 0) return r;
        continue;
      }
      s->tries = 0; s->last_ns = now;
    } else if (key && s->next_id > 1 && bvc_enc_repeat(s->enc, (int64_t)(now / 1000), 1, &s->pkt) == 0) {
    } else {
      /* Ask half a refresh early, or a limit equal to the refresh rate would miss every other one. */
      uint64_t gap = 1000000000ull / s->fps, half = 500000000ull / s->hz, due = s->last_ns + (gap > half ? gap - half : 0);
      int64_t left = wlr_ms_left(end), wait = left;
      if (g->state == NONE) { if (now >= due) wlr_ask(g); else if (wlr_ms_left(due) < wait) wait = wlr_ms_left(due); }
      if (!left) { wl_display_flush(s->c.d); return 0; }
      if (wlr_nap(&s->c, s->wake, wait) < 0) return bv_set_error(BV_E_GONE, "the compositor went away");
      continue;
    }
    if (key) s->want_key = 0;
    s->pend.id = s->next_id++; s->pend.capture_ns = now; s->pend.encode_ns = bv_now() - now; s->pend.codec = (uint32_t)s->codec;
    s->pend.ref_id_lo = s->pkt.key ? 0 : (uint32_t)(s->pend.id - 1);
    s->pend.flags = (s->pkt.key ? BV_FRAME_KEY : 0) | (s->resized ? BV_FRAME_RESIZED : 0);
    s->has_pend = 1;
    return 1;
  }
}
int32_t bv_wlr_host_stream_next(uint64_t id, uint32_t ms, bv_frame *info, uint8_t *buf, size_t cap) {
  uint64_t end = bv_now() + ms * 1000000ull; stream *s = wlr_hold(id);
  if (!s) return BV_E_GONE;
  pthread_mutex_lock(&s->cap_lock);
  int32_t r = s->has_pend ? 1 : fill(s, end);
  if (r > 0) {
    if (s->pkt.size > cap) r = BV_E_SPACE;
    else { memcpy(buf, s->pkt.data, s->pkt.size); *info = s->pend; s->has_pend = 0; s->resized = 0; r = (int32_t)s->pkt.size; }
  }
  pthread_mutex_unlock(&s->cap_lock);
  wlr_release(s);
  return r;
}
int32_t bv_wlr_host_stream_recover(uint64_t id, uint64_t good) {
  stream *s = wlr_hold(id);
  if (!s) return BV_E_GONE;
  s->want_key = 1; poke(s->wake); wlr_release(s);
  return 0;
}
int32_t bv_wlr_host_stream_tune(uint64_t id, uint32_t kbps, uint32_t fps) {
  stream *s = wlr_hold(id);
  if (!s) return BV_E_GONE;
  if (kbps) s->kbps = kbps;
  if (fps) s->fps = fps;
  wlr_release(s);
  return 0;
}
int32_t bv_wlr_host_stream_stop(uint64_t id) {
  stream *s = wlr_hold(id); int others = 0;
  if (!s) return BV_E_GONE;
  pthread_mutex_lock(&lock);
  if (!s->closing) { s->closing = 1; s->refs--; }
  for (int i = 0; i < MAX_STREAM; i++) others += streams[i] && !streams[i]->closing;
  pthread_mutex_unlock(&lock);
  s->stop = 1; poke(s->wake);
  if (!others) bv_wlr_host_input(0, &(bv_input){ .type = BV_IN_RELEASE_ALL }, 1);
  wlr_release(s);
  return 0;
}
int32_t bv_wlr_host_features(uint64_t id) { stream *s = wlr_hold(id); if (!s) return 0; wlr_release(s); return BV_FEATURE_RELATIVE; }
int32_t bv_wlr_host_presence(const uint8_t *who, size_t len) { return bv_set_error(BV_E_UNSUPPORTED, "the tray shows this here"); }
