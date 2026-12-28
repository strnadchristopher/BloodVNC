/* Host for GNOME, KDE and other Wayland desktops without the wlroots protocols: the desktop portal grants
 * access, PipeWire carries the picture, and the portal takes input.
 *
 * The desktop asks the person at the screen once. It then gives us a token that makes later starts silent,
 * until they revoke it. There is no way around that first question, by design. */
#include "bv_codec.h"
#include "bv_linux.h"
#include <drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <systemd/sd-bus.h>
#include <unistd.h>
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wgnu-statement-expression"
#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>
#pragma GCC diagnostic pop

BV_HOST_BACKEND(bv_portal)
int32_t bv_shell_data_dir(uint8_t *buf, size_t cap);

#define DEST "org.freedesktop.portal.Desktop"
#define PATH "/org/freedesktop/portal/desktop"
#define CAST "org.freedesktop.portal.ScreenCast"
#define REMOTE "org.freedesktop.portal.RemoteDesktop"
#define MAX_MON 16
#define MAX_STREAM 4

typedef struct { uint32_t node; int x, y, w, h; } monitor;
typedef struct {
  uint64_t id; bv_stream_config cfg; monitor m; atomic_int refs, stop, want_key; _Atomic uint32_t kbps, fps;
  struct pw_stream *pw; struct spa_hook hook;
  /* under the PipeWire loop lock */
  struct pw_buffer *fresh, *taken; atomic_int busy; int lost, w, h; uint32_t fourcc; uint64_t modifier, fresh_ns;
  /* under cap */
  pthread_mutex_t cap; bvc_encoder *enc; int codec, enc_w, enc_h, hw, no_gpu, has_pend, resized; uint32_t cur_kbps; uint64_t next_id, last_ns; bv_frame pend; bvc_packet pkt;
  /* under cur */
  pthread_mutex_t cur; pthread_cond_t moved; int cx, cy, seen; uint32_t cw, ch, hx, hy; uint64_t serial, change, told; uint8_t *img; size_t img_len;
} stream;

enum { ASKING, READY, OFF };
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER, bus_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static stream *streams[MAX_STREAM]; static uint64_t next_stream = 1, version = 1, asked_at;
static monitor mon[MAX_MON]; static int nmon, state = OFF, open_, wake = -1; static atomic_int quit, ask_again;
static pthread_t worker;
static sd_bus *bus; static char session[256]; static uint32_t serial_no;
static struct pw_thread_loop *loop; static struct pw_context *ctx; static struct pw_core *core;

static void poke(void) { uint64_t v = 1; if (wake >= 0 && write(wake, &v, 8) < 0) {} }
static void set_state(int s) { pthread_mutex_lock(&lock); state = s; version++; pthread_cond_broadcast(&changed); pthread_mutex_unlock(&lock); }

/* ---- asking the portal ---- */
typedef struct { int done; uint32_t code, devices; char session[256], token[512]; monitor m[MAX_MON]; int n; } answer;

static int token_file(char *p, size_t n) {
  char d[4096]; int k = bv_shell_data_dir((uint8_t *)d, sizeof d - 1);
  if (k <= 0) return -1;
  d[k] = 0;
  return snprintf(p, n, "%s/screen-share.token", d) < (int)n ? 0 : -1;
}
static void load_token(char *t, size_t n) {
  char p[4200]; t[0] = 0; int fd = token_file(p, sizeof p) < 0 ? -1 : open(p, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  ssize_t k = fd >= 0 ? read(fd, t, n - 1) : 0;
  t[k > 0 ? k : 0] = 0;
  if (fd >= 0) close(fd);
}
static void save_token(const char *t) {
  char p[4200], q[4300]; if (token_file(p, sizeof p) < 0) return;
  snprintf(q, sizeof q, "%s.new", p); unlink(q);
  int fd = open(q, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600); if (fd < 0) return;
  int ok = write(fd, t, strlen(t)) == (ssize_t)strlen(t); close(fd);
  if (!ok || rename(q, p) < 0) unlink(q);
}
static void read_streams(sd_bus_message *m, answer *a) {
  if (sd_bus_message_enter_container(m, 'a', "(ua{sv})") < 0) return;
  while (sd_bus_message_enter_container(m, 'r', "ua{sv}") > 0) {
    monitor q = { 0 }; const char *k;
    sd_bus_message_read(m, "u", &q.node); sd_bus_message_enter_container(m, 'a', "{sv}");
    while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
      sd_bus_message_read(m, "s", &k);
      if (!strcmp(k, "position")) sd_bus_message_read(m, "v", "(ii)", &q.x, &q.y);
      else if (!strcmp(k, "size")) sd_bus_message_read(m, "v", "(ii)", &q.w, &q.h);
      else sd_bus_message_skip(m, "v");
      sd_bus_message_exit_container(m);
    }
    sd_bus_message_exit_container(m); sd_bus_message_exit_container(m);
    if (a->n < MAX_MON) a->m[a->n++] = q;
  }
  sd_bus_message_exit_container(m);
}
static int on_response(sd_bus_message *m, void *user, sd_bus_error *e) {
  answer *a = user; const char *k, *v;
  if (a->done || sd_bus_message_read(m, "u", &a->code) < 0) return 0;
  a->done = 1; sd_bus_message_enter_container(m, 'a', "{sv}");
  while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
    sd_bus_message_read(m, "s", &k);
    if (!strcmp(k, "session_handle") && sd_bus_message_read(m, "v", "s", &v) >= 0) snprintf(a->session, sizeof a->session, "%s", v);
    else if (!strcmp(k, "restore_token") && sd_bus_message_read(m, "v", "s", &v) >= 0) snprintf(a->token, sizeof a->token, "%s", v);
    else if (!strcmp(k, "devices")) sd_bus_message_read(m, "v", "u", &a->devices);
    else if (!strcmp(k, "streams")) { sd_bus_message_enter_container(m, 'v', "a(ua{sv})"); read_streams(m, a); sd_bus_message_exit_container(m); }
    else sd_bus_message_skip(m, "v");
    sd_bus_message_exit_container(m);
  }
  return 0;
}
static int closed(sd_bus_message *m, void *user, sd_bus_error *e) { session[0] = 0; return 0; }

