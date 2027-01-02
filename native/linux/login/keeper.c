/* The optional system service. Runs as root, starts at boot, and keeps one host running for the owner:
 * on the login screen before they sign in, in their own session afterwards. When someone else is signed in
 * at the screen, nothing is shared. It never opens a network socket and never sees what is typed. */
#include "login.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <linux/uinput.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <systemd/sd-login.h>
#include <unistd.h>

#define PROGRAM "/usr/local/lib/bloodvnc/bloodvnc"
#define UNIT "/etc/systemd/system/bloodvnc.service"

enum { NOBODY, LOGIN, DESK };
static struct { uid_t uid; gid_t gid; char name[128], home[2048]; } owner;
static pid_t child; static int sock = -1, keys = -1, pointer = -1;

/* ---- the owner's session ---- */
static const char *const keep[] = { "WAYLAND_DISPLAY", "DISPLAY", "XAUTHORITY", "HYPRLAND_INSTANCE_SIGNATURE", "SWAYSOCK", "XDG_CURRENT_DESKTOP",
                                    "XDG_SESSION_TYPE", "XDG_SESSION_ID", "DBUS_SESSION_BUS_ADDRESS", "LANG" };
enum { KEEP = sizeof keep / sizeof *keep };
static const char *look(const char *env, size_t n, const char *name) {
  size_t k = strlen(name);
  for (const char *p = env; p < env + n; p += strlen(p) + 1) if (!strncmp(p, name, k) && p[k] == '=') return p + k + 1;
  return NULL;
}
static int there(const char *wl, const char *x) {
  char p[512]; struct stat st; unsigned n;
  if (wl) { if (*wl == '/') snprintf(p, sizeof p, "%s", wl); else snprintf(p, sizeof p, "/run/user/%u/%s", (unsigned)owner.uid, wl); return stat(p, &st) == 0 && S_ISSOCK(st.st_mode); }
  if (!x || sscanf(x, ":%u", &n) != 1) return 0;
  snprintf(p, sizeof p, "/tmp/.X11-unix/X%u", n);
  return stat(p, &st) == 0;
}
/* A service has no display variables, so borrow them from a program already running in the session. */
static int session_env(const char *ses, const char *type, char *out[KEEP]) {
  static char env[1 << 17]; int best = 0; DIR *d = opendir("/proc"); struct dirent *e;
  while (d && (e = readdir(d))) {
    char p[300]; struct stat st;
    if (e->d_name[0] < '1' || e->d_name[0] > '9' || atoi(e->d_name) == child) continue;
    snprintf(p, sizeof p, "/proc/%s", e->d_name);
    if (stat(p, &st) < 0 || st.st_uid != owner.uid) continue;
    snprintf(p, sizeof p, "/proc/%s/environ", e->d_name);
    int fd = open(p, O_RDONLY | O_CLOEXEC); if (fd < 0) continue;
    ssize_t n = read(fd, env, sizeof env - 1); close(fd);
    if (n <= 0) continue;
    env[n] = 0;
    const char *wl = look(env, (size_t)n, "WAYLAND_DISPLAY"), *id = look(env, (size_t)n, "XDG_SESSION_ID");
    if (!there(wl, look(env, (size_t)n, "DISPLAY"))) continue;
    int score = 1 + (id && !strcmp(id, ses)) * 2 + (!!wl == !!strcmp(type, "x11"));
    if (score <= best) continue;
    best = score;
    for (int i = 0; i < KEEP; i++) { const char *v = look(env, (size_t)n, keep[i]); free(out[i]); out[i] = v ? strdup(v) : NULL; }
  }
  if (d) closedir(d);
  return best;
}
/* `*again` asks for another look soon: the session is still starting. */
static int decide(char *env[KEEP], int *again) {
  char *ses = NULL, *class = NULL, *type = NULL; uid_t uid = 0; int r = LOGIN; *again = 0;
  if (sd_seat_get_active("seat0", &ses, &uid) >= 0 && ses && sd_session_get_class(ses, &class) >= 0 && !strncmp(class, "user", 4)) {
    if (uid != owner.uid) r = NOBODY;
    else {
      int gui = sd_session_get_type(ses, &type) >= 0 && (!strcmp(type, "x11") || !strcmp(type, "wayland") || !strcmp(type, "mir"));
      /* Hyprland started from a text login has a "tty" session with a desktop in it. */
      if (session_env(ses, type ? type : "", env)) r = DESK; else { *again = 1; if (gui) r = NOBODY; }
    }
  }
  free(ses); free(class); free(type);
  return r;
}

