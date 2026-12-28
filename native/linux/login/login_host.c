/* Host for the login screen. Runs as the owner, without privileges: pictures come from the keeper over a
 * socket, and input goes to two virtual devices it opened for us. What is typed is passed on, never kept. */
#include "bv_codec.h"
#include "login.h"
#include <drm_fourcc.h>
#include <errno.h>
#include <linux/dma-buf.h>
#include <linux/input-event-codes.h>
#include <linux/input.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <unistd.h>

BV_HOST_BACKEND(bv_login)

typedef struct {
  uint64_t id; bv_stream_config cfg; login_monitor m; atomic_int refs, stop, want_key; _Atomic uint32_t kbps, fps;
  pthread_mutex_t cap; bvc_encoder *enc; int codec, no_gpu; uint32_t cur_kbps, fb; uint64_t next_id, last_ns, sent_ns; uint8_t *shadow; size_t shadow_len;
  bv_frame pend; bvc_packet pkt; int has_pend, resized;
} stream;
#define MAX_STREAM 4
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER, ask_lock = PTHREAD_MUTEX_INITIALIZER, in_lock = PTHREAD_MUTEX_INITIALIZER;
static stream *streams[MAX_STREAM]; static uint64_t next_stream = 1;
static uint8_t held[32], held_btn; static _Atomic uint64_t typed_ns;
/* The login screen draws its pointer in hardware, where a capture can't see it, so we send our own. */
static pthread_mutex_t cur_lock = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t cur_moved = PTHREAD_COND_INITIALIZER;
static int cur_x = 32768, cur_y = 32768; static uint64_t cur_n = 1;

/* ---- the keeper ---- */
static int keeper(uint32_t op, uint32_t id, void *out, size_t n, int *fds, int *nfd) {
  char room[CMSG_SPACE(4 * sizeof(int))]; struct msghdr m = { .msg_iov = &(struct iovec){ out, n }, .msg_iovlen = 1, .msg_control = room, .msg_controllen = sizeof room };
  pthread_mutex_lock(&ask_lock);
  ssize_t r = send(LOGIN_SOCK, &(login_ask){ op, id }, sizeof(login_ask), MSG_NOSIGNAL);
  if (r > 0) do r = recvmsg(LOGIN_SOCK, &m, MSG_CMSG_CLOEXEC); while (r < 0 && errno == EINTR);
  pthread_mutex_unlock(&ask_lock);
  if (nfd) *nfd = 0;
  for (struct cmsghdr *c = r > 0 ? CMSG_FIRSTHDR(&m) : NULL; c; c = CMSG_NXTHDR(&m, c))
    if (c->cmsg_type == SCM_RIGHTS && fds) { *nfd = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int)); memcpy(fds, CMSG_DATA(c), (size_t)*nfd * sizeof(int)); }
  return r == (ssize_t)n ? 0 : bv_set_error(BV_E_GONE, "the BloodVNC service went away");
}
int32_t bv_login_host_open(void) {
  login_list l;
  prctl(PR_SET_DUMPABLE, 0); /* other programs of this user can't look inside */
  int32_t r = keeper(LOGIN_LIST, 0, &l, sizeof l, NULL, NULL);

  return r;
}
static int monitors(char *out, size_t cap) {
  login_list l; int k = 0; out[0] = 0;
  if (keeper(LOGIN_LIST, 0, &l, sizeof l, NULL, NULL) < 0) return BV_E_GONE;
  for (int i = 0; i < l.count && i < LOGIN_MAX_MON; i++) {
    const login_monitor *m = &l.m[i];
    k += snprintf(out + k, cap - (size_t)k, "%s{\"id\":%u,\"name\":\"%s\",\"x\":%d,\"y\":%d,\"width\":%d,\"height\":%d,\"scale\":1,\"transform\":0,\"refresh\":%d,\"primary\":%s}",
                  i ? "," : "", m->id, m->name, m->x, m->y, m->w, m->h, (m->mhz + 500) / 1000, i ? "false" : "true");
  }
  return 0;
}
int32_t bv_login_host_sessions(uint8_t *buf, size_t cap) {
  char m[3000], s[3200]; int32_t r = monitors(m, sizeof m);
  if (r < 0) return r;
  int k = snprintf(s, sizeof s, "{\"backend\":\"login\",\"state\":\"%s\",\"monitors\":[%s],\"workspaces\":[]}", *m ? "login" : "asleep", m);
  return bv_put(buf, cap, s, (size_t)k);
}
int32_t bv_login_host_sessions_wait(uint32_t ms) {
  static char seen[3000]; char m[3000]; uint64_t end = bv_now() + ms * 1000000ull;
  for (;;) {
    int32_t r = monitors(m, sizeof m); if (r < 0) return r;
    int changed = *seen && strcmp(m, seen) != 0; strcpy(seen, m);
    uint64_t now = bv_now(), left = now < end ? (end - now) / 1000 : 0;
    if (changed || !left) return changed;
    usleep(left < 1000000 ? (useconds_t)left : 999999);
  }
}

