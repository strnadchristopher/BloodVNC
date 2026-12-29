/* Keeps X11 programs able to open on a shared Wayland desktop, for as long as the host is open.
 *
 * They find the desktop's X server through /tmp/.X11-unix/X<n>. A second X server or a nested compositor that sees no
 * lock file in /tmp/.X<n>-lock takes the same number, replaces that socket, and deletes it when it ends. The desktop's
 * own server keeps running, but nothing new can reach it: "Unable to open a connection to X".
 *
 * Most compositors also listen on X<n>_, so the name can be given back with a hard link. A symbolic link would work too,
 * but systemd's daily clean-up of /tmp removes those. The compositor unlinks either kind when it next starts.
 * Only sockets the running compositor itself listens on are used, and nothing another live server owns is touched. */
#include "bv_linux.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define DIR_X "/tmp/.X11-unix"
#define TICK_MS 2000
enum { X_NONE = -1, X_DEAD = -2 }; /* nothing there, or nobody listens on it any more */

/* The process listening on a socket, or X_NONE, X_DEAD. 0 when it can't be told. */
static int listener(const char *path) {
  struct sockaddr_un a = { .sun_family = AF_UNIX }; struct ucred c; socklen_t n = sizeof c;
  if (snprintf(a.sun_path, sizeof a.sun_path, "%s", path) >= (int)sizeof a.sun_path) return 0;
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0), r = 0; if (fd < 0) return 0;
  if (connect(fd, (struct sockaddr *)&a, sizeof a) < 0) r = errno == ENOENT ? X_NONE : errno == ECONNREFUSED ? X_DEAD : 0;
  else if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &c, &n) == 0) r = c.pid;
  close(fd); return r;
}
static int compositor(void) {
  const char *w = getenv("WAYLAND_DISPLAY"), *rt = getenv("XDG_RUNTIME_DIR"); char p[200];
  if (!w || (*w != '/' && !rt)) return 0;
  snprintf(p, sizeof p, "%s%s%s", *w == '/' ? "" : rt, *w == '/' ? "" : "/", w);
  int r = listener(p); return r > 0 ? r : 0;
}
/* The display number whose spare or real socket the compositor listens on, or -1. */
static int display_of(int comp) {
  DIR *d = opendir(DIR_X); struct dirent *e; int found = -1;
  while (d && found < 0 && (e = readdir(d))) {
    int n, used = 0; char p[300]; struct stat st;
    if (sscanf(e->d_name, "X%d%n", &n, &used) != 1 || n < 0 || (e->d_name[used] && strcmp(e->d_name + used, "_"))) continue;
    snprintf(p, sizeof p, DIR_X "/%s", e->d_name);
    if (stat(p, &st) == 0 && st.st_uid == getuid() && S_ISSOCK(st.st_mode) && listener(p) == comp) found = n;
  }
  if (d) closedir(d);
  return found;
}
/* The X server the compositor started, or 0. */
static int server_of(int comp) {
  DIR *d = opendir("/proc"); struct dirent *e; int yes = 0;
  while (d && !yes && (e = readdir(d))) {
    char p[300], name[32]; int pid = atoi(e->d_name), up; FILE *f; if (pid <= 0) continue;
    snprintf(p, sizeof p, "/proc/%d/stat", pid); if (!(f = fopen(p, "re"))) continue;
    yes = fscanf(f, "%*d (%31[^)]) %*c %d", name, &up) == 2 && up == comp && !strcmp(name, "Xwayland") ? pid : 0; fclose(f);
  }
  if (d) closedir(d);
  return yes;
}
/* 1 when the lock names no running process. Never waits: anybody could have put a pipe there. */
static int lock_stale(const char *path) {
  char b[12] = ""; struct stat st; int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK); if (fd < 0) return errno == ENOENT;
  ssize_t n = read(fd, b, 11); int mine = fstat(fd, &st) == 0 && st.st_uid == getuid(); close(fd);
  int pid = n == 11 ? atoi(b) : 0;
  return mine && pid > 0 && kill(pid, 0) < 0 && errno == ESRCH;
}
/* Puts `t` in place of `path`, whose old file ends up at `t`. A server may have come up on it since it was looked at, so
 * what came out is checked, and goes back when it is in use. */