/* Waits for bus traffic without holding the lock, so input can go out meanwhile. */
static int turn(int ms) {
  pthread_mutex_lock(&bus_lock);
  int r, did = 0; while ((r = sd_bus_process(bus, NULL)) > 0) did = 1;
  struct pollfd p[2] = { { sd_bus_get_fd(bus), (short)sd_bus_get_events(bus), 0 }, { wake, POLLIN, 0 } };
  pthread_mutex_unlock(&bus_lock);
  if (r < 0 || did) return r; /* something arrived: let the caller look before sleeping */
  if (poll(p, 2, ms) < 0 && errno != EINTR) return -errno;
  uint64_t v; if (p[1].revents && read(wake, &v, 8) < 0) {}
  return 0;
}
/* Sends one portal request and waits for its answer. `what`: 'c' create, 'd' devices, 's' sources, 'g' start. */
static int request(char what, const char *restore, answer *a) {
  char tok[40], path[300], me[128]; const char *u = NULL; sd_bus_message *m = NULL, *back = NULL; sd_bus_slot *slot = NULL; sd_bus_error err = SD_BUS_ERROR_NULL;
  *a = (answer){ .devices = 3 }; snprintf(tok, sizeof tok, "bloodvnc%u", ++serial_no);
  pthread_mutex_lock(&bus_lock);
  sd_bus_get_unique_name(bus, &u); snprintf(me, sizeof me, "%s", u ? u + 1 : ""); for (char *c = me; *c; c++) if (*c == '.') *c = '_';
  snprintf(path, sizeof path, PATH "/request/%s/%s", me, tok);
  int r = sd_bus_match_signal(bus, &slot, DEST, path, "org.freedesktop.portal.Request", "Response", on_response, a);
  if (r >= 0) r = sd_bus_message_new_method_call(bus, &m, DEST, PATH, what == 's' ? CAST : REMOTE, what == 'c' ? "CreateSession" : what == 'd' ? "SelectDevices" : what == 's' ? "SelectSources" : "Start");
  if (r >= 0 && what != 'c') r = sd_bus_message_append(m, "o", session);
  if (r >= 0 && what == 'g') r = sd_bus_message_append(m, "s", "");
  if (r >= 0) r = sd_bus_message_open_container(m, 'a', "{sv}");
  if (r >= 0) r = sd_bus_message_append(m, "{sv}", "handle_token", "s", tok);
  if (r >= 0 && what == 'c') r = sd_bus_message_append(m, "{sv}", "session_handle_token", "s", tok);
  if (r >= 0 && what == 'd') r = sd_bus_message_append(m, "{sv}{sv}", "types", "u", 3, "persist_mode", "u", 2);
  if (r >= 0 && what == 'd' && *restore) r = sd_bus_message_append(m, "{sv}", "restore_token", "s", restore);
  if (r >= 0 && what == 's') r = sd_bus_message_append(m, "{sv}{sv}{sv}", "types", "u", 1, "multiple", "b", 1, "cursor_mode", "u", 4);
  if (r >= 0) r = sd_bus_message_close_container(m);
  if (r >= 0) r = sd_bus_call(bus, m, 5000000, &err, &back);
  pthread_mutex_unlock(&bus_lock);
  while (r >= 0 && !a->done && !quit) r = turn(-1);
  pthread_mutex_lock(&bus_lock);
  sd_bus_slot_unref(slot); sd_bus_message_unref(m); sd_bus_message_unref(back); sd_bus_error_free(&err);
  pthread_mutex_unlock(&bus_lock);
  return r < 0 || quit ? -1 : a->code ? 1 : 0;
}

/* ---- PipeWire ---- */
static void pw_down(void) {
  if (!loop) return;
  pw_thread_loop_lock(loop);
  pthread_mutex_lock(&lock);
  for (int i = 0; i < MAX_STREAM; i++) if (streams[i] && streams[i]->pw) { pw_stream_destroy(streams[i]->pw); streams[i]->pw = NULL; streams[i]->lost = 1; }
  pthread_mutex_unlock(&lock);
  pw_thread_loop_signal(loop, false);
  if (core) pw_core_disconnect(core);
  if (ctx) pw_context_destroy(ctx);
  core = NULL; ctx = NULL;
  pw_thread_loop_unlock(loop);
}
static int pw_up(int fd) {
  if (!loop) { pw_init(NULL, NULL); if (!(loop = pw_thread_loop_new("bloodvnc", NULL)) || pw_thread_loop_start(loop) < 0) { close(fd); return -1; } }
  pw_thread_loop_lock(loop);
  ctx = pw_context_new(pw_thread_loop_get_loop(loop), NULL, 0);
  core = ctx ? pw_context_connect_fd(ctx, fd, NULL, 0) : NULL; /* takes the file */
  pw_thread_loop_unlock(loop);
  if (!ctx) close(fd);
  return core ? 0 : -1;
}