/* ---- streams ---- */
static stream *hold(uint64_t id) {
  stream *s = NULL;
  pthread_mutex_lock(&lock);
  for (int i = 0; i < MAX_STREAM; i++) if (streams[i] && streams[i]->id == id && !streams[i]->stop) { s = streams[i]; s->refs++; }
  pthread_mutex_unlock(&lock);
  if (!s) bv_set_error(BV_E_GONE, "no such stream");
  return s;
}
static void release(stream *s) {
  pthread_mutex_lock(&lock);
  int gone = --s->refs == 0;
  if (gone) for (int i = 0; i < MAX_STREAM; i++) if (streams[i] == s) streams[i] = NULL;
  pthread_mutex_unlock(&lock);
  if (gone) { bvc_enc_close(s->enc); free(s->shadow); pthread_mutex_destroy(&s->cap); free(s); }
}
static int open_encoder(stream *s) {
  char err[200] = ""; int w = s->m.w & ~1, h = s->m.h & ~1;
  double kx = s->cfg.width ? (double)s->cfg.width / s->m.w : 1, ky = s->cfg.height ? (double)s->cfg.height / s->m.h : 1, k = kx < ky ? kx : ky;
  if (k < 1) { w = (int)(w * k) & ~1; h = (int)(h * k) & ~1; }
  bvc_enc_config c = { .width = w < 16 ? 16 : w, .height = h < 16 ? 16 : h, .fps = (int)s->fps, .kbps = (int)s->kbps };
  static const struct { uint32_t bit; int codec, backend; } order[] = {
    { BV_CODEC_HEVC, BVC_HEVC, BVC_VAAPI }, { BV_CODEC_HEVC, BVC_HEVC, BVC_NVENC }, { BV_CODEC_H264, BVC_H264, BVC_AUTO } };
  bvc_enc_close(s->enc); s->enc = NULL;
  for (int i = 0; i < 3 && !s->enc; i++) if (s->cfg.codecs & order[i].bit) {
    c.codec = order[i].codec; c.backend = order[i].backend; s->codec = (int)order[i].bit;
    s->enc = bvc_enc_open(&c, err, sizeof err);
  }
  if (!s->enc) return bv_set_error(BV_E_UNSUPPORTED, "no encoder for this client: %s", err);
  s->pend.width = (uint32_t)c.width; s->pend.height = (uint32_t)c.height; s->cur_kbps = s->kbps; s->no_gpu = 0; s->fb = 0; s->has_pend = 0;
  return 0;
}
int32_t bv_login_host_stream_start(const bv_stream_config *cfg, uint64_t *out) {
  login_list l; int i, k = 0; int32_t r = keeper(LOGIN_LIST, 0, &l, sizeof l, NULL, NULL);
  if (r < 0) return r;
  if (cfg->target_kind == BV_TARGET_MONITOR) while (k < l.count && l.m[k].id != (uint32_t)cfg->target_id) k++;
  if (k >= l.count) k = 0; /* ids change at login; show the main screen rather than nothing */
  if (!l.count) return bv_set_error(BV_E_AGAIN, "no monitor is on yet");
  stream *s = calloc(1, sizeof *s); if (!s) return BV_E_FAIL;
  s->cfg = *cfg; s->m = l.m[k]; s->refs = 1; s->next_id = 1; s->kbps = cfg->bitrate_kbps; pthread_mutex_init(&s->cap, NULL);
  s->fps = (uint32_t)(s->m.mhz + 500) / 1000; if (!s->fps) s->fps = 60;
  if (cfg->max_fps && cfg->max_fps < s->fps) s->fps = cfg->max_fps;
  r = open_encoder(s);
  pthread_mutex_lock(&lock);
  for (i = 0; i < MAX_STREAM && streams[i]; i++) {}
  if (r == 0 && i < MAX_STREAM) { s->id = next_stream++; streams[i] = s; *out = s->id; }
  pthread_mutex_unlock(&lock);
  if (r == 0 && i < MAX_STREAM) return 0;
  s->refs = 1; release(s);
  return r < 0 ? r : bv_set_error(BV_E_FAIL, "too many streams");
}
/* Plain pixels, for machines without a GPU encoder. 2: nothing changed since the last one.
 * The copy matters: screen memory is slow to read, and encoders read it more than once. */
