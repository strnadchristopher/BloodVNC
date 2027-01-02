/* Checks locks.c with no desktop: a real keyboard layout, and a folder that stands in for the keyboard lights.
 * cc -Inative/include -Inative/linux native/linux/locks_test.c -lxkbcommon && ./a.out */
#define bv_now real_now
#include "bv_linux.h"
#undef bv_now
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>

static uint64_t clock_ns = 1000000000ull; static uint64_t bv_now(void) { return clock_ns; }
#include "locks.c"
static int bad; static bv_locks L; static uint8_t held[256]; static int desktop, deaf; static char dir[64];
#define CHECK(c, what) do { int ok_ = !!(c); printf("%s %s\n", ok_ ? "ok  " : "FAIL", what); bad += !ok_; } while (0)
static void lights(void) {
  static const char *const n[2] = { "input7::capslock", "input7::numlock" }; char p[128];
  for (int i = 0; i < 2; i++) { snprintf(p, sizeof p, "%s/%s", dir, n[i]); mkdir(p, 0700); strcat(p, "/brightness"); FILE *f = fopen(p, "w"); fputc('0' + (desktop >> i & 1), f); fclose(f); }
}
/* What every host's key() does, with a desktop that switches a lock on each press. */
static void key(uint32_t k, int down) {
  if (held[k] == down) return;
  if (down) { bv_locks_pressed(&L, k); if (!deaf) desktop ^= k == 58 ? 1 : k == 69 ? 2 : 0; }
  held[k] = (uint8_t)down;
}
static void later(void) { clock_ns += 1000000000ull; lights(); }
static uint32_t mods(struct xkb_state *s, int what) { return xkb_state_serialize_mods(s, (enum xkb_state_component)what); }

int main(void) {
  struct xkb_context *x = xkb_context_new(0); struct xkb_rule_names us = { .layout = "us" }, no = { .layout = "us", .options = "ctrl:nocaps" };
  struct xkb_keymap *m = xkb_keymap_new_from_names(x, &us, 0), *c = xkb_keymap_new_from_names(x, &no, 0); uint32_t lm[BV_LOCKS], cm[BV_LOCKS];
  bv_lock_mods(m, lm); bv_lock_mods(c, cm); struct xkb_state *s = xkb_state_new(m);
  CHECK(lm[0] == 2 && lm[1] && lm[1] != 2, "Caps Lock and Num Lock have their own modifiers");
  CHECK(!cm[0], "a layout with Control on that key has no Caps Lock");
  xkb_state_update_key(s, 66, XKB_KEY_DOWN); xkb_state_update_key(s, 66, XKB_KEY_UP); xkb_state_update_key(s, 50, XKB_KEY_DOWN);
  CHECK(mods(s, XKB_STATE_MODS_LOCKED) == 2, "Caps Lock pressed");
  CHECK(bv_lock_state(s, lm, 0, BV_LOCKS_NONE) && !mods(s, XKB_STATE_MODS_LOCKED) && mods(s, XKB_STATE_MODS_DEPRESSED) == 1, "clearing takes the lock, not a held Shift");
  CHECK(!bv_lock_state(s, lm, 0, 3), "no change when it already agrees");
  CHECK(bv_lock_state(s, lm, 3, 3) && mods(s, XKB_STATE_MODS_LOCKED) == (2 | lm[1]), "both on");
  CHECK(bv_lock_state(s, lm, 0, BV_LOCK_CAPS) && mods(s, XKB_STATE_MODS_LOCKED) == lm[1], "a viewer without Num Lock leaves it alone");

  snprintf(dir, sizeof dir, "%s/locks.XXXXXX", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp"); if (!mkdtemp(dir)) return 1;
  setenv("BLOODVNC_TEST_LEDS", dir, 1); lights();
  key(58, 1); key(58, 0); CHECK(desktop == 1, "viewer presses Caps Lock");
  bv_locks_set(&L, 1, 3, key); CHECK(desktop == 1, "told at once that it's on: nothing to do");
  bv_locks_end(&L, key); CHECK(desktop == 0, "viewer gone: off again");
  later(); desktop = 2; lights();
  bv_locks_set(&L, 1, 3, key); CHECK(desktop == 1, "a viewer with other locks gets its own");
  later(); bv_locks_end(&L, key); CHECK(desktop == 2, "viewer gone: Num Lock is back, Caps Lock off");
  later(); bv_locks_set(&L, 0, 1, key); desktop = 3; later(); bv_locks_set(&L, 0, 1, key); CHECK(desktop == 2, "somebody pressed the real key: corrected");
  later(); bv_locks_end(&L, key); later(); deaf = 1; int n = 0;
  for (int i = 0; i < 5; i++) { uint64_t was = L.at[0]; bv_locks_set(&L, 1, 1, key); n += L.at[0] != was && L.at[0] == clock_ns; later(); }
  CHECK(n == 2, "a key that does something else is left alone after two tries");
  printf("%d failed\n", bad); return bad != 0;
}