/* ---- virtual keyboard and pointer ---- */
static int device(const char *name, int is_pointer) {
  int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC); if (fd < 0) return -1;
  struct uinput_setup s = { .id = { BUS_VIRTUAL, 0x4256, (uint16_t)(1 + is_pointer), 1 } };
  snprintf(s.name, sizeof s.name, "%s", name);
  ioctl(fd, UI_SET_EVBIT, EV_KEY);
  if (is_pointer) {
    for (int b = BTN_LEFT; b <= BTN_EXTRA; b++) ioctl(fd, UI_SET_KEYBIT, b);
    ioctl(fd, UI_SET_EVBIT, EV_REL);
    int rel[] = { REL_WHEEL, REL_HWHEEL, REL_WHEEL_HI_RES, REL_HWHEEL_HI_RES };
    for (int i = 0; i < 4; i++) ioctl(fd, UI_SET_RELBIT, rel[i]);
    ioctl(fd, UI_SET_EVBIT, EV_ABS);
    for (int a = ABS_X; a <= ABS_Y; a++) ioctl(fd, UI_ABS_SETUP, &(struct uinput_abs_setup){ .code = (uint16_t)a, .absinfo = { .maximum = 65535 } });
  } else {
    for (int k = 1; k < 248; k++) ioctl(fd, UI_SET_KEYBIT, k);
    ioctl(fd, UI_SET_EVBIT, EV_LED); /* the login screen shows its locks here, and locks.c reads them */
    for (int l = LED_NUML; l <= LED_SCROLLL; l++) ioctl(fd, UI_SET_LEDBIT, l);
  }
  if (ioctl(fd, UI_DEV_SETUP, &s) < 0 || ioctl(fd, UI_DEV_CREATE) < 0) { close(fd); return -1; }
  return fd;
}