static int copy_in(stream *s, const login_frame *f, int fd, int64_t pts, int key) {
  if (f->modifier != DRM_FORMAT_MOD_LINEAR && f->modifier != DRM_FORMAT_MOD_INVALID) return -1;
  if (f->fourcc != DRM_FORMAT_XRGB8888 && f->fourcc != DRM_FORMAT_ARGB8888) return -1;
  size_t at = f->offset[0] + (size_t)f->m.y * f->stride[0] + (size_t)f->m.x * 4, len = f->offset[0] + (size_t)f->stride[0] * f->height;
  uint8_t *p = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, 0); if (p == MAP_FAILED) return -1;
  struct dma_buf_sync b = { DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ }; ioctl(fd, DMA_BUF_IOCTL_SYNC, &b);
  size_t row = (size_t)f->m.w * 4, size = row * (size_t)f->m.h; int same = s->shadow && s->shadow_len == size, r = 2;
  if (!same) { free(s->shadow); s->shadow = malloc(size + row); s->shadow_len = size; }
  for (int y = 0; s->shadow && y < f->m.h; y++) {
    uint8_t *old = s->shadow + (size_t)y * row, *line = s->shadow + size;
    memcpy(line, p + at + (size_t)y * f->stride[0], row);
    if (!same || memcmp(old, line, row)) { memcpy(old, line, row); same = 0; }
  }
  b.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ; ioctl(fd, DMA_BUF_IOCTL_SYNC, &b);
  munmap(p, len);
  if (!s->shadow) { s->shadow_len = 0; return -1; }
  if (!same || key || s->next_id == 1) r = bvc_enc_pixels(s->enc, s->shadow, (int)row, f->m.w, f->m.h, NULL, 0, pts, key, &s->pkt);
  return r;
}
static int32_t grab(stream *s, uint64_t now) {
  login_frame f; int fd[4], n = 0, r = -1, key = s->want_key; int64_t pts = (int64_t)(now / 1000);
  if (keeper(LOGIN_FRAME, s->m.id, &f, sizeof f, fd, &n) < 0) return BV_E_GONE;
  if (!f.planes || n < f.planes) { for (int i = 0; i < n; i++) close(fd[i]); return 0; } /* blank for now */
  /* A new buffer means a new picture. Some login screens draw into the same one, so look at that now and then too,
   * and often while someone is typing or pointing. */
  if (f.fb == s->fb && !key && now - s->last_ns < (now - typed_ns < 700000000 ? 16000000 : 100000000)) { for (int i = 0; i < n; i++) close(fd[i]); return 0; }
  if (f.m.w != s->m.w || f.m.h != s->m.h) { s->m.w = f.m.w; s->m.h = f.m.h; s->resized = 1; if ((r = open_encoder(s)) < 0) goto done; key = 1; }
  r = -1;
  int whole = !f.m.x && !f.m.y && (uint32_t)f.m.w == f.width && (uint32_t)f.m.h == f.height;
  int flat = f.modifier == DRM_FORMAT_MOD_LINEAR && f.planes == 1;
  if (!s->no_gpu && (whole || flat)) {
    bvc_dmabuf d = { .width = f.m.w, .height = f.m.h, .planes = f.planes, .fourcc = f.fourcc, .modifier = f.modifier };
    for (int i = 0; i < f.planes; i++) { d.fd[i] = fd[i]; d.offset[i] = f.offset[i]; d.stride[i] = f.stride[i]; }
    if (!whole) d.offset[0] += (uint32_t)f.m.y * f.stride[0] + (uint32_t)f.m.x * 4;
    if ((r = bvc_enc_dmabuf(s->enc, &d, pts, key, &s->pkt)) < 0) s->no_gpu = 1;
  }
  if (r < 0 && (r = copy_in(s, &f, fd[0], pts, key)) < 0) r = bv_set_error(BV_E_FAIL, "can't read this GPU's login screen (format %.4s, layout %llx)", (char *)&f.fourcc, (unsigned long long)f.modifier);
  else { s->fb = f.fb; s->last_ns = now; if (key) s->want_key = 0; r = r == 2 ? 0 : 1; }
done:
  for (int i = 0; i < n; i++) close(fd[i]);
  return r;
}
int32_t bv_login_host_stream_next(uint64_t id, uint32_t ms, bv_frame *info, uint8_t *buf, size_t cap) {
  uint64_t end = bv_now() + ms * 1000000ull; stream *s = hold(id); int32_t r = 0;
  if (!s) return BV_E_GONE;
  pthread_mutex_lock(&s->cap);
  while (!s->has_pend && !r) {
    uint64_t gap = 1000000000ull / s->fps, now = bv_now(), due = s->sent_ns + gap;
    if (s->stop) { r = bv_set_error(BV_E_GONE, "the stream was stopped"); break; }
    if (now < due && !s->want_key) { if (now >= end) break; uint64_t t = due < end ? due : end; usleep((useconds_t)((t - now) / 1000 + 1)); continue; }
    s->sent_ns = now;
    if (s->kbps != s->cur_kbps) { bvc_enc_set_rate(s->enc, (int)s->kbps, 0); s->cur_kbps = s->kbps; }
    r = grab(s, now);
    if (r == 0) { if (now >= end) break; if (s->want_key) usleep(5000); continue; }
    if (r < 0) break;
    s->pend.id = s->next_id++; s->pend.capture_ns = now; s->pend.encode_ns = bv_now() - now; s->pend.codec = (uint32_t)s->codec;
    s->pend.ref_id_lo = s->pkt.key ? 0 : (uint32_t)(s->pend.id - 1);
    s->pend.flags = (s->pkt.key ? BV_FRAME_KEY : 0) | (s->resized ? BV_FRAME_RESIZED : 0); s->has_pend = 1;
  }
  if (s->has_pend && r >= 0) {
    if (s->pkt.size > cap) r = BV_E_SPACE;
    else { memcpy(buf, s->pkt.data, s->pkt.size); *info = s->pend; s->has_pend = 0; s->resized = 0; r = (int32_t)s->pkt.size; }
  }
  pthread_mutex_unlock(&s->cap);
  release(s);
  return r;
}
int32_t bv_login_host_stream_recover(uint64_t id, uint64_t good) { stream *s = hold(id); if (!s) return BV_E_GONE; s->want_key = 1; release(s); return 0; }
int32_t bv_login_host_stream_tune(uint64_t id, uint32_t kbps, uint32_t fps) {
  stream *s = hold(id); if (!s) return BV_E_GONE;
  if (kbps) s->kbps = kbps;
  if (fps) s->fps = fps;
  release(s);
  return 0;
}
int32_t bv_login_host_stream_stop(uint64_t id) {
  stream *s = hold(id); int others = 0; if (!s) return BV_E_GONE;
  pthread_mutex_lock(&lock);
  if (!s->stop) { s->stop = 1; s->refs--; }
  for (int i = 0; i < MAX_STREAM; i++) others += streams[i] && !streams[i]->stop;
  pthread_mutex_unlock(&lock);
  pthread_cond_broadcast(&cur_moved);
  if (!others) bv_login_host_input(0, &(bv_input){ .type = BV_IN_RELEASE_ALL }, 1);
  release(s);
  return 0;
}
void bv_login_host_close(void) {
  for (int i = 0; i < MAX_STREAM; i++) { pthread_mutex_lock(&lock); uint64_t id = streams[i] ? streams[i]->id : 0; pthread_mutex_unlock(&lock); if (id) bv_login_host_stream_stop(id); }

}
int32_t bv_login_host_features(uint64_t id) { return 0; } /* nothing at a login screen needs it */
int32_t bv_login_host_presence(const uint8_t *who, size_t n) { return 0; }