static uint32_t allowed = 3; /* 1 keyboard, 2 pointer */
/* One round: ask, share until it ends. */
static void share(void) {
  static answer a; char tok[512]; sd_bus_slot *slot = NULL; sd_bus_message *back = NULL; int fd = -1;
  load_token(tok, sizeof tok); asked_at = bv_now(); session[0] = 0;
  int r = request('c', "", &a);
  if (r == 0) {
    snprintf(session, sizeof session, "%s", a.session);
    pthread_mutex_lock(&bus_lock); sd_bus_match_signal(bus, &slot, DEST, session, "org.freedesktop.portal.Session", "Closed", closed, NULL); pthread_mutex_unlock(&bus_lock);
    if ((r = request('d', tok, &a)) == 0 && (r = request('s', "", &a)) == 0) r = request('g', "", &a);
  }
  if (r == 0 && a.n) {
    /* GNOME leaves "Allow Remote Interaction" off. Don't keep that answer, or it would never ask again. */
    char p[4200]; allowed = a.devices & 3;
    if (allowed == 3) { if (*a.token) save_token(a.token); }
    else { if (token_file(p, sizeof p) >= 0) unlink(p); fputs("Sharing the picture only. To allow mouse and keyboard, share again and switch on \"Allow Remote Interaction\" when asked.\n", stderr); }
    pthread_mutex_lock(&bus_lock);
    r = sd_bus_call_method(bus, DEST, PATH, CAST, "OpenPipeWireRemote", NULL, &back, "oa{sv}", session, 0);
    if (r >= 0 && (r = sd_bus_message_read(back, "h", &fd)) >= 0) fd = fcntl(fd, F_DUPFD_CLOEXEC, 3);
    sd_bus_message_unref(back);
    pthread_mutex_unlock(&bus_lock);
    if (fd >= 0 && pw_up(fd) == 0) {
      pthread_mutex_lock(&lock); memcpy(mon, a.m, sizeof mon); nmon = a.n; pthread_mutex_unlock(&lock);
      set_state(READY);
      while (!quit && *session && turn(-1) >= 0) {}
      pthread_mutex_lock(&lock); nmon = 0; pthread_mutex_unlock(&lock);
    }
    pw_down();
  }
  pthread_mutex_lock(&bus_lock);
  if (*session) sd_bus_call_method(bus, DEST, session, "org.freedesktop.portal.Session", "Close", NULL, NULL, "");
  sd_bus_slot_unref(slot); session[0] = 0;
  pthread_mutex_unlock(&bus_lock);
  set_state(OFF);
}
static void *work(void *arg) {
  share();
  while (!quit) { if (atomic_exchange(&ask_again, 0)) { set_state(ASKING); share(); } else if (turn(-1) < 0) break; }
  return NULL;
}

/* ---- open, sessions ---- */
int32_t bv_portal_host_open(void) {
  uint32_t v = 0;
  if (!bv_dl_systemd() || !bv_dl_pipewire()) return bv_set_error(BV_E_UNSUPPORTED, "this desktop needs PipeWire to share its screen");
  if (sd_bus_open_user(&bus) < 0) return bv_set_error(BV_E_UNSUPPORTED, "no session bus");
  if (sd_bus_get_property_trivial(bus, DEST, PATH, REMOTE, "version", NULL, 'u', &v) < 0) {
    sd_bus_flush_close_unref(bus); bus = NULL;
    return bv_set_error(BV_E_UNSUPPORTED, "this desktop's portal can't share the screen with input");
  }
  wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK); quit = 0; state = ASKING;
  if (pthread_create(&worker, NULL, work, NULL)) return bv_set_error(BV_E_FAIL, "no thread");
  open_ = 1;
  return 0;
}
void bv_portal_host_close(void) {
  if (!open_) return;
  for (int i = 0; i < MAX_STREAM; i++) { pthread_mutex_lock(&lock); uint64_t id = streams[i] ? streams[i]->id : 0; pthread_mutex_unlock(&lock); if (id) bv_portal_host_stream_stop(id); }
  quit = 1; poke(); pthread_join(worker, NULL);
  if (loop) { pw_thread_loop_stop(loop); pw_thread_loop_destroy(loop); loop = NULL; }
  sd_bus_flush_close_unref(bus); bus = NULL; close(wake); wake = -1; open_ = 0;
}
int32_t bv_portal_host_sessions(uint8_t *buf, size_t cap) {
  char s[4096]; int k;
  pthread_mutex_lock(&lock);
  k = snprintf(s, sizeof s, "{\"backend\":\"wayland\",\"state\":\"%s\",\"input\":%s,\"monitors\":[", state == READY ? "active" : "asleep", state == READY && allowed != 3 ? "false" : "true");
  for (int i = 0; i < nmon; i++)
    k += snprintf(s + k, sizeof s - (size_t)k, "%s{\"id\":%d,\"name\":\"Screen %d\",\"x\":%d,\"y\":%d,\"width\":%d,\"height\":%d,\"scale\":1,\"transform\":0,\"refresh\":60,\"primary\":%s}",
                  i ? "," : "", i + 1, i + 1, mon[i].x, mon[i].y, mon[i].w, mon[i].h, i ? "false" : "true");
  k += snprintf(s + k, sizeof s - (size_t)k, "],\"workspaces\":[]}");
  pthread_mutex_unlock(&lock);
  return bv_put(buf, cap, s, (size_t)k);
}
static struct timespec after(uint32_t ms) {
  struct timespec t; clock_gettime(CLOCK_REALTIME, &t); uint64_t ns = (uint64_t)t.tv_nsec + ms * 1000000ull;
  t.tv_sec += (time_t)(ns / 1000000000); t.tv_nsec = (long)(ns % 1000000000);
  return t;
}
int32_t bv_portal_host_sessions_wait(uint32_t ms) {
  static uint64_t seen; struct timespec t = after(ms); int r = 0;
  pthread_mutex_lock(&lock);
  while (seen == version && !r) r = pthread_cond_timedwait(&changed, &lock, &t);
  r = seen != version; seen = version;
  pthread_mutex_unlock(&lock);
  return r;
}

