/* Checks xserver.c against a stand-in desktop. It makes and deletes X sockets, so it only runs in an empty /tmp of its own:
 *   clang -D_GNU_SOURCE -Inative/include -Inative/linux native/linux/xserver_test.c -lpthread -o build/xserver_test
 *   unshare -rnm sh -c 'mkdir -p build/t; cp build/xserver_test build/t; mount -t tmpfs tmpfs /tmp; build/t/xserver_test' */
#include "xserver.c"
#include <sys/wait.h>

static int bad;
#define CHECK(what, ok) do { int ok_ = (ok); printf("%s  %s\n", ok_ ? "ok  " : "FAIL", what); fflush(stdout); bad += !ok_; } while (0)
static int serve(const char *p) {
  struct sockaddr_un a = { .sun_family = AF_UNIX }; snprintf(a.sun_path, sizeof a.sun_path, "%s", p);
  int fd = socket(AF_UNIX, SOCK_STREAM, 0); if (bind(fd, (struct sockaddr *)&a, sizeof a) || listen(fd, 64)) { perror(p); exit(2); }
  return fd;
}
static void lock_of(int pid) { unlink("/tmp/.X1-lock"); int fd = open("/tmp/.X1-lock", O_WRONLY | O_CREAT, 0444); dprintf(fd, "%10d\n", pid); close(fd); }
static int lock_pid(void) { char b[12] = ""; int fd = open("/tmp/.X1-lock", O_RDONLY); if (fd < 0) return -1; int n = read(fd, b, 11); close(fd); return n == 11 ? atoi(b) : 0; }
/* Another process that listens on X1, like a second X server. */
static int other(void) {
  int p[2]; char c; if (pipe(p)) exit(2);
  int pid = fork(); if (!pid) { serve(DIR_X "/X1"); if (write(p[1], "x", 1)) { } for (;;) pause(); }
  if (read(p[0], &c, 1)) { } return pid;
}
static void end(int pid) { kill(pid, SIGKILL); waitpid(pid, NULL, 0); }
static state twice(void) { int w = 0; good.n = -1; look(&w); return look(&w); }

