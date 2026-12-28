/* Tray icon: StatusNotifierItem plus com.canonical.dbusmenu over sd-bus. Works with KDE, Waybar and
 * other bars that show StatusNotifier. Messages are answered by hand: sd-bus vtables need a data
 * symbol that run-time loading can't forward. */
#include "bv_linux.h"
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <systemd/sd-bus.h>
#include <unistd.h>

#define API __attribute__((visibility("default")))
#define SNI "org.kde.StatusNotifierItem"
#define MENU "com.canonical.dbusmenu"
#define PROPS "org.freedesktop.DBus.Properties"
#define TRY(x) do { int r_ = (x); if (r_ < 0) return r_; } while (0)

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static sd_bus *bus; static int wake_fd = -1, status, chosen[16], nchosen; static char title[128]; static uint32_t rev = 1;
static struct { int id; char text[128]; } items[32]; static int nitems;

static void choose(int id) { if (nchosen < 16) chosen[nchosen++] = id; }

/* A drop: filled red while someone is connected, amber when it needs attention, light grey otherwise. */
static int put_icon(sd_bus_message *m, int n) {
  uint8_t px[48 * 48 * 4]; static const uint8_t col[3][3] = { { 226, 226, 230 }, { 232, 52, 62 }, { 245, 166, 35 } };
  for (int y = 0; y < n; y++) for (int x = 0; x < n; x++) {
    int in = 0;
    for (int s = 0; s < 16; s++) {
      double u = (x + (s % 4 + .5) / 4) / n * 2 - 1, v = (y + (s / 4 + .5) / 4) / n * 2 - 1, r = .56, cy = .3;
      if (u * u + (v - cy) * (v - cy) <= r * r) in++;
      else if (v < cy - .2 && v > -.9) { double w = (v + .9) / (cy - .2 + .9) * .52; w *= .55 + .45 * (v + .9) / (cy + .7); if (u > -w && u < w) in++; }
    }
    uint8_t *p = px + (y * n + x) * 4; p[0] = (uint8_t)(in * 255 / 16); memcpy(p + 1, col[status], 3);
  }
  TRY(sd_bus_message_open_container(m, 'r', "iiay")); TRY(sd_bus_message_append(m, "ii", n, n));
  TRY(sd_bus_message_append_array(m, 'y', px, (size_t)n * n * 4)); return sd_bus_message_close_container(m);
}
static const char *const sni_names[] = { "Category", "Id", "Title", "Status", "IconName", "IconPixmap", "Menu", "ItemIsMenu", "ToolTip", NULL };
static const char *const menu_names[] = { "Version", "TextDirection", "Status", NULL };