static int swap(const char *t, const char *path) { return renameat2(AT_FDCWD, t, AT_FDCWD, path, RENAME_EXCHANGE) == 0; }
static int swap_lock(const char *t, const char *path) {
  if (!swap(t, path)) return 0;
  if (lock_stale(t)) return 1;
  swap(t, path); return 0;
}
static int swap_socket(const char *t, const char *path, int comp) {
  if (!swap(t, path)) return 0;
  int was = listener(t); if (was < 0 || was == comp) return 1;
  swap(t, path); return 0;
}
static int put_lock(const char *path, int comp) {
  char t[64], b[16]; snprintf(t, sizeof t, "/tmp/.bvnc-x-%d", (int)getpid()); unlink(t);
  int fd = open(t, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0444); if (fd < 0) return 0;
  int n = snprintf(b, sizeof b, "%10d\n", comp), ok = write(fd, b, (size_t)n) == n; close(fd);
  /* link() fails if somebody made one meanwhile. Only a stale one is replaced. */
  ok = ok && (link(t, path) == 0 || (errno == EEXIST && lock_stale(path) && swap_lock(t, path)));
  unlink(t); return ok;
}
static int put_socket(const char *spare, const char *path, int comp) {
  char t[64]; snprintf(t, sizeof t, DIR_X "/.bvnc-%d", (int)getpid()); unlink(t);
  int ok = link(spare, path) == 0 || (errno == EEXIST && link(spare, t) == 0 && swap_socket(t, path, comp));
  unlink(t); return ok;
}

typedef enum { ST_UNKNOWN, ST_OK, ST_TAKEN, ST_LOST } state;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static pthread_t th; static int running, stop, hypr; static atomic_int now_state, watched, waiting;
/* What was last found right, so a healthy desktop costs a few stat calls and no connections. */
static struct { int n, server; struct stat s; } good = { .n = -1 };
static int had; /* the compositor last seen with an X display */

/* One look. *wrong counts looks in a row that found the same thing broken: a server that is just starting makes its
 * sockets one by one, so nothing is changed on the first. */
static state look(int *wrong) {
  char real[64], spare[64], lock[64]; struct stat st, sp; int comp, n;
  if (good.n >= 0) {
    snprintf(real, sizeof real, DIR_X "/X%d", good.n); snprintf(lock, sizeof lock, "/tmp/.X%d-lock", good.n);
    if (lstat(real, &st) == 0 && st.st_ino == good.s.st_ino && st.st_ctim.tv_sec == good.s.st_ctim.tv_sec && st.st_ctim.tv_nsec == good.s.st_ctim.tv_nsec &&
        !lock_stale(lock) && (!good.server || kill(good.server, 0) == 0)) return ST_OK;
    good.n = -1;
  }
  if (!(comp = compositor())) { *wrong = 0; return ST_UNKNOWN; }
  if ((n = display_of(comp)) < 0) { ++*wrong; return ST_LOST; }
  had = comp;
  snprintf(real, sizeof real, DIR_X "/X%d", n); snprintf(spare, sizeof spare, DIR_X "/X%d_", n); snprintf(lock, sizeof lock, "/tmp/.X%d-lock", n);
  int l = listener(real), have = lstat(real, &st) == 0, whole = l == comp && have && S_ISSOCK(st.st_mode);
  if (l > 0 && l != comp) { *wrong = 0; return ST_TAKEN; }
  /* Hyprland starts its server at once and keeps listening after that crashed, so programs would wait forever.
   * Others start theirs when the first program connects: there, no server yet is fine. */
  int server = hypr ? server_of(comp) : 0;
  if (hypr && !server) { ++*wrong; return ST_LOST; }
  if (whole && !lock_stale(lock)) { good.n = n; good.server = server; good.s = st; *wrong = 0; return ST_OK; }
  if (++*wrong < 2) return l == comp ? ST_OK : ST_UNKNOWN;
  if (!whole && (l == 0 || lstat(spare, &sp) < 0 || !S_ISSOCK(sp.st_mode) || listener(spare) != comp || !put_socket(spare, real, comp))) return l == comp ? ST_OK : ST_LOST;
  if (!whole) fprintf(stderr, "X11 programs couldn't reach this desktop: %s was gone. Put it back.\n", real);
  if (lock_stale(lock) && put_lock(lock, comp)) fprintf(stderr, "Put back %s, so other programs leave display :%d alone.\n", lock, n);
  *wrong = 0; return ST_OK;
}