/* ---- PipeWire stream events, on its thread with the loop locked ---- */
static void give_back(stream *s, struct pw_buffer **b) { if (*b && s->pw) pw_stream_queue_buffer(s->pw, *b); *b = NULL; }
static void take_cursor(stream *s, struct spa_buffer *b) {
  struct spa_meta_cursor *c = spa_buffer_find_meta_data(b, SPA_META_Cursor, sizeof *c);
  if (!c) return;
  pthread_mutex_lock(&s->cur);
  int seen = spa_meta_cursor_is_valid(c), was = s->seen, x = s->cx, y = s->cy; uint64_t img = s->serial;
  if ((s->seen = seen)) {
    s->cx = c->position.x; s->cy = c->position.y;
    struct spa_meta_bitmap *p = c->bitmap_offset ? SPA_PTROFF(c, c->bitmap_offset, struct spa_meta_bitmap) : NULL;
    if (p && p->size.width && p->size.height && p->size.width <= 512 && p->size.height <= 512 && p->stride >= (int32_t)p->size.width * 4 && p->offset) {
      size_t len = (size_t)p->size.width * p->size.height * 4; uint8_t *n = malloc(len); const uint8_t *src = SPA_PTROFF(p, p->offset, uint8_t);
      int swap = p->format == SPA_VIDEO_FORMAT_RGBA || p->format == SPA_VIDEO_FORMAT_RGBx;
      if (n) {
        for (uint32_t i = 0; i < p->size.height; i++) memcpy(n + (size_t)i * p->size.width * 4, src + (size_t)i * (size_t)p->stride, (size_t)p->size.width * 4);
        for (size_t i = 0; swap && i < len; i += 4) { uint8_t k = n[i]; n[i] = n[i + 2]; n[i + 2] = k; }
        if (len != s->img_len || memcmp(n, s->img, len) || (int)s->hx != c->hotspot.x || (int)s->hy != c->hotspot.y) {
          free(s->img); s->img = n; s->img_len = len; s->cw = p->size.width; s->ch = p->size.height; s->hx = (uint32_t)c->hotspot.x; s->hy = (uint32_t)c->hotspot.y; s->serial++;
        } else free(n);
      }
    }
  }
  if (seen != was || x != s->cx || y != s->cy || img != s->serial) { s->change++; pthread_cond_broadcast(&s->moved); }
  pthread_mutex_unlock(&s->cur);
}
static void on_process(void *user) {
  stream *s = user; struct pw_buffer *b;
  while ((b = pw_stream_dequeue_buffer(s->pw))) {
    struct spa_data *d = &b->buffer->datas[0];
    take_cursor(s, b->buffer);
    /* A buffer without a picture only brings a cursor move. */
    if (!s->w || d->chunk->flags & SPA_CHUNK_FLAG_CORRUPTED || (d->type != SPA_DATA_DmaBuf && !d->chunk->size)) { pw_stream_queue_buffer(s->pw, b); continue; }
    give_back(s, &s->fresh); s->fresh = b; s->fresh_ns = bv_now();
  }
  if (s->fresh) pw_thread_loop_signal(loop, false);
}
static void on_remove(void *user, struct pw_buffer *b) {
  stream *s = user;
  if (b == s->fresh) s->fresh = NULL;
  if (b == s->taken) { while (s->busy) usleep(200); s->taken = NULL; } /* the encoder is reading it */
}
static void on_state(void *user, enum pw_stream_state old, enum pw_stream_state now, const char *error) {
  stream *s = user;
  if (now == PW_STREAM_STATE_ERROR || (now == PW_STREAM_STATE_UNCONNECTED && old != now)) { s->lost = 1; pw_thread_loop_signal(loop, false); }
}
static void on_param(void *user, uint32_t id, const struct spa_pod *p) {
  stream *s = user; struct spa_video_info_raw f = { 0 }; uint8_t mem[1024]; struct spa_pod_builder b = SPA_POD_BUILDER_INIT(mem, sizeof mem);
  if (id != SPA_PARAM_Format || !p || spa_format_video_raw_parse(p, &f) < 0) return;
  int gpu = spa_pod_find_prop(p, NULL, SPA_FORMAT_VIDEO_modifier) != NULL;
  s->w = (int)f.size.width; s->h = (int)f.size.height; s->modifier = gpu ? f.modifier : DRM_FORMAT_MOD_INVALID;
  s->fourcc = f.format == SPA_VIDEO_FORMAT_BGRA ? DRM_FORMAT_ARGB8888 : DRM_FORMAT_XRGB8888;
  int types = gpu ? 1 << SPA_DATA_DmaBuf : 1 << SPA_DATA_MemFd | 1 << SPA_DATA_MemPtr;
#define CURSOR(n) (int)(sizeof(struct spa_meta_cursor) + sizeof(struct spa_meta_bitmap) + (n) * (n) * 4)
  const struct spa_pod *out[2] = {
    spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers, SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(4, 3, 8), SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int(types)),
    spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Cursor), SPA_PARAM_META_size, SPA_POD_CHOICE_RANGE_Int(CURSOR(64), CURSOR(1), CURSOR(512))) };
  pw_stream_update_params(s->pw, out, 2);
}
static const struct pw_stream_events events = { PW_VERSION_STREAM_EVENTS, .state_changed = on_state, .param_changed = on_param, .remove_buffer = on_remove, .process = on_process };