static int put_prop(sd_bus_message *m, const char *p) { /* a variant */
  static const char *const st[] = { "Active", "Active", "NeedsAttention" };
  if (!strcmp(p, "Category")) return sd_bus_message_append(m, "v", "s", "ApplicationStatus");
  if (!strcmp(p, "Id")) return sd_bus_message_append(m, "v", "s", "bloodvnc");
  if (!strcmp(p, "Title")) return sd_bus_message_append(m, "v", "s", title);
  if (!strcmp(p, "Status")) return sd_bus_message_append(m, "v", "s", st[status]);
  if (!strcmp(p, "IconName")) return sd_bus_message_append(m, "v", "s", "");
  if (!strcmp(p, "Menu")) return sd_bus_message_append(m, "v", "o", "/MenuBar");
  if (!strcmp(p, "ItemIsMenu")) return sd_bus_message_append(m, "v", "b", 0);
  if (!strcmp(p, "ToolTip")) return sd_bus_message_append(m, "v", "(sa(iiay)ss)", "", 0, title, "");
  if (!strcmp(p, "Version")) return sd_bus_message_append(m, "v", "u", 3u);
  if (!strcmp(p, "TextDirection")) return sd_bus_message_append(m, "v", "s", "ltr");
  if (strcmp(p, "IconPixmap")) return -ENOENT;
  TRY(sd_bus_message_open_container(m, 'v', "a(iiay)")); TRY(sd_bus_message_open_container(m, 'a', "(iiay)"));
  TRY(put_icon(m, 24)); TRY(put_icon(m, 48)); TRY(sd_bus_message_close_container(m)); return sd_bus_message_close_container(m);
}
static int properties(sd_bus_message *m, int menu) {
  const char *i, *p; sd_bus_message *r = NULL; int e;
  if (sd_bus_message_is_method_call(m, PROPS, "Get")) {
    TRY(sd_bus_message_read(m, "ss", &i, &p));
    TRY(sd_bus_message_new_method_return(m, &r));
    e = put_prop(r, !strcmp(p, "Status") && menu ? "Id" : p);
    if (e >= 0 && menu && !strcmp(p, "Status")) { sd_bus_message_unref(r); return sd_bus_reply_method_return(m, "v", "s", "normal"); }
    if (e >= 0) e = sd_bus_send(NULL, r, NULL);
    sd_bus_message_unref(r);
    return e == -ENOENT ? sd_bus_reply_method_errorf(m, "org.freedesktop.DBus.Error.UnknownProperty", "no such property") : e;
  }
  if (!sd_bus_message_is_method_call(m, PROPS, "GetAll")) return 0;
  TRY(sd_bus_message_new_method_return(m, &r));
  e = sd_bus_message_open_container(r, 'a', "{sv}");
  for (const char *const *n = menu ? menu_names : sni_names; *n && e >= 0; n++) {
    sd_bus_message_open_container(r, 'e', "sv"); sd_bus_message_append(r, "s", *n);
    e = menu && !strcmp(*n, "Status") ? sd_bus_message_append(r, "v", "s", "normal") : put_prop(r, *n);
    sd_bus_message_close_container(r);
  }
  if (e >= 0) e = sd_bus_message_close_container(r);
  if (e >= 0) e = sd_bus_send(NULL, r, NULL);
  sd_bus_message_unref(r);
  return e;
}
static int on_item(sd_bus_message *m, void *d, sd_bus_error *err) {
  if (sd_bus_message_is_method_call(m, SNI, "Activate")) { choose(BV_TRAY_ACTIVATE); return sd_bus_reply_method_return(m, ""); }
  if (sd_bus_message_is_method_call(m, SNI, "SecondaryActivate") || sd_bus_message_is_method_call(m, SNI, "Scroll")) return sd_bus_reply_method_return(m, "");
  return properties(m, 0); /* ContextMenu falls through to an error, so bars open the menu themselves */
}

static int put_node(sd_bus_message *m, int i) { /* (ia{sv}) contents of item i; -1 is the root */
  TRY(sd_bus_message_append(m, "i", i + 1));
  if (i < 0) return sd_bus_message_append(m, "a{sv}", 1, "children-display", "s", "submenu");
  if (!items[i].id) return sd_bus_message_append(m, "a{sv}", 1, "type", "s", "separator");
  return sd_bus_message_append(m, "a{sv}", 1, "label", "s", items[i].text);
}
static void clicked(int node, const char *ev) { if (!strcmp(ev, "clicked") && node >= 1 && node <= nitems && items[node - 1].id) choose(items[node - 1].id); }
static int on_menu(sd_bus_message *m, void *d, sd_bus_error *err) {
  int id, depth, e; const char *ev; sd_bus_message *r = NULL;
  if (sd_bus_message_is_method_call(m, MENU, "Event")) { TRY(sd_bus_message_read(m, "is", &id, &ev)); clicked(id, ev); return sd_bus_reply_method_return(m, ""); }
  if (sd_bus_message_is_method_call(m, MENU, "EventGroup")) {
    TRY(sd_bus_message_enter_container(m, 'a', "(isvu)"));
    while (sd_bus_message_enter_container(m, 'r', "isvu") > 0) { TRY(sd_bus_message_read(m, "is", &id, &ev)); clicked(id, ev); TRY(sd_bus_message_skip(m, "vu")); TRY(sd_bus_message_exit_container(m)); }
    return sd_bus_reply_method_return(m, "ai", 0);
  }
  if (sd_bus_message_is_method_call(m, MENU, "AboutToShow")) return sd_bus_reply_method_return(m, "b", 0);
  if (sd_bus_message_is_method_call(m, MENU, "AboutToShowGroup")) return sd_bus_reply_method_return(m, "aiai", 0, 0);
  if (sd_bus_message_is_method_call(m, MENU, "GetLayout")) {
    TRY(sd_bus_message_read(m, "ii", &id, &depth));
    if (id < 0 || id > nitems) return sd_bus_reply_method_errorf(m, "org.freedesktop.DBus.Error.InvalidArgs", "no such item");
    TRY(sd_bus_message_new_method_return(m, &r));
    sd_bus_message_append(r, "u", rev); sd_bus_message_open_container(r, 'r', "ia{sv}av"); put_node(r, id - 1);
    sd_bus_message_open_container(r, 'a', "v");
    for (int i = 0; !id && depth && i < nitems; i++) {
      sd_bus_message_open_container(r, 'v', "(ia{sv}av)"); sd_bus_message_open_container(r, 'r', "ia{sv}av");
      put_node(r, i); sd_bus_message_append(r, "av", 0); sd_bus_message_close_container(r); sd_bus_message_close_container(r);
    }
    sd_bus_message_close_container(r); sd_bus_message_close_container(r);
    e = sd_bus_send(NULL, r, NULL); sd_bus_message_unref(r); return e;
  }
  if (sd_bus_message_is_method_call(m, MENU, "GetGroupProperties")) {
    const void *ids; size_t n; TRY(sd_bus_message_read_array(m, 'i', &ids, &n)); n /= 4;
    TRY(sd_bus_message_new_method_return(m, &r)); sd_bus_message_open_container(r, 'a', "(ia{sv})");
    for (int i = -1; i < nitems; i++) {
      int want = !n; for (size_t k = 0; k < n; k++) want |= ((const int *)ids)[k] == i + 1;
      if (want) { sd_bus_message_open_container(r, 'r', "ia{sv}"); put_node(r, i); sd_bus_message_close_container(r); }
    }
    sd_bus_message_close_container(r); e = sd_bus_send(NULL, r, NULL); sd_bus_message_unref(r); return e;
  }
  return properties(m, 1);
}