/* 1 when this compositor had an X server before. Hyprland closes the sockets of one that crashed, leaves the lock, and
 * won't start another however often it is asked (0.57). */
static int had_server(int comp) {
  for (int n = 0; n <= 32 && had != comp; n++) {
    char p[64], b[12] = ""; snprintf(p, sizeof p, "/tmp/.X%d-lock", n);
    int fd = open(p, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK); if (fd < 0) continue;
    if (read(fd, b, 11) == 11 && atoi(b) == comp) had = comp;
    close(fd);
  }
  return had == comp;
}
/* Hyprland goes without a server when Xwayland isn't installed. Asking it again, or signing out, wouldn't change that. */
static int installed(void) {
  const char *p = getenv("PATH"); char f[4096]; if (!p) return 1;
  for (size_t n; *p; p += n + (p[n] == ':')) {
    n = strcspn(p, ":"); if (n && snprintf(f, sizeof f, "%.*s/Xwayland", (int)n, p) < (int)sizeof f && access(f, X_OK) == 0) return 1;
  }
  return 0;
}
/* 1 when Hyprland was asked to start its X server, 2 when that has to wait until nobody is viewing, 0 when its settings
 * turn X11 off, -1 when it can't be told. */
__attribute__((weak)) int bv_hypr_x_start(void) { return -1; }
__attribute__((weak)) void bv_hypr_notice(const char *text) { }
static const char *text_of(state s) {
  return s == ST_TAKEN ? "Steam and other X11 apps can't open here: another program is using this desktop's X display. BloodVNC will fix it when that program closes."
       : s == ST_LOST && waiting ? "Steam and other X11 apps can't open yet: this desktop has no X server. BloodVNC will start one when nobody is viewing."
       : s == ST_LOST ? "Steam and other X11 apps can't open here: this desktop has no working X server. Signing out and back in starts one." : NULL;
}
static void *run(void *arg) {
  int wrong = 0, lost = 0, tried = 0, off = 0, seen = 0; const char *shown = NULL;
  for (;;) {
    state s = look(&wrong); lost = s == ST_LOST ? lost + 1 : 0;
    if (s == ST_OK) { tried = off = waiting = 0; seen = 1; }
    /* Hyprland can be asked for a server if it never started one. After a crash it can't (0.57), and one that still runs
     * but can't be reached has programs open. Once: it might not be able to. */
    if (lost >= 5 && !tried && hypr) {
      int comp = compositor(), r = comp && display_of(comp) < 0 && !server_of(comp) && !had_server(comp) ? installed() ? bv_hypr_x_start() : 0 : -1; tried = r != 2; waiting = r == 2; off = r == 0;
      if (r == 1) { fprintf(stderr, "This desktop had no X server. Asked Hyprland to start one.\n"); lost = 0; }
    }
    /* It may still be starting, be turned off on purpose, or belong to a helper of a compositor other than Hyprland. */
    if (s == ST_LOST && (lost < 5 || off || (!hypr && !seen))) s = ST_UNKNOWN;
    now_state = s;
    if (text_of(s) && text_of(s) != shown) { fprintf(stderr, "%s\n", text_of(s)); if (watched && hypr) bv_hypr_notice(text_of(s)); }
    if (s != ST_UNKNOWN) shown = text_of(s);
    struct timespec t; clock_gettime(CLOCK_REALTIME, &t); t.tv_sec += TICK_MS / 1000;
    pthread_mutex_lock(&mu);
    while (!stop && pthread_cond_timedwait(&cv, &mu, &t) != ETIMEDOUT) { }
    int end = stop; pthread_mutex_unlock(&mu);
    if (end) return NULL;
  }
}
void bv_x_open(int is_hypr) {
  pthread_mutex_lock(&mu);
  if (!running && getenv("WAYLAND_DISPLAY")) { stop = 0; hypr = is_hypr; good.n = -1; running = pthread_create(&th, NULL, run, NULL) == 0; }
  pthread_mutex_unlock(&mu);
}
void bv_x_close(void) {
  pthread_mutex_lock(&mu); int was = running; running = 0; stop = 1; pthread_cond_signal(&cv); pthread_mutex_unlock(&mu);
  if (was) pthread_join(th, NULL);
}
/* Somebody connected, or everybody left. */
void bv_x_watched(int on) {
  watched = on; const char *t = text_of(now_state);
  if (on && t && hypr) bv_hypr_notice(t);
}