/* ---- the host process ---- */
static void drop(int *fd) { if (*fd >= 0) close(*fd); *fd = -1; }
static void become_owner(void) {
  gid_t g[256]; int n; struct stat st;
  if (initgroups(owner.name, owner.gid) < 0 || (n = getgroups(255, g)) < 0) _exit(1);
  if (stat("/dev/dri/renderD128", &st) == 0) g[n++] = st.st_gid; /* video encoding on the GPU */
  if (setgroups((size_t)n, g) < 0 || setresgid(owner.gid, owner.gid, owner.gid) < 0 || setresuid(owner.uid, owner.uid, owner.uid) < 0 || setuid(0) == 0) _exit(1);
}
static void start(int what, char *env[KEEP]) {
  int sv[2] = { -1, -1 };
  if (what == LOGIN) {
    if (keys < 0) keys = device("BloodVNC keyboard", 0);
    if (pointer < 0) pointer = device("BloodVNC pointer", 1);
    if (keys < 0 || pointer < 0) { fprintf(stderr, "can't create the virtual keyboard: is the uinput module loaded?\n"); return; }
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) < 0) return;
  }
  pid_t me = getpid(), p = fork();
  if (p) { drop(&sv[1]); if (p > 0) { child = p; sock = sv[0]; } else drop(&sv[0]); return; }
  sigset_t none; sigemptyset(&none); sigprocmask(SIG_SETMASK, &none, NULL);
  if (what == LOGIN) {
    int from[3] = { fcntl(sv[1], F_DUPFD, 10), fcntl(keys, F_DUPFD, 10), fcntl(pointer, F_DUPFD, 10) };
    for (int i = 0; i < 3; i++) if (from[i] < 0 || dup2(from[i], LOGIN_SOCK + i) < 0) _exit(1);
  }
  close_range(what == LOGIN ? LOGIN_POINTER + 1 : 3, ~0u, CLOSE_RANGE_CLOEXEC);
  become_owner();
  prctl(PR_SET_PDEATHSIG, SIGTERM); if (getppid() != me) _exit(1);
  prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
  char rt[64]; snprintf(rt, sizeof rt, "/run/user/%u", (unsigned)owner.uid);
  clearenv(); setenv("PATH", "/usr/local/bin:/usr/bin:/bin", 1); setenv("HOME", owner.home, 1); setenv("USER", owner.name, 1); setenv("LOGNAME", owner.name, 1);
  if (what == LOGIN) setenv("BV_BACKEND", "login", 1);
  else { setenv("XDG_RUNTIME_DIR", rt, 1); for (int i = 0; i < KEEP; i++) if (env[i]) setenv(keep[i], env[i], 1); }
  if (chdir(owner.home) < 0 && chdir("/") < 0) _exit(1);
  execl("/proc/self/exe", "bloodvnc", "host", NULL);
  _exit(127);
}
static void stop(void) {
  drop(&sock);
  if (child > 0) {
    kill(child, SIGTERM);
    for (int i = 0; i < 100 && child > 0; i++) { if (waitpid(child, NULL, WNOHANG) == child) child = 0; else usleep(20000); }
    if (child > 0) { kill(child, SIGKILL); waitpid(child, NULL, 0); }
  }
  child = 0;
}
static int run(void) {
  sd_login_monitor *mon = NULL; char *env[KEEP] = { 0 }; int now = -1, again = 0, wait_ms = 0; uint64_t born = 0, retry = 0;
  if (!bv_dl_systemd() || sd_login_monitor_new(NULL, &mon) < 0) { fprintf(stderr, "needs systemd-logind\n"); return 1; }
  prctl(PR_SET_DUMPABLE, 0);
  sigset_t s; sigemptyset(&s); sigaddset(&s, SIGCHLD); sigaddset(&s, SIGTERM); sigaddset(&s, SIGINT); sigprocmask(SIG_BLOCK, &s, NULL);
  int sig = signalfd(-1, &s, SFD_CLOEXEC | SFD_NONBLOCK);
  for (;;) {
    int want = decide(env, &again);
    if (want != now) {
      static const char *const say[] = { "nothing to share", "sharing the login screen", "sharing the owner's session" };
      stop(); if (want != LOGIN) { drop(&keys); drop(&pointer); }
      now = want; retry = 0; wait_ms = 0; fprintf(stderr, "%s\n", say[now]);
    }
    if (now != NOBODY && !child && bv_now() >= retry) { start(now, env); born = bv_now(); if (!child) retry = born + 5000000000ull; }
    for (int look_again = 0; !look_again;) {
      struct pollfd p[] = { { sd_login_monitor_get_fd(mon), (short)sd_login_monitor_get_events(mon), 0 }, { sig, POLLIN, 0 }, { sock, POLLIN, 0 } };
      int ms = again ? 700 : -1;
      if (now != NOBODY && !child) { uint64_t t = bv_now(); int left = retry > t ? (int)((retry - t) / 1000000) + 1 : 0; if (ms < 0 || left < ms) ms = left; }
      int n = poll(p, 3, ms);
      if (n == 0) look_again = 1;
      if (n <= 0) continue;
      if (p[0].revents) { sd_login_monitor_flush(mon); look_again = 1; }
      if (p[2].revents && login_answer(sock) < 0) drop(&sock);
      struct signalfd_siginfo si;
      while (p[1].revents && read(sig, &si, sizeof si) == sizeof si) {
        if (si.ssi_signo != SIGCHLD) { stop(); return 0; }
        if (child > 0 && waitpid(child, NULL, WNOHANG) == child) {
          child = 0; drop(&sock); look_again = 1;
          wait_ms = bv_now() - born > 10000000000ull ? 300 : wait_ms ? (wait_ms < 4000 ? wait_ms * 2 : 5000) : 300;
          retry = bv_now() + (uint64_t)wait_ms * 1000000;
        }
      }
    }
  }
}