static const struct spa_pod *format(struct spa_pod_builder *b, int gpu, uint32_t fps) {
  struct spa_pod_frame f;
  spa_pod_builder_push_object(b, &f, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
  spa_pod_builder_add(b, SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video), SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
                      SPA_FORMAT_VIDEO_format, SPA_POD_CHOICE_ENUM_Id(3, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRA), 0);
  if (gpu) { /* a plain layout, which every GPU's video engine can read */
    spa_pod_builder_prop(b, SPA_FORMAT_VIDEO_modifier, SPA_POD_PROP_FLAG_MANDATORY);
    spa_pod_builder_long(b, DRM_FORMAT_MOD_LINEAR);
  }
  spa_pod_builder_add(b, SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&SPA_RECTANGLE(1920, 1080), &SPA_RECTANGLE(1, 1), &SPA_RECTANGLE(16384, 16384)),
                      SPA_FORMAT_VIDEO_framerate, SPA_POD_Fraction(&SPA_FRACTION(0, 1)),
                      SPA_FORMAT_VIDEO_maxFramerate, SPA_POD_CHOICE_RANGE_Fraction(&SPA_FRACTION(fps, 1), &SPA_FRACTION(1, 1), &SPA_FRACTION(fps, 1)), 0);
  return spa_pod_builder_pop(b, &f);
}
/* Loop locked. */
static int plug_in(stream *s) {
  uint8_t mem[2048]; struct spa_pod_builder b = SPA_POD_BUILDER_INIT(mem, sizeof mem); const struct spa_pod *p[2]; int n = 0;
  if (s->pw) pw_stream_destroy(s->pw);
  s->fresh = s->taken = NULL; s->w = s->h = 0; s->lost = 0;
  if (!core || !(s->pw = pw_stream_new(core, "BloodVNC", pw_properties_new(PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY, "Capture", PW_KEY_MEDIA_ROLE, "Screen", NULL)))) return -1;
  pw_stream_add_listener(s->pw, &s->hook, &events, s);
  if (s->hw && !s->no_gpu) p[n++] = format(&b, 1, s->fps);
  p[n++] = format(&b, 0, s->fps);
  return pw_stream_connect(s->pw, PW_DIRECTION_INPUT, s->m.node, PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS, p, (uint32_t)n);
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
  if (loop) pw_thread_loop_lock(loop); /* always before `lock`: pw_down takes both */
  pthread_mutex_lock(&lock);
  int gone = --s->refs == 0;
  if (gone) for (int i = 0; i < MAX_STREAM; i++) if (streams[i] == s) streams[i] = NULL;
  pthread_mutex_unlock(&lock);
  if (gone && s->pw) pw_stream_destroy(s->pw);
  if (loop) pw_thread_loop_unlock(loop);
  if (!gone) return;
  bvc_enc_close(s->enc); free(s->img); pthread_mutex_destroy(&s->cap); pthread_mutex_destroy(&s->cur); pthread_cond_destroy(&s->moved); free(s);
}
static int open_encoder(stream *s, int W, int H) {
  char err[200] = ""; int w = W & ~1, h = H & ~1;
  double kx = s->cfg.width ? (double)s->cfg.width / W : 1, ky = s->cfg.height ? (double)s->cfg.height / H : 1, k = kx < ky ? kx : ky;
  if (k < 1) { w = (int)(W * k + 0.5) & ~1; h = (int)(H * k + 0.5) & ~1; }
  bvc_enc_config c = { .width = w < 16 ? 16 : w, .height = h < 16 ? 16 : h, .fps = (int)s->fps, .kbps = (int)s->kbps };
  static const struct { uint32_t bit; int codec, backend; } order[] = {
    { BV_CODEC_HEVC, BVC_HEVC, BVC_VAAPI }, { BV_CODEC_HEVC, BVC_HEVC, BVC_NVENC }, { BV_CODEC_H264, BVC_H264, BVC_AUTO } };
  bvc_enc_close(s->enc); s->enc = NULL;
  for (int i = 0; i < 3 && !s->enc; i++) if (s->cfg.codecs & order[i].bit) {
    c.codec = order[i].codec; c.backend = order[i].backend; s->codec = (int)order[i].bit; s->enc = bvc_enc_open(&c, err, sizeof err);
  }
  if (!s->enc) return bv_set_error(BV_E_UNSUPPORTED, "no encoder for this client: %s", err);
  s->hw = strstr(bvc_enc_name(s->enc), "vaapi") != NULL; s->enc_w = W; s->enc_h = H; s->cur_kbps = s->kbps; s->has_pend = 0;
  s->pend.width = (uint32_t)c.width; s->pend.height = (uint32_t)c.height;
  return 0;
}
int32_t bv_portal_host_stream_start(const bv_stream_config *cfg, uint64_t *out) {
  if (cfg->target_kind != BV_TARGET_DESKTOP && cfg->target_kind != BV_TARGET_MONITOR) return bv_set_error(BV_E_UNSUPPORTED, "this desktop shares monitors only");
  monitor m = { 0 }; int i = 0, at = cfg->target_kind == BV_TARGET_MONITOR ? (int)cfg->target_id - 1 : 0;
  pthread_mutex_lock(&lock);
  int st = state; if (st == READY && at >= 0 && at < nmon) m = mon[at];
  pthread_mutex_unlock(&lock);
  if (st != READY) {
    if (st == OFF && bv_now() - asked_at > 30000000000ull) { ask_again = 1; poke(); }
    return bv_set_error(BV_E_PERMISSION, "waiting for someone to allow screen sharing on that computer");
  }
  if (!m.node) return bv_set_error(BV_E_GONE, "that monitor is gone");
  stream *s = calloc(1, sizeof *s); if (!s) return BV_E_FAIL;
  s->cfg = *cfg; s->m = m; s->refs = 1; s->next_id = 1; s->kbps = cfg->bitrate_kbps; s->fps = cfg->max_fps ? cfg->max_fps : 60;
  pthread_mutex_init(&s->cap, NULL); pthread_mutex_init(&s->cur, NULL); pthread_cond_init(&s->moved, NULL);
  int32_t r = open_encoder(s, m.w > 0 ? m.w : 1920, m.h > 0 ? m.h : 1080);
  if (r == 0) {
    pw_thread_loop_lock(loop);
    if (plug_in(s) < 0) r = bv_set_error(BV_E_FAIL, "PipeWire refused the stream");
    pthread_mutex_lock(&lock);
    while (i < MAX_STREAM && streams[i]) i++;
    if (r == 0 && i < MAX_STREAM) { s->id = next_stream++; streams[i] = s; *out = s->id; }
    pthread_mutex_unlock(&lock);
    pw_thread_loop_unlock(loop);
    if (i == MAX_STREAM) r = bv_set_error(BV_E_FAIL, "too many streams");
  }
  if (r < 0) release(s);
  return r;
}
static int encode(stream *s, struct pw_buffer *b, int w, int h, uint32_t fourcc, uint64_t modifier, int key, uint64_t t0) {
  struct spa_buffer *q = b->buffer; int64_t pts = (int64_t)(t0 / 1000);
  if (q->datas[0].type == SPA_DATA_DmaBuf) {
    bvc_dmabuf d = { .width = w, .height = h, .fourcc = fourcc, .modifier = modifier, .planes = q->n_datas > 4 ? 4 : (int)q->n_datas };
    for (int i = 0; i < d.planes; i++) { d.fd[i] = (int)q->datas[i].fd; d.offset[i] = q->datas[i].chunk->offset; d.stride[i] = (uint32_t)q->datas[i].chunk->stride; }
    return bvc_enc_dmabuf(s->enc, &d, pts, key, &s->pkt);
  }
  struct spa_data *d = &q->datas[0]; int stride = d->chunk->stride ? d->chunk->stride : w * 4;
  if (!d->data || stride < w * 4 || d->chunk->offset + (uint64_t)stride * (uint64_t)h > d->maxsize) return -1;
  return bvc_enc_pixels(s->enc, SPA_PTROFF(d->data, d->chunk->offset, uint8_t), stride, w, h, NULL, 0, pts, key, &s->pkt);
}
/* Waits for the newest picture and encodes it. 1 when there is one, 0 on timeout. */
static int32_t fill(stream *s, uint64_t end) {
  for (int bad = 0;;) {
    uint64_t now = bv_now(), due = s->last_ns + 900000000ull / s->fps; struct timespec t;
    if (now < due && !s->want_key) { if (due >= end) { if (end > now) usleep((useconds_t)((end - now) / 1000)); return 0; } usleep((useconds_t)((due - now) / 1000 + 1)); }
    if (s->kbps != s->cur_kbps) { bvc_enc_set_rate(s->enc, (int)s->kbps, 0); s->cur_kbps = s->kbps; }
    pw_thread_loop_lock(loop);
    while (!s->fresh && !s->stop && !s->lost && !(s->want_key && s->next_id > 1) && (now = bv_now()) < end) {
      pw_thread_loop_get_time(loop, &t, (int64_t)(end - now)); pw_thread_loop_timed_wait_full(loop, &t);
    }
    if (s->stop || s->lost) { pw_thread_loop_unlock(loop); return bv_set_error(BV_E_GONE, s->stop ? "the stream was stopped" : "the desktop stopped sharing"); }
    struct pw_buffer *b = s->taken = s->fresh; s->fresh = NULL; s->busy = b != NULL;
    int w = s->w, h = s->h, r = -1, key = s->want_key; uint32_t fourcc = s->fourcc; uint64_t modifier = s->modifier, at = b ? s->fresh_ns : bv_now(), t0 = bv_now();
    pw_thread_loop_unlock(loop);
    if (b) {
      if (w != s->enc_w || h != s->enc_h) { if (open_encoder(s, w, h) == 0) { s->resized = 1; r = 0; } } else r = 0;
      if (r == 0) r = encode(s, b, w, h, fourcc, modifier, key, at);
      int gpu = b->buffer->datas[0].type == SPA_DATA_DmaBuf;
      s->busy = 0;
      pw_thread_loop_lock(loop); give_back(s, &s->taken);
      if (r < 0 && gpu && !s->no_gpu) { s->no_gpu = 1; plug_in(s); } /* this GPU can't read it: ask for plain memory */
      pw_thread_loop_unlock(loop);
      if (r < 0) { if (++bad > 5) return bv_set_error(BV_E_FAIL, "encoding failed"); continue; }
    } else if (key && s->next_id > 1) { if (bvc_enc_repeat(s->enc, (int64_t)(at / 1000), 1, &s->pkt) < 0) return bv_set_error(BV_E_FAIL, "encoding failed"); }
    else return 0;
    if (key) s->want_key = 0;
    s->last_ns = t0; s->pend.id = s->next_id++; s->pend.capture_ns = at; s->pend.encode_ns = bv_now() - t0; s->pend.codec = (uint32_t)s->codec;
    s->pend.ref_id_lo = s->pkt.key ? 0 : (uint32_t)(s->pend.id - 1);
    s->pend.flags = (s->pkt.key ? BV_FRAME_KEY : 0) | (s->resized && s->pkt.key && s->pend.id > 1 ? BV_FRAME_RESIZED : 0); s->has_pend = 1;
    return 1;
  }
}
int32_t bv_portal_host_stream_next(uint64_t id, uint32_t ms, bv_frame *info, uint8_t *buf, size_t cap) {
  uint64_t end = bv_now() + ms * 1000000ull; stream *s = hold(id); if (!s) return BV_E_GONE;
  pthread_mutex_lock(&s->cap);
  int32_t r = s->has_pend ? 1 : fill(s, end);
  if (r > 0) {
    if (s->pkt.size > cap) r = BV_E_SPACE;
    else { memcpy(buf, s->pkt.data, s->pkt.size); *info = s->pend; s->has_pend = 0; s->resized = 0; r = (int32_t)s->pkt.size; }
  }
  pthread_mutex_unlock(&s->cap);
  release(s);
  return r;
}
static void nudge(void) { if (loop) { pw_thread_loop_lock(loop); pw_thread_loop_signal(loop, false); pw_thread_loop_unlock(loop); } }
int32_t bv_portal_host_stream_recover(uint64_t id, uint64_t good) { stream *s = hold(id); if (!s) return BV_E_GONE; s->want_key = 1; nudge(); release(s); return 0; }
int32_t bv_portal_host_stream_tune(uint64_t id, uint32_t kbps, uint32_t fps) {
  stream *s = hold(id); if (!s) return BV_E_GONE;
  if (kbps) s->kbps = kbps;
  if (fps) s->fps = fps;
  release(s);
  return 0;
}
int32_t bv_portal_host_stream_stop(uint64_t id) {
  stream *s = hold(id); int others = 0; if (!s) return BV_E_GONE;
  pthread_mutex_lock(&lock);
  if (!s->stop) { s->stop = 1; s->refs--; }
  for (int i = 0; i < MAX_STREAM; i++) others += streams[i] && !streams[i]->stop;
  pthread_mutex_unlock(&lock);
  nudge(); pthread_mutex_lock(&s->cur); pthread_cond_broadcast(&s->moved); pthread_mutex_unlock(&s->cur);
  if (!others) bv_portal_host_input(0, &(bv_input){ .type = BV_IN_RELEASE_ALL }, 1);
  release(s);
  return 0;
}
int32_t bv_portal_host_features(uint64_t id) { stream *s = hold(id); if (!s) return 0; release(s); return allowed == 3 ? BV_FEATURE_RELATIVE : 0; }
int32_t bv_portal_host_presence(const uint8_t *who, size_t n) { return 0; } /* the desktop shows its own sign */

