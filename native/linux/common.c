#include "bv_linux.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static __thread char last[256];

int32_t bv_set_error(int32_t code, const char *fmt, ...) {
  va_list ap; va_start(ap, fmt); vsnprintf(last, sizeof last, fmt, ap); va_end(ap);
  return code;
}
int32_t bv_put(uint8_t *buf, size_t cap, const char *s, size_t n) {
  if (n > cap) return BV_E_SPACE;
  memcpy(buf, s, n);
  return (int32_t)n;
}
__attribute__((visibility("default"))) int32_t bv_last_error(uint8_t *buf, size_t cap) {
  size_t n = strlen(last);
  return bv_put(buf, cap, last, n < cap ? n : cap);
}
__attribute__((visibility("default"))) int32_t bv_abi_version(void) { return BV_ABI_VERSION; }

/* Linux's own USB keyboard table (drivers/hid/hid-input.c), by HID usage. */
static const uint8_t hid[232] = {
    0,   0,   0,   0,  30, 48,  46,  32,  18,  33,  34,  35,  23,  36,  37,  38,  50,  49,  24,  25,  16,  19,  31, 20,  22, 47,
    17,  45,  21,  44, 2,  3,   4,   5,   6,   7,   8,   9,   10,  11,  28,  1,   14,  15,  57,  12,  13,  26,  27, 43,  43, 39,
    40,  41,  51,  52, 53, 58,  59,  60,  61,  62,  63,  64,  65,  66,  67,  68,  87,  88,  99,  70,  119, 110, 102, 104, 111, 107,
    109, 106, 105, 108, 103, 69, 98,  55,  74,  78,  96,  79,  80,  81,  75,  76,  77,  71,  72,  73,  82,  83,  86, 127, 116, 117,
    183, 184, 185, 186, 187, 188, 189, 190, 191, 192, 193, 194, 134, 138, 130, 132, 128, 129, 131, 137, 133, 135, 136, 113, 115, 114, 0, 0,
    0,   121, 0,   89, 93, 124, 92,  94,  95,  0,   0,   0,   122, 123, 90,  91,  85, [224] = 29, 42, 56, 125, 97, 54, 100, 126 };
uint32_t bv_hid_to_evdev(uint32_t u) { return u < sizeof hid ? hid[u] : 0; }

static int data_home(char *out, size_t n) {
  const char *x = getenv("BV_DATA_DIR"), *h = getenv("HOME");
  if (x && *x == '/') return snprintf(out, n, "%s", x) < (int)n;
  x = getenv("STATE_DIRECTORY"); /* systemd gives a service its own */
  if (x && *x == '/') return snprintf(out, n, "%s", x) < (int)n;
  x = getenv("XDG_DATA_HOME");
  if (x && *x == '/') return snprintf(out, n, "%s/bloodvnc", x) < (int)n;
  return h && *h == '/' && snprintf(out, n, "%s/.local/share/bloodvnc", h) < (int)n;
}
static int mkdirs(char *p) {
  for (char *s = p + 1;; s++) {
    if (*s && *s != '/') continue;
    char c = *s; *s = 0;
    int r = mkdir(p, 0700);
    *s = c;
    if (r < 0 && errno != EEXIST) return -1;
    if (!c) return 0;
  }
}
__attribute__((visibility("default"))) int32_t bv_shell_data_dir(uint8_t *buf, size_t cap) {
  char p[4096]; struct stat st;
  if (!data_home(p, sizeof p)) return bv_set_error(BV_E_FAIL, "no home folder");
  if (mkdirs(p) < 0) return bv_set_error(BV_E_FAIL, "can't create the data folder: %s", strerror(errno));
  /* Device keys live here: refuse a folder someone else owns, and keep it private. */
  if (lstat(p, &st) < 0 || !S_ISDIR(st.st_mode) || st.st_uid != geteuid()) return bv_set_error(BV_E_PERMISSION, "the data folder isn't ours");
  if ((st.st_mode & 077) && chmod(p, 0700) < 0) return bv_set_error(BV_E_PERMISSION, "can't make the data folder private");
  return bv_put(buf, cap, p, strlen(p));
}

/* XDG autostart: works in every desktop, and Hyprland through systemd's xdg-autostart generator. */
__attribute__((visibility("default"))) int32_t bv_shell_autostart(int32_t action) {
  char dir[3800], path[4096], exe[4096]; const char *c = getenv("XDG_CONFIG_HOME"), *h = getenv("HOME");
  if (c && *c == '/') snprintf(dir, sizeof dir, "%s/autostart", c);
  else if (h && *h == '/') snprintf(dir, sizeof dir, "%s/.config/autostart", h);
  else return bv_set_error(BV_E_FAIL, "no home folder");
  snprintf(path, sizeof path, "%s/bloodvnc.desktop", dir);
  if (action == 0) return access(path, F_OK) == 0;
  if (action == 2) return unlink(path) == 0 || errno == ENOENT ? 0 : bv_set_error(BV_E_FAIL, "can't remove the autostart entry");
  if (action != 1) return BV_E_INVALID;
  const char *app = getenv("APPIMAGE"); /* the mounted path inside an AppImage changes every run */
  if (app && *app == '/') snprintf(exe, sizeof exe, "%s", app);
  else { ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1); if (n <= 0) return BV_E_FAIL; exe[n] = 0; }
  if (strpbrk(exe, "\"`$\\\n%")) return bv_set_error(BV_E_UNSUPPORTED, "the program's path has characters autostart can't hold");
  if (mkdirs(dir) < 0) return bv_set_error(BV_E_FAIL, "can't create the autostart folder");
  FILE *f = fopen(path, "we");
  if (!f) return bv_set_error(BV_E_FAIL, "can't write the autostart entry");
  fprintf(f, "[Desktop Entry]\nType=Application\nName=BloodVNC\nTryExec=%s\nExec=\"%s\" host\nIcon=bloodvnc\nX-GNOME-Autostart-enabled=true\n", exe, exe); /* TryExec: nothing happens once the program is gone */
  return fclose(f) == 0 ? 1 : BV_E_FAIL;
}

/* The system service is this same program, started as `bloodvnc --bv-service ...`; see login/keeper.c. */
int bv_keeper_main(int argc, char **argv);
__attribute__((constructor)) static void service_entry(int argc, char **argv) {
  if (argc > 1 && !strcmp(argv[1], "--bv-service")) _exit(bv_keeper_main(argc, argv));
}
