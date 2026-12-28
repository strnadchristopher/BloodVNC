/* Mouse look, host side, on an isolated desktop: a window locks the pointer the way a game does and counts the movement the
 * host delivers. Works with every Linux host backend. usage: rel_test | rel_test game
 * "game" only plays the game: it locks the pointer and prints a running total whenever something happened. */
#include "bloodvnc.h"
#include <SDL3/SDL.h>
#include <math.h>
#include <stdio.h>
#include <unistd.h>
#define CHECK(c, ...) do { if (c) printf("ok   "); else { printf("FAIL "); bad++; } printf(__VA_ARGS__); puts(""); fflush(stdout); } while (0)
static int bad;
static int fail(const char *what) { uint8_t e[256]; int n = bv_last_error(e, sizeof e); printf("%s: %.*s\n", what, n < 0 ? 0 : n, e); return 1; }
/* SDL is built without its renderer, so a window needs GL to appear on Wayland. */
static void show(SDL_Window *w, float g) {
  static void (*color)(float, float, float, float), (*clear)(unsigned);
  if (!color) { if (!SDL_GL_CreateContext(w)) printf("no GL: %s\n", SDL_GetError()); color = (void *)SDL_GL_GetProcAddress("glClearColor"); clear = (void *)SDL_GL_GetProcAddress("glClear"); }
  if (color) { color(g, 0.4f, 0.5f, 1); clear(0x4000); SDL_GL_SwapWindow(w); }
}
static double sx, sy; static int moves, downs, ups;
static void drain(int ms) {
  SDL_Event e;
  for (Uint64 end = SDL_GetTicks() + (Uint64)ms; SDL_GetTicks() < end;) if (SDL_WaitEventTimeout(&e, 10)) {
    if (e.type == SDL_EVENT_MOUSE_MOTION) { sx += e.motion.xrel; sy += e.motion.yrel; moves++; }
    downs += e.type == SDL_EVENT_MOUSE_BUTTON_DOWN; ups += e.type == SDL_EVENT_MOUSE_BUTTON_UP;
  }
}
static void zero(void) { sx = sy = 0; moves = downs = ups = 0; }
static uint64_t s;
static void look(double dx, double dy, int n) {
  bv_input e = { .type = BV_IN_REL_MOVE, .x = (int)(dx * 65536), .y = (int)(dy * 65536) };
  for (int i = 0; i < n; i++) { if (bv_host_input(s, &e, 1) < 0) { fail("input"); bad++; return; } drain(2); }
  drain(200);
}
static int game(void) {
  SDL_Window *w; SDL_SetHint(SDL_HINT_APP_ID, "bv-test"); SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES); int w_down = 0;
  if (!SDL_Init(SDL_INIT_VIDEO) || !(w = SDL_CreateWindow("bv-test", 800, 600, SDL_WINDOW_FULLSCREEN | SDL_WINDOW_OPENGL))) return 1;
  for (int k = 0, was = -1;; k++) {
    show(w, 0.2f + (float)(k % 10) / 20); SDL_SetWindowRelativeMouseMode(w, true);
    SDL_Event e; for (Uint64 end = SDL_GetTicks() + 100; SDL_GetTicks() < end;) if (SDL_WaitEventTimeout(&e, 10)) {
      if (e.type == SDL_EVENT_MOUSE_MOTION) { sx += e.motion.xrel; sy += e.motion.yrel; moves++; }
      downs += e.type == SDL_EVENT_MOUSE_BUTTON_DOWN; ups += e.type == SDL_EVENT_MOUSE_BUTTON_UP;
      if ((e.type == SDL_EVENT_KEY_DOWN || e.type == SDL_EVENT_KEY_UP) && e.key.scancode == SDL_SCANCODE_W) w_down = e.key.down;
    }
    int now = moves + downs + ups + w_down * 100000;
    if (now != was) { printf("turned %.0f,%.0f clicks %d/%d W %s\n", sx, sy, downs, ups, w_down ? "held" : "up"); fflush(stdout); was = now; }
  }
}
int main(int argc, char **argv) {
  if (argc > 1) return game();
  if (bv_host_open() < 0) return fail("open");
  SDL_SetHint(SDL_HINT_APP_ID, "bv-test");
  SDL_Window *w = NULL; if (!SDL_Init(SDL_INIT_VIDEO) || !SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES) || !SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2) || !(w = SDL_CreateWindow("bv-test", 800, 600, SDL_WINDOW_FULLSCREEN | SDL_WINDOW_OPENGL))) { printf("window: %s\n", SDL_GetError()); return 1; }
  for (int i = 0; i < 4; i++) { show(w, 0.2f); drain(250); }
  bv_stream_config cfg = { .target_kind = BV_TARGET_DESKTOP, .codecs = BV_CODEC_H264 | BV_CODEC_HEVC, .max_fps = 60 }; int r;
  for (int i = 0; (r = bv_host_stream_start(&cfg, &s)) == BV_E_PERMISSION && i < 600; i++) drain(100);
  if (r < 0) return fail("start");
  bv_input mid = { .type = BV_IN_MOVE, .x = 32768, .y = 32768 }; bv_host_input(s, &mid, 1); drain(500);
  /* click into the game, as a person would: some desktops don't let new windows take the focus */
  mid.type = BV_IN_BUTTON; mid.code = 1; mid.value = 1; bv_host_input(s, &mid, 1); mid.value = 0; bv_host_input(s, &mid, 1); drain(400);
  if (!SDL_GetKeyboardFocus()) { SDL_RaiseWindow(w); drain(300); }
  printf("     focus %s\n", SDL_GetKeyboardFocus() ? "yes" : "no");
  CHECK(SDL_SetWindowRelativeMouseMode(w, true), "%s: the game locks the pointer", SDL_GetCurrentVideoDriver()); drain(300);
  zero(); look(37, -11, 100);
  CHECK(fabs(sx - 3700) < 2 && fabs(sy + 1100) < 2, "100 steps of 37,-11 turn the view 3700,-1100, past every screen edge: got %.1f,%.1f in %d events", sx, sy, moves);
  zero(); look(-1, 1, 200); CHECK(fabs(sx + 200) < 2 && fabs(sy - 200) < 2, "200 single steps back: got %.1f,%.1f", sx, sy);
  zero(); look(0.25, 0, 200); CHECK(fabs(sx - 50) < 2, "200 quarter steps add up to 50: got %.1f", sx);
  zero(); look(400, 0, 1); CHECK(fabs(sx - 400) < 2, "one fast flick of 400: got %.1f", sx);
  bv_input b = { .type = BV_IN_BUTTON, .code = 1, .value = 1, .flags = BV_IN_NO_POS };
  zero(); bv_host_input(s, &b, 1); drain(100); b.value = 0; bv_host_input(s, &b, 1); drain(200);
  CHECK(downs == 1 && ups == 1 && !sx && !sy, "a click doesn't turn the view: %d down, %d up, moved %.1f,%.1f", downs, ups, sx, sy);
  b.value = 1; bv_host_input(s, &b, 1); drain(100); zero(); bv_input all = { .type = BV_IN_RELEASE_ALL }; bv_host_input(s, &all, 1); drain(200);
  CHECK(ups == 1 && !sx && !sy, "release all lets go of the button without turning the view");
  bv_host_stream_stop(s); bv_host_close(); printf("%d failed\n", bad); return bad != 0;
}