int32_t bv_portal_host_cursor(uint64_t id, uint32_t ms, uint64_t known, bv_cursor *info, uint8_t *buf, size_t cap) {
  stream *s = hold(id); if (!s) return BV_E_GONE;
  struct timespec t = after(ms); int32_t r = 0;
  pthread_mutex_lock(&s->cur);
  while (s->told == s->change && (known == s->serial || !s->serial) && !s->stop && !r) r = pthread_cond_timedwait(&s->moved, &s->cur, &t);
  if (s->stop) r = bv_set_error(BV_E_GONE, "the stream was stopped");
  else if ((s->told == s->change && known == s->serial) || !s->serial) r = 0;
  else {
    int w = s->w > 1 ? s->w : 2, h = s->h > 1 ? s->h : 2;
    *info = (bv_cursor){ .serial = s->serial, .x = (int)((int64_t)s->cx * 65535 / (w - 1)), .y = (int)((int64_t)s->cy * 65535 / (h - 1)), .visible = (uint32_t)s->seen, .width = s->cw, .height = s->ch, .hot_x = s->hx, .hot_y = s->hy };
    if (known == s->serial) r = 1;
    else if (s->img_len > cap) r = BV_E_SPACE;
    else { memcpy(buf, s->img, s->img_len); r = (int32_t)s->img_len; }
    if (r > 0) s->told = s->change;
  }
  pthread_mutex_unlock(&s->cur);
  release(s);
  return r;
}

