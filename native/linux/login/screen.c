/* Keeper side of the login screen: which buffer is each monitor showing? Needs root (CAP_SYS_ADMIN). */
#include "login.h"
#include <drm_fourcc.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#define CARDS 8
static int card[CARDS] = { -1, -1, -1, -1, -1, -1, -1, -1 };

static int open_card(int i) {
  char p[32]; snprintf(p, sizeof p, "/dev/dri/card%d", i);
  if (card[i] >= 0) return card[i];
  if ((card[i] = open(p, O_RDWR | O_CLOEXEC)) < 0) return -1;
  drmDropMaster(card[i]); /* the first one to open a card owns it: leave that to the login screen */
  return card[i];
}
static void list(login_list *l) {
  static const char *const kind[] = { "Unknown", "VGA", "DVI-I", "DVI-D", "DVI-A", "Composite", "SVIDEO", "LVDS", "Component", "DIN", "DP",
                                      "HDMI-A", "HDMI-B", "TV", "eDP", "Virtual", "DSI", "DPI", "Writeback", "SPI", "USB" };
  memset(l, 0, sizeof *l);
  for (int i = 0; i < CARDS; i++) {
    int fd = open_card(i); drmModeResPtr r = fd >= 0 ? drmModeGetResources(fd) : NULL;
    for (int k = 0; r && k < r->count_connectors && l->count < LOGIN_MAX_MON; k++) {
      drmModeConnectorPtr c = drmModeGetConnectorCurrent(fd, r->connectors[k]);
      drmModeEncoderPtr e = c && c->encoder_id ? drmModeGetEncoder(fd, c->encoder_id) : NULL;
      drmModeCrtcPtr t = e && e->crtc_id ? drmModeGetCrtc(fd, e->crtc_id) : NULL;
      if (t && t->mode_valid && t->buffer_id) {
        login_monitor *m = &l->m[l->count++];
        *m = (login_monitor){ .id = (uint32_t)i << 24 | t->crtc_id, .x = (int)t->x, .y = (int)t->y, .w = t->mode.hdisplay, .h = t->mode.vdisplay, .mhz = 60000 };
        if (t->mode.htotal && t->mode.vtotal) m->mhz = (int)((int64_t)t->mode.clock * 1000000 / ((int64_t)t->mode.htotal * t->mode.vtotal));
        snprintf(m->name, sizeof m->name, "%s-%u", kind[c->connector_type < 21 ? c->connector_type : 0], c->connector_type_id);
      }
      if (t) drmModeFreeCrtc(t);
      if (e) drmModeFreeEncoder(e);
      if (c) drmModeFreeConnector(c);
    }
    if (r) drmModeFreeResources(r);
  }
}
static void frame(uint32_t id, login_frame *f, int *fds) {
  uint32_t i = id >> 24; memset(f, 0, sizeof *f);
  int fd = i < CARDS ? open_card((int)i) : -1;
  drmModeCrtcPtr t = fd >= 0 ? drmModeGetCrtc(fd, id & 0xffffff) : NULL;
  drmModeFB2Ptr b = t && t->mode_valid && t->buffer_id ? drmModeGetFB2(fd, t->buffer_id) : NULL;
  if (b && b->handles[0]) {
    *f = (login_frame){ .fb = b->fb_id, .fourcc = b->pixel_format, .width = b->width, .height = b->height,
                        .modifier = b->flags & DRM_MODE_FB_MODIFIERS ? b->modifier : DRM_FORMAT_MOD_INVALID,
                        .m = { .id = id, .x = (int)t->x, .y = (int)t->y, .w = t->mode.hdisplay, .h = t->mode.vdisplay } };
    for (int p = 0; p < 4 && b->handles[p] && drmPrimeHandleToFD(fd, b->handles[p], DRM_CLOEXEC, &fds[p]) == 0; p++) {
      f->offset[p] = b->offsets[p]; f->stride[p] = b->pitches[p]; f->planes++;
    }
  }
  for (int p = 0; b && p < 4; p++) {
    int seen = !b->handles[p];
    for (int q = 0; q < p; q++) seen |= b->handles[q] == b->handles[p];
    if (!seen) drmCloseBufferHandle(fd, b->handles[p]);
  }
  if (b) drmModeFreeFB2(b);
  if (t) drmModeFreeCrtc(t);
}

int login_answer(int sock) {
  login_ask a; ssize_t n = recv(sock, &a, sizeof a, MSG_DONTWAIT);
  if (n != sizeof a) return -1;
  if (!bv_dl_drm()) return -1;
  if (a.op == LOGIN_LIST) { login_list l; list(&l); return send(sock, &l, sizeof l, MSG_NOSIGNAL) < 0 ? -1 : 0; }
  if (a.op != LOGIN_FRAME) return -1;
  login_frame f; int fds[4];
  frame(a.id, &f, fds);
  char room[CMSG_SPACE(sizeof fds)] = { 0 };
  struct msghdr m = { .msg_iov = &(struct iovec){ &f, sizeof f }, .msg_iovlen = 1 };
  if (f.planes) {
    size_t len = sizeof(int) * (size_t)f.planes;
    m.msg_control = room; m.msg_controllen = CMSG_SPACE(len);
    struct cmsghdr *c = CMSG_FIRSTHDR(&m); c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = CMSG_LEN(len);
    memcpy(CMSG_DATA(c), fds, len);
  }
  n = sendmsg(sock, &m, MSG_NOSIGNAL);
  for (int p = 0; p < f.planes; p++) close(fds[p]);
  return n < 0 ? -1 : 0;
}
