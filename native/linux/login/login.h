/* The login screen, before anyone has signed in.
 *
 * Two processes. The keeper runs as root and never touches the network: it reads which screen buffer is being
 * shown and hands it over. The host that talks to the network runs as the owner, with no privileges, and
 * gets three open files: this socket, a virtual keyboard and a virtual pointer. */
#ifndef BV_LOGIN_H
#define BV_LOGIN_H
#include "bv_linux.h"

#define LOGIN_MAX_MON 8
enum { LOGIN_SOCK = 3, LOGIN_KEYS = 4, LOGIN_POINTER = 5 }; /* file numbers in the host */
enum { LOGIN_LIST = 1, LOGIN_FRAME = 2 };
typedef struct { uint32_t op, id; } login_ask;
/* x, y: the monitor's corner inside the buffer (X11 draws all monitors into one). */
typedef struct { uint32_t id; int32_t x, y, w, h, mhz; char name[32]; } login_monitor;
typedef struct { int32_t count; login_monitor m[LOGIN_MAX_MON]; } login_list;
typedef struct {
  int32_t planes; /* 0: nothing on that monitor now. One file per plane comes along. */
  uint32_t fb, fourcc, width, height, offset[4], stride[4]; uint64_t modifier;
  login_monitor m;
} login_frame;

int bv_keeper_main(int argc, char **argv);
/* Keeper side: answers one request on `sock`. -1 when the host is gone. */
int login_answer(int sock);
#endif