/* ---- pointer picture ---- */
static const char *const arrow[] = {
  "#           ", "##          ", "#.#         ", "#..#        ", "#...#       ", "#....#      ", "#.....#     ", "#......#    ", "#.......#   ", "#........#  ",
  "#.....##### ", "#..#..#     ", "#.# #..#    ", "##  #..#    ", "#    #..#   ", "     #..#   ", "      ##    " };
enum { ARROW_W = 12, ARROW_H = sizeof arrow / sizeof *arrow };
int32_t bv_login_host_cursor(uint64_t id, uint32_t ms, uint64_t known, bv_cursor *info, uint8_t *buf, size_t cap) {
  static uint64_t told; stream *s = hold(id); if (!s) return BV_E_GONE;
  struct timespec t; clock_gettime(CLOCK_REALTIME, &t); uint64_t ns = (uint64_t)t.tv_nsec + ms * 1000000ull;
  t.tv_sec += (time_t)(ns / 1000000000); t.tv_nsec = (long)(ns % 1000000000); int32_t r = 0;
  pthread_mutex_lock(&cur_lock);
  while (known == 1 && told == cur_n && !s->stop && !r) r = pthread_cond_timedwait(&cur_moved, &cur_lock, &t);
  r = s->stop ? bv_set_error(BV_E_GONE, "the stream was stopped") : known == 1 && told == cur_n ? 0 : 1;
  *info = (bv_cursor){ .serial = 1, .x = cur_x, .y = cur_y, .visible = 1, .width = ARROW_W, .height = ARROW_H };
  if (r > 0) told = cur_n;
  pthread_mutex_unlock(&cur_lock);
  if (r > 0 && known != 1) {
    if (cap < ARROW_W * ARROW_H * 4) r = BV_E_SPACE;
    else {
      for (int y = 0; y < ARROW_H; y++) for (int x = 0; x < ARROW_W; x++) { uint32_t p = arrow[y][x] == '#' ? 0xff000000 : arrow[y][x] == '.' ? 0xffffffff : 0; memcpy(buf + (y * ARROW_W + x) * 4, &p, 4); }
      r = ARROW_W * ARROW_H * 4;
    }
  }
  release(s);
  return r;
}