static int enlist(void) { /* 1 when a tray took us */
  sd_bus_error e = { 0 };
  int r = sd_bus_call_method(bus, "org.kde.StatusNotifierWatcher", "/StatusNotifierWatcher", "org.kde.StatusNotifierWatcher", "RegisterStatusNotifierItem", &e, NULL, "s", "/StatusNotifierItem");
  sd_bus_error_free(&e);
  return r >= 0;
}
static int on_watcher(sd_bus_message *m, void *d, sd_bus_error *e) { /* a bar started or restarted */
  const char *n, *o, *w;
  if (sd_bus_message_read(m, "sss", &n, &o, &w) >= 0 && *w)
    sd_bus_call_method_async(bus, NULL, "org.kde.StatusNotifierWatcher", "/StatusNotifierWatcher", "org.kde.StatusNotifierWatcher", "RegisterStatusNotifierItem", NULL, NULL, "s", "/StatusNotifierItem");
  return 0;
}

/* Returns 0 with a tray showing, 1 when there is none yet: the icon appears once a bar starts, and
 * the app should keep another way in (its window) until then. */
API int32_t bv_shell_tray_open(const uint8_t *t, size_t len) {
  if (!bv_dl_systemd()) return bv_set_error(BV_E_UNSUPPORTED, "no libsystemd, so no tray");
  pthread_mutex_lock(&lock);
  int r = 0;
  if (!bus) {
    size_t n = len < sizeof title - 1 ? len : sizeof title - 1; memcpy(title, t, n); title[n] = 0;
    r = sd_bus_open_user(&bus);
    if (r >= 0) r = sd_bus_add_object(bus, NULL, "/StatusNotifierItem", on_item, NULL);
    if (r >= 0) r = sd_bus_add_object(bus, NULL, "/MenuBar", on_menu, NULL);
    if (r >= 0) r = sd_bus_add_match(bus, NULL, "type='signal',sender='org.freedesktop.DBus',member='NameOwnerChanged',arg0='org.kde.StatusNotifierWatcher'", on_watcher, NULL);
    if (r < 0) { bv_set_error(BV_E_UNSUPPORTED, "no session bus for the tray: %s", strerror(-r)); sd_bus_flush_close_unref(bus); bus = NULL; r = BV_E_UNSUPPORTED; }
    else { wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK); r = enlist() ? 0 : 1; }
  }
  pthread_mutex_unlock(&lock);
  return r;
}

