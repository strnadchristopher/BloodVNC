/* Caps Lock and its relatives on the host. */
#include "bv_linux.h"
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>

static const uint32_t code[BV_LOCKS] = { 58, 69, 70 }; /* evdev Caps Lock, Num Lock, Scroll Lock */

void bv_lock_mods(struct xkb_keymap *map, uint32_t mods[BV_LOCKS]) {
  for (int i = 0; i < BV_LOCKS; i++) {
    struct xkb_state *s = xkb_state_new(map); mods[i] = 0;
    if (!s) continue;
    xkb_state_update_key(s, code[i] + 8, XKB_KEY_DOWN); xkb_state_update_key(s, code[i] + 8, XKB_KEY_UP);
    mods[i] = xkb_state_serialize_mods(s, XKB_STATE_MODS_LOCKED);
    xkb_state_unref(s);
  }
}
int bv_lock_state(struct xkb_state *s, const uint32_t mods[BV_LOCKS], uint32_t on, uint32_t known) {
  uint32_t was = xkb_state_serialize_mods(s, XKB_STATE_MODS_LOCKED), latched = xkb_state_serialize_mods(s, XKB_STATE_MODS_LATCHED), want = was;
  for (int i = 0; i < BV_LOCKS; i++) if (known >> i & 1) want = on >> i & 1 ? want | mods[i] : want & ~mods[i];
  if (known == BV_LOCKS_NONE) want = 0;
  if (want == was && (known != BV_LOCKS_NONE || !latched)) return 0;
  xkb_state_update_mask(s, xkb_state_serialize_mods(s, XKB_STATE_MODS_DEPRESSED), known == BV_LOCKS_NONE ? 0 : latched, want,
    xkb_state_serialize_layout(s, XKB_STATE_LAYOUT_DEPRESSED), xkb_state_serialize_layout(s, XKB_STATE_LAYOUT_LATCHED), xkb_state_serialize_layout(s, XKB_STATE_LAYOUT_LOCKED));
  return 1;
}

/* ---- desktops that take key presses but don't say which locks are on ---- */
#define SETTLE 500000000ull /* a desktop has updated the lights by then */

/* 1 when any keyboard's light is on, 0 when none is, -1 when there is no such light. */
static int light(int i) {
  static const char *const name[BV_LOCKS] = { "::capslock", "::numlock", "::scrolllock" };
  const char *at = getenv("BLOODVNC_TEST_LEDS"); if (!at) at = "/sys/class/leds";
  DIR *d = opendir(at); struct dirent *e; int r = -1;
  while (d && r < 1 && (e = readdir(d))) {
    size_t n = strlen(e->d_name), k = strlen(name[i]); char p[512], c = 0;
    if (n < k || strcmp(e->d_name + n - k, name[i])) continue;
    snprintf(p, sizeof p, "%s/%s/brightness", at, e->d_name);
    int fd = open(p, O_RDONLY | O_CLOEXEC); if (fd < 0) continue;
    if (read(fd, &c, 1) == 1) r = c != '0';
    close(fd);
  }
  if (d) closedir(d);
  return r;
}
/* Our own count is right straight after a press. Later the light is, because somebody may have used the real keyboard. */
static int is_on(bv_locks *l, int i) {
  uint32_t bit = 1u << i; int lit = l->at[i] && bv_now() - l->at[i] < SETTLE ? -1 : light(i);
  if (lit >= 0) {
    if (l->at[i]) { l->miss[i] = lit == !!(l->on & bit) ? 0 : l->miss[i] + 1; l->at[i] = 0; }
    l->on = lit ? l->on | bit : l->on & ~bit;
  }
  if (!(l->used & bit)) { l->used |= bit; l->base = l->on & bit ? l->base | bit : l->base & ~bit; }
  return !!(l->on & bit);
}
void bv_locks_pressed(bv_locks *l, uint32_t key) {
  for (int i = 0; i < BV_LOCKS; i++) if (key == code[i]) { is_on(l, i); l->on ^= 1u << i; l->at[i] = bv_now(); }
}
void bv_locks_set(bv_locks *l, uint32_t on, uint32_t known, void (*press)(uint32_t, int)) {
  for (int i = 0; i < BV_LOCKS; i++) {
    /* Twice without effect: this desktop uses the key for something else, so leave it alone. */
    if (!(known >> i & 1) || is_on(l, i) == (int)(on >> i & 1) || l->miss[i] > 1) continue;
    press(code[i], 0); press(code[i], 1); press(code[i], 0);
  }
}
void bv_locks_end(bv_locks *l, void (*press)(uint32_t, int)) { bv_locks_set(l, l->base, l->used, press); l->used = 0; }