/* ---- input ---- */
static void emit(int fd, int type, int code, int value) {
  struct input_event e = { .type = (uint16_t)type, .code = (uint16_t)code, .value = value };
  if (write(fd, &e, sizeof e) < 0) {}
}
static void key(uint32_t code, int down) {
  uint8_t bit = (uint8_t)(1 << (code & 7));
  if (!code || code > 247 || !!(held[code >> 3] & bit) == down) return;
  held[code >> 3] ^= bit; emit(LOGIN_KEYS, EV_KEY, (int)code, down); emit(LOGIN_KEYS, EV_SYN, SYN_REPORT, 0);
}
static void button(uint32_t b, int down) {
  static const int code[] = { 0, BTN_LEFT, BTN_MIDDLE, BTN_RIGHT, BTN_SIDE, BTN_EXTRA }; uint8_t bit = (uint8_t)(1 << b);
  if (b < 1 || b > 5 || !!(held_btn & bit) == down) return;
  held_btn ^= bit; emit(LOGIN_POINTER, EV_KEY, code[b], down);
}
static void wheel(int fine, int coarse, int v, int *rest) {
  if (!v) return;
  emit(LOGIN_POINTER, EV_REL, fine, v); *rest += v;
  if (*rest / 120) { emit(LOGIN_POINTER, EV_REL, coarse, *rest / 120); *rest %= 120; }
}
/* The virtual pointer spans every monitor, so place the point inside the whole desktop. */
static void point(const bv_input *e, const login_monitor *m, const login_list *l) {
  int x = e->x < 0 ? 0 : e->x > 65535 ? 65535 : e->x, y = e->y < 0 ? 0 : e->y > 65535 ? 65535 : e->y, W = 0, H = 0;
  pthread_mutex_lock(&cur_lock); cur_x = x; cur_y = y; cur_n++; pthread_cond_broadcast(&cur_moved); pthread_mutex_unlock(&cur_lock);
  for (int i = 0; i < l->count; i++) { if (l->m[i].x + l->m[i].w > W) W = l->m[i].x + l->m[i].w; if (l->m[i].y + l->m[i].h > H) H = l->m[i].y + l->m[i].h; }
  if (m && W > 1 && H > 1) {
    x = (int)(((double)m->x + (double)x / 65535 * (m->w - 1)) / (W - 1) * 65535 + 0.5); y = (int)(((double)m->y + (double)y / 65535 * (m->h - 1)) / (H - 1) * 65535 + 0.5);
  }
  emit(LOGIN_POINTER, EV_ABS, ABS_X, x); emit(LOGIN_POINTER, EV_ABS, ABS_Y, y);
}
int32_t bv_login_host_input(uint64_t id, const bv_input *ev, size_t n) {
  static int rx, ry; static login_list l; static uint64_t l_at; login_monitor m; int have = 0;
  if (id) { stream *s = hold(id); if (!s) return BV_E_GONE; m = s->m; have = 1; release(s); }
  typed_ns = bv_now();
  pthread_mutex_lock(&in_lock);
  if (id && bv_now() - l_at > 1000000000) { keeper(LOGIN_LIST, 0, &l, sizeof l, NULL, NULL); l_at = bv_now(); }
  for (size_t i = 0; i < n; i++) {
    const bv_input *e = &ev[i];
    switch (e->type) {
    case BV_IN_MOVE: point(e, have ? &m : NULL, &l); break;
    case BV_IN_BUTTON: if (have) { point(e, &m, &l); emit(LOGIN_POINTER, EV_SYN, SYN_REPORT, 0); } button(e->code, e->value != 0); break;
    case BV_IN_SCROLL: wheel(REL_WHEEL_HI_RES, REL_WHEEL, -e->y, &ry); wheel(REL_HWHEEL_HI_RES, REL_HWHEEL, e->x, &rx); break;
    case BV_IN_KEY: if (e->value != 2) key(bv_hid_to_evdev(e->code), e->value != 0); continue;
    case BV_IN_RELEASE_ALL: for (uint32_t k = 1; k < 248; k++) key(k, 0); for (uint32_t b = 1; b <= 5; b++) button(b, 0); break;
    default: continue;
    }
    emit(LOGIN_POINTER, EV_SYN, SYN_REPORT, 0);
  }
  pthread_mutex_unlock(&in_lock);
  return 0;
}