/* Reads a JSON string at *p into out, UTF-8. */
static void text(const char **p, const char *end, char *out, size_t cap) {
  size_t n = 0; const char *s = *p;
  while (s < end && *s != '"') {
    char c = *s++;
    if (c == '\\' && s < end) { c = *s++; if (c == 'n' || c == 't') c = ' '; else if (c == 'u') { unsigned u = 0; for (int i = 0; i < 4 && s < end; i++) { char h = *s++; u = u * 16 + (unsigned)(h <= '9' ? h - '0' : (h | 32) - 'a' + 10); }
      char b[3]; int k = u < 0x80 ? 1 : u < 0x800 ? 2 : 3;
      if (k == 1) b[0] = (char)u; else if (k == 2) { b[0] = (char)(0xc0 | u >> 6); b[1] = (char)(0x80 | (u & 63)); } else { b[0] = (char)(0xe0 | (u >> 12 & 15)); b[1] = (char)(0x80 | (u >> 6 & 63)); b[2] = (char)(0x80 | (u & 63)); }
      if (u >= 0xd800 && u < 0xe000) continue;
      for (int i = 0; i < k && n + 1 < cap; i++) out[n++] = b[i];
      continue; } }
    if (n + 1 < cap) out[n++] = c;
  }
  while (n && ((unsigned char)out[n - 1] & 0xc0) == 0x80 && n + 4 >= cap) n--; /* don't cut a character in half */
  if (n && (unsigned char)out[n - 1] >= 0xc0) n--;
  out[n] = 0; *p = s < end ? s + 1 : s;
}
API int32_t bv_shell_tray_set(const uint8_t *json, size_t len) {
  const char *p = (const char *)json, *end = p + len; char k[16], v[128]; int depth = 0, cur = -1, ns = 0, st = 0;
  typeof(items[0]) next[32] = { 0 };
  while (p < end) {
    char c = *p++;
    if (c == '{') { depth++; if (depth == 2 && ns < 32) cur = ns++; }
    else if (c == '}') { depth--; cur = -1; }
    else if (c == '"') {
      text(&p, end, k, sizeof k);
      while (p < end && (*p == ' ' || *p == ':')) p++;
      if (p < end && *p == '"') { p++; text(&p, end, v, sizeof v); if (depth == 1 && !strcmp(k, "status")) st = !strcmp(v, "connected") ? 1 : !strcmp(v, "attention") ? 2 : 0; else if (cur >= 0 && !strcmp(k, "text")) strcpy(next[cur].text, v); }
      else if (cur >= 0 && !strcmp(k, "id")) { int id = 0; while (p < end && *p >= '0' && *p <= '9' && id < 100000000) id = id * 10 + (*p++ - '0'); next[cur].id = id; }
    }
  }
  if (depth) return bv_set_error(BV_E_INVALID, "bad tray description");
  pthread_mutex_lock(&lock);
  int ok = bus != NULL;
  if (ok) {
    memcpy(items, next, sizeof items); nitems = ns; rev++;
    if (st != status) { status = st; sd_bus_emit_signal(bus, "/StatusNotifierItem", SNI, "NewIcon", ""); sd_bus_emit_signal(bus, "/StatusNotifierItem", SNI, "NewStatus", "s", st == 2 ? "NeedsAttention" : "Active"); }
    sd_bus_emit_signal(bus, "/MenuBar", MENU, "LayoutUpdated", "ui", rev, 0);
    uint64_t one = 1; if (write(wake_fd, &one, 8) < 0) {}
  }
  pthread_mutex_unlock(&lock);
  return ok ? 0 : bv_set_error(BV_E_INVALID, "the tray isn't open");
}
API int32_t bv_shell_tray_poll(uint32_t ms) {
  uint64_t end = bv_now() + ms * 1000000ull;
  for (;;) {
    pthread_mutex_lock(&lock);
    if (!bus) { pthread_mutex_unlock(&lock); return bv_set_error(BV_E_INVALID, "the tray isn't open"); }
    int r; while ((r = sd_bus_process(bus, NULL)) > 0) {}
    int out = nchosen ? chosen[0] : 0;
    if (out) memmove(chosen, chosen + 1, (size_t)--nchosen * sizeof *chosen);
    struct pollfd p[2] = { { sd_bus_get_fd(bus), (short)sd_bus_get_events(bus), 0 }, { wake_fd, POLLIN, 0 } };
    pthread_mutex_unlock(&lock);
    uint64_t now = bv_now();
    if (r < 0) return bv_set_error(BV_E_GONE, "the session bus went away");
    if (out || now >= end) return out;
    poll(p, 2, (int)((end - now + 999999) / 1000000));
    if (p[1].revents) { uint64_t v; if (read(wake_fd, &v, 8) < 0) {} }
  }
}
API int32_t bv_shell_tray_close(void) {
  pthread_mutex_lock(&lock);
  if (bus) { sd_bus_flush_close_unref(bus); bus = NULL; close(wake_fd); wake_fd = -1; nitems = nchosen = status = 0; }
  pthread_mutex_unlock(&lock);
  return 0;
}
/* The login-screen service isn't built yet: say so rather than pretend. */
API int32_t bv_shell_service(int32_t action) { return action == 0 ? 0 : bv_set_error(BV_E_UNSUPPORTED, "the login-screen service isn't available on Linux yet"); }