/* ---- input, through the same permission ---- */
static uint8_t held[32], held_btn; /* bus_lock */
/* KDE's portal (seen in 6.8) turns "one step" into a single pixel and flips the vertical direction of smooth scrolling. */
static int is_kde(void) { static int k = -1; const char *d = getenv("XDG_CURRENT_DESKTOP"); if (k < 0) k = d && strstr(d, "KDE"); return k; }
/* Waits for each answer: the portal handles calls on several threads, so events sent back to back can swap places. */
static void tell(const char *method, const char *types, ...) {
  sd_bus_message *m = NULL; va_list ap;
  if (!*session || sd_bus_message_new_method_call(bus, &m, DEST, PATH, REMOTE, method) < 0) return;
  va_start(ap, types);
  if (sd_bus_message_append(m, "oa{sv}", session, 0) >= 0 && sd_bus_message_appendv(m, types, ap) >= 0) sd_bus_call(bus, m, 300000, NULL, NULL);
  va_end(ap); sd_bus_message_unref(m);
}
static void key(uint32_t code, int down) {
  uint8_t bit = (uint8_t)(1 << (code & 7));
  if (!code || code > 255 || !!(held[code >> 3] & bit) == down) return;
  held[code >> 3] ^= bit; tell("NotifyKeyboardKeycode", "iu", (int)code, (uint32_t)down);
}
static void button(uint32_t b, int down) {
  static const int code[] = { 0, 0x110, 0x112, 0x111, 0x113, 0x114 }; uint8_t bit = (uint8_t)(1 << b);
  if (b < 1 || b > 5 || !!(held_btn & bit) == down) return;
  held_btn ^= bit; tell("NotifyPointerButton", "iu", code[b], (uint32_t)down);
}
static void point(const bv_input *e, const monitor *m) {
  double x = e->x < 0 ? 0 : e->x > 65535 ? 65535 : e->x, y = e->y < 0 ? 0 : e->y > 65535 ? 65535 : e->y;
  if (m) tell("NotifyPointerMotionAbsolute", "udd", m->node, x / 65535 * (m->w - 1), y / 65535 * (m->h - 1));
}
int32_t bv_portal_host_input(uint64_t id, const bv_input *ev, size_t n) {
  monitor m; int have = 0;
  if (id) { stream *s = hold(id); if (!s) return BV_E_GONE; m = s->m; if (m.w <= 0) { m.w = s->w; m.h = s->h; } have = 1; release(s); }
  if (!bus) return BV_E_GONE;
  if (allowed != 3) return bv_set_error(BV_E_PERMISSION, "mouse and keyboard weren't allowed on that computer");
  pthread_mutex_lock(&bus_lock);
  for (size_t i = 0; i < n; i++) {
    const bv_input *e = &ev[i];
    switch (e->type) {
    case BV_IN_MOVE: point(e, have ? &m : NULL); break;
    case BV_IN_REL_MOVE: tell("NotifyPointerMotion", "dd", e->x / 65536.0, e->y / 65536.0); break;
    case BV_IN_BUTTON: if (!(e->flags & BV_IN_NO_POS)) point(e, have ? &m : NULL); button(e->code, e->value != 0); break;
    case BV_IN_SCROLL:
      if (is_kde()) tell("NotifyPointerAxis", "dd", e->x / 8.0, -e->y / 8.0);
      else if (e->x % 120 == 0 && e->y % 120 == 0) { if (e->y) tell("NotifyPointerAxisDiscrete", "ui", 0u, e->y / 120); if (e->x) tell("NotifyPointerAxisDiscrete", "ui", 1u, e->x / 120); }
      else tell("NotifyPointerAxis", "dd", e->x / 12.0, e->y / 12.0);
      break;
    case BV_IN_KEY: if (e->value != 2) key(bv_hid_to_evdev(e->code), e->value != 0); break;
    case BV_IN_TEXT: {
      int sym = e->code == '\n' || e->code == '\r' ? 0xff0d : e->code == '\t' ? 0xff09 : e->code < 0x100 ? (int)e->code : (int)(0x01000000 | e->code);
      tell("NotifyKeyboardKeysym", "iu", sym, 1u); tell("NotifyKeyboardKeysym", "iu", sym, 0u); break;
    }
    case BV_IN_RELEASE_ALL: for (uint32_t k = 1; k < 256; k++) key(k, 0); for (uint32_t b = 1; b <= 5; b++) button(b, 0); break;
    default: break;
    }
  }
  pthread_mutex_unlock(&bus_lock);
  poke(); /* signals may have arrived with the answers */
  return 0;
}