int main(void) {
  struct stat a, b;
  if (access(DIR_X, F_OK) == 0 || access("/tmp/.X0-lock", F_OK) == 0 || access("/tmp/.X1-lock", F_OK) == 0) { fprintf(stderr, "This /tmp belongs to a real desktop. Not running.\n"); return 2; }
  mkdir(DIR_X, 01777); mkdir("/tmp/rt", 0700); setenv("XDG_RUNTIME_DIR", "/tmp/rt", 1); setenv("WAYLAND_DISPLAY", "wayland-1", 1);
  int me = getpid(), w = 0;
  CHECK("no compositor yet: nothing is claimed", look(&w) == ST_UNKNOWN);
  serve("/tmp/rt/wayland-1");
  CHECK("compositor up, X not yet: lost, nothing made", twice() == ST_LOST && access(DIR_X "/X1", F_OK));
  int spare = serve(DIR_X "/X1_"), real = serve(DIR_X "/X1"); lock_of(me);
  stat(DIR_X "/X1", &a); CHECK("healthy: ok", twice() == ST_OK); stat(DIR_X "/X1", &b); CHECK("healthy: socket untouched", a.st_ino == b.st_ino);

  unlink(DIR_X "/X1"); w = 0; good.n = -1; look(&w); CHECK("deleted: not touched on the first look", access(DIR_X "/X1", F_OK) != 0);
  CHECK("deleted: put back on the second", look(&w) == ST_OK && listener(DIR_X "/X1") == me);
  CHECK("put back as a socket, not a symbolic link", lstat(DIR_X "/X1", &a) == 0 && S_ISSOCK(a.st_mode));

  unlink(DIR_X "/X1"); if (symlink("X1_", DIR_X "/X1")) return 2;
  CHECK("symbolic link: replaced by a socket", twice() == ST_OK && lstat(DIR_X "/X1", &a) == 0 && S_ISSOCK(a.st_mode) && listener(DIR_X "/X1") == me);

  unlink("/tmp/.X1-lock"); CHECK("lock gone: put back in the compositor's name", twice() == ST_OK && lock_pid() == me);
  int p = fork(); if (!p) _exit(0); waitpid(p, NULL, 0); lock_of(p);
  CHECK("lock of a dead process: replaced", twice() == ST_OK && lock_pid() == me);
  lock_of(1); CHECK("lock of a live process: left alone", twice() == ST_OK && lock_pid() == 1); lock_of(me);

  unlink("/tmp/.X1-lock"); if (mkfifo("/tmp/.X1-lock", 0666)) return 2;
  alarm(20); CHECK("a pipe as the lock: doesn't hang, left alone", twice() == ST_OK && lstat("/tmp/.X1-lock", &a) == 0 && S_ISFIFO(a.st_mode));
  bv_x_open(0); usleep(300000); bv_x_close(); alarm(0); CHECK("a pipe as the lock: closing doesn't hang", 1); lock_of(me);

  /* Somebody came up between the look and the swap. */
  unlink(DIR_X "/X1"); p = other(); stat(DIR_X "/X1", &a); if (link(DIR_X "/X1_", DIR_X "/t")) return 2;
  CHECK("server came up meanwhile: swap refused", !swap_socket(DIR_X "/t", DIR_X "/X1", me)); stat(DIR_X "/X1", &b);
  CHECK("server came up meanwhile: has its socket back", a.st_ino == b.st_ino && listener(DIR_X "/X1") == p); unlink(DIR_X "/t"); end(p);
  lock_of(1); if (!(p = open("/tmp/t", O_WRONLY | O_CREAT, 0444))) return 2; dprintf(p, "%10d\n", me); close(p);
  CHECK("lock came up meanwhile: swap refused, lock back", !swap_lock("/tmp/t", "/tmp/.X1-lock") && lock_pid() == 1); unlink("/tmp/t"); lock_of(me);

  had = 0; CHECK("had a server: known from its lock", had_server(me)); had = 0; lock_of(1); CHECK("another's lock: not taken for its own", !had_server(me));
  twice(); CHECK("had a server: remembered once seen", had_server(me)); lock_of(me);

  mkdir("/tmp/e", 0700); mkdir("/tmp/b", 0700); close(open("/tmp/b/Xwayland", O_WRONLY | O_CREAT, 0755));
  setenv("PATH", "/tmp/e::/tmp/none", 1); CHECK("Xwayland not installed: known", !installed());
  setenv("PATH", "/tmp/e:/tmp/b", 1); CHECK("Xwayland installed: found", installed());

  unlink(DIR_X "/X1"); p = other(); stat(DIR_X "/X1", &a);
  CHECK("taken by a live server: said so", twice() == ST_TAKEN); stat(DIR_X "/X1", &b); CHECK("taken: their socket is left alone", a.st_ino == b.st_ino);
  end(p); CHECK("they died and left a dead socket: put back", listener(DIR_X "/X1") == X_DEAD && twice() == ST_OK && listener(DIR_X "/X1") == me);

  bv_x_open(0); usleep(300000); unlink(DIR_X "/X1"); sleep(5); CHECK("deleted while sharing: back within 5 s", listener(DIR_X "/X1") == me); bv_x_close();

  unlink(DIR_X "/X1"); unlink(DIR_X "/X1_"); CHECK("both names gone: lost", twice() == ST_LOST);
  close(spare); close(real);
  DIR *d = opendir(DIR_X); struct dirent *e; int left = 0; while ((e = readdir(d))) left += strstr(e->d_name, "bvnc") != NULL; closedir(d);
  CHECK("no leftover files", !left);
  printf(bad ? "%d failed\n" : "all passed\n", bad); return bad != 0;
}