/* ---- install and remove ---- */
static int put_file(const char *path, const char *text, int from, mode_t mode) {
  char tmp[300], b[65536]; snprintf(tmp, sizeof tmp, "%s.new", path); unlink(tmp);
  int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600), ok = fd >= 0; ssize_t n;
  if (text) ok = ok && write(fd, text, strlen(text)) == (ssize_t)strlen(text);
  else while (ok && (n = read(from, b, sizeof b)) != 0) ok = n > 0 && write(fd, b, (size_t)n) == n;
  ok = ok && fchmod(fd, mode) == 0 && fsync(fd) == 0;
  if (fd >= 0) close(fd);
  return ok && rename(tmp, path) == 0 ? 0 : -1;
}
static int copy_self(void) {
  int self = open("/proc/self/exe", O_RDONLY | O_CLOEXEC);
  /* A root service must not run a file its user could replace, so it gets its own copy. */
  mkdir("/usr/local/lib/bloodvnc", 0755);
  if (self < 0 || put_file(PROGRAM, NULL, self, 0755) < 0) { fprintf(stderr, "can't write %s: %s\n", PROGRAM, strerror(errno)); return -1; }
  close(self);
  return 0;
}
/* For packages: an update brings the service's copy along. Nothing happens when the service isn't installed. */
static int update(void) {
  struct stat st;
  if (lstat(UNIT, &st) < 0 || lstat(PROGRAM, &st) < 0) return 0;
  return copy_self() < 0 || system("systemctl try-restart bloodvnc.service") ? 1 : 0;
}
static int install(void) {
  char unit[1024];
  if (copy_self() < 0) return 1;
  snprintf(unit, sizeof unit,
           "[Unit]\nDescription=BloodVNC on the login screen\nAfter=systemd-logind.service systemd-user-sessions.service network.target\n\n"
           "[Service]\nExecStart=" PROGRAM " --bv-service run %u\nExecStartPre=-/sbin/modprobe uinput\nRestart=on-failure\nRestartSec=3\n"
           "LimitCORE=0\nProtectSystem=full\nProtectKernelTunables=yes\nProtectControlGroups=yes\nRestrictSUIDSGID=yes\n"
           "\n[Install]\nWantedBy=multi-user.target\n", (unsigned)owner.uid);
  if (put_file(UNIT, unit, -1, 0644) < 0) { fprintf(stderr, "can't write %s\n", UNIT); return 1; }
  return system("systemctl daemon-reload && systemctl enable --quiet bloodvnc.service && systemctl restart bloodvnc.service") ? 1 : 0;
}
static int uninstall(void) {
  int r = system("systemctl disable --now --quiet bloodvnc.service"); (void)r;
  unlink(UNIT); unlink(PROGRAM); rmdir("/usr/local/lib/bloodvnc");
  return system("systemctl daemon-reload") ? 1 : 0;
}
/* bloodvnc --bv-service install|update|remove|run [UID]. The owner defaults to whoever used sudo or pkexec. */
int bv_keeper_main(int argc, char **argv) {
  const char *what = argc > 2 ? argv[2] : "", *u = argc > 3 ? argv[3] : getenv("PKEXEC_UID"); char *end = NULL;
  if (!u) u = getenv("SUDO_UID");
  if (geteuid() != 0) { fprintf(stderr, "This needs root: sudo bloodvnc --bv-service %s\n", *what ? what : "install"); return 1; }
  setenv("PATH", "/usr/sbin:/usr/bin:/sbin:/bin", 1);
  if (!strcmp(what, "remove")) return uninstall();
  if (!strcmp(what, "update")) return update();
  unsigned long id = u ? strtoul(u, &end, 10) : 0; struct passwd *pw = id && end && !*end ? getpwuid((uid_t)id) : NULL;
  if (!pw || (size_t)snprintf(owner.name, sizeof owner.name, "%s", pw->pw_name) >= sizeof owner.name ||
      (size_t)snprintf(owner.home, sizeof owner.home, "%s", pw->pw_dir) >= sizeof owner.home) { fprintf(stderr, "whose computer is it? Add their user id\n"); return 2; }
  owner.uid = pw->pw_uid; owner.gid = pw->pw_gid;
  if (!strcmp(what, "install")) return install();
  return strcmp(what, "run") ? 2 : run();
}

__attribute__((visibility("default"))) int32_t bv_shell_service(int32_t action) {
  struct stat st;
  if (action == 1 || action == 2) {
    char exe[4096], uid[16]; ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1); int status = -1;
    if (n <= 0) return BV_E_FAIL;
    exe[n] = 0; snprintf(uid, sizeof uid, "%u", (unsigned)getuid());
    pid_t p = fork();
    if (p == 0) { execlp("pkexec", "pkexec", exe, "--bv-service", action == 1 ? "install" : "remove", uid, NULL); _exit(127); }
    while (p > 0 && waitpid(p, &status, 0) < 0 && errno == EINTR) {}
    int code = p > 0 && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    if (code == 126) return bv_set_error(BV_E_PERMISSION, "approval was declined");
    if (code == 127) return bv_set_error(BV_E_UNSUPPORTED, "no approval prompt here. Run: sudo bloodvnc --bv-service %s", action == 1 ? "install" : "remove");
    if (code) return bv_set_error(BV_E_FAIL, action == 1 ? "the service could not be installed" : "the service could not be removed");
    if (action == 1) bv_shell_autostart(2); /* one host at a time */
  }
  if (stat(UNIT, &st) < 0) return 0;
  return stat("/sys/fs/cgroup/system.slice/bloodvnc.service", &st) == 0 ? 2 : 1;
}
