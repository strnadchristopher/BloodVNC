/* The viewer's mouse capture on an isolated desktop. This process is also the person at the desk: it moves the mouse and
 * types through the host side. usage: capture_test [hang | other] */
#include "bloodvnc.h"
#include <SDL3/SDL.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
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
static uint64_t v; static double sx, sy; static int abs_moves, rel_moves, pos_buttons, free_buttons, released, on, why, letter, hot, up;
static void zero(void) { sx = sy = 0; abs_moves = rel_moves = pos_buttons = free_buttons = released = letter = hot = up = 0; on = why = -1; }
static void drain(int ms) {
  bv_event e[64];
  for (Uint64 end = SDL_GetTicks() + (Uint64)ms; SDL_GetTicks() < end;) for (int i = 0, n = bv_view_poll(v, 10, e, 64); i < n; i++) {
    if (e[i].type == BV_EV_CAPTURE) { on = e[i].a; why = e[i].b; } else if (e[i].type == BV_EV_HOTKEY) hot = e[i].a;
    if (e[i].type != BV_EV_INPUT) continue;
    const bv_input *q = &e[i].input;
    if (q->type == BV_IN_MOVE) abs_moves++;
    else if (q->type == BV_IN_REL_MOVE) { rel_moves++; sx += q->x / 65536.0; sy += q->y / 65536.0; }
    else if (q->type == BV_IN_BUTTON) { if (q->flags & BV_IN_NO_POS) free_buttons++; else pos_buttons++; }
    else if (q->type == BV_IN_RELEASE_ALL) released++;
    else if (q->type == BV_IN_KEY && q->code == 29) letter++;
    else if (q->type == BV_IN_KEY && !q->value) up++;
  }
}
static void act(bv_input e) { if (bv_host_input(0, &e, 1) < 0) { fail("input"); bad++; } drain(15); }
static void key(int k, int down) { act((bv_input){ .type = BV_IN_KEY, .code = (uint32_t)k, .value = down }); }
static void chord(int k) { static const int m[] = { 0xe0, 0xe2, 0xe1 }; for (int i = 0; i < 3; i++) key(m[i], 1); key(k, 1); key(k, 0); for (int i = 0; i < 3; i++) key(m[i], 0); drain(150); }
static void look(int dx, int dy, int n) { for (int i = 0; i < n; i++) act((bv_input){ .type = BV_IN_REL_MOVE, .x = dx * 65536, .y = dy * 65536 }); drain(200); }
static int grab(void) { zero(); int r = bv_view_set(v, BV_VIEW_GRAB_KEYS | BV_VIEW_CAPTURE); drain(300); return r; }
static int other(void) { /* a second program that comes to the front for a moment */
  SDL_Window *o = NULL; if (!SDL_Init(SDL_INIT_VIDEO) || !SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES) || !SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2) || !(o = SDL_CreateWindow("other", 300, 200, SDL_WINDOW_OPENGL))) return 1;
  for (int i = 0; i < 15; i++) { show(o, 0.6f); if (!i) SDL_RaiseWindow(o); SDL_Event e; while (SDL_PollEvent(&e)) {} SDL_Delay(100); }
  return 0;
}
int main(int argc, char **argv) {
  if (argc > 1 && !strcmp(argv[1], "other")) return other();
  if (bv_host_open() < 0) return fail("open the person's side");
  bv_view_config cfg = { .width = 1000, .height = 700, .codec = BV_CODEC_H264, .flags = BV_VIEW_GRAB_KEYS };
  if (bv_view_open(&cfg, (const uint8_t *)"capture", 7, &v) < 0) return fail("view");
  drain(800); look(-9000, 9000, 1); look(500, -350, 1); /* the top left corner opens GNOME's overview */ act((bv_input){ .type = BV_IN_BUTTON, .code = 1, .value = 1, .flags = BV_IN_NO_POS }); act((bv_input){ .type = BV_IN_BUTTON, .code = 1, .flags = BV_IN_NO_POS });
  key(0xe1, 1); key(0xe1, 0); drain(300);
  if (argc > 1) { int r = grab(); printf("%s, now hanging\n", r < 0 ? "not captured" : "captured"); fflush(stdout); if (r < 0) return fail("capture"); sleep(20); puts("FAIL still running"); return 1; }
  zero(); look(5, 5, 10); CHECK(abs_moves > 0 && !rel_moves, "%s, not captured: moves are positions", SDL_GetCurrentVideoDriver());
  int ww, wh; SDL_GetWindowSize(SDL_GetWindows(NULL)[0], &ww, &wh); float px = ww / 2.f, py = wh / 2.f; int r = grab(); if (r < 0) fail("capture");
  CHECK(r == 0 && on == 1, "capture starts"); CHECK(!SDL_CursorVisible() || SDL_GetWindowRelativeMouseMode(SDL_GetWindows(NULL)[0]), "the local pointer is locked");
  zero(); look(40, -20, 100); CHECK(!abs_moves && fabs(sx - 4000) < 2 && fabs(sy + 2000) < 2, "looking around 4000,-2000, far past the window: got %.1f,%.1f, %d positions", sx, sy, abs_moves);
  act((bv_input){ .type = BV_IN_BUTTON, .code = 1, .value = 1, .flags = BV_IN_NO_POS }); key(26, 1); drain(100);
  CHECK(free_buttons == 1 && !pos_buttons, "a click carries no position");
  zero(); chord(29); CHECK(on == 0 && why == 1 && released == 1 && !up, "Ctrl+Alt+Shift+Z frees the mouse and lets go of held W and button once, with no stray key releases (%d, %d)", released, up); CHECK(!letter, "the Z never goes to the host"); CHECK(!hot, "one press doesn't start capture again");
  zero(); act((bv_input){ .type = BV_IN_BUTTON, .code = 1, .flags = BV_IN_NO_POS }); key(26, 0); CHECK(!up && !pos_buttons && !free_buttons, "letting go of them for real sends nothing more");
  drain(200); float x, y; SDL_GetMouseState(&x, &y); zero(); look(3, 3, 10); CHECK(!abs_moves && !rel_moves, "after release from a hidden pointer, moving sends nothing that could jerk the game");
  act((bv_input){ .type = BV_IN_BUTTON, .code = 1, .value = 1, .flags = BV_IN_NO_POS }); act((bv_input){ .type = BV_IN_BUTTON, .code = 1, .flags = BV_IN_NO_POS }); CHECK(pos_buttons == 2, "a click goes through with its position"); zero(); look(3, 3, 10); CHECK(abs_moves > 0 && !rel_moves, "and then moves are positions again"); CHECK(fabsf(x - px) < 4 && fabsf(y - py) < 4, "the pointer is in the middle: %.0f,%.0f, want %.0f,%.0f", x, y, px, py);
  zero(); chord(29); CHECK(hot == 4 && !letter, "the same shortcut asks to start capture");
  { static uint32_t red[24 * 24]; for (int i = 0; i < 24 * 24; i++) red[i] = 0xffff0000;
    bv_cursor c = { .serial = 1, .x = 16384, .y = 16384, .visible = 1, .width = 24, .height = 24 }; bv_view_cursor(v, &c, (uint8_t *)red, sizeof red); grab();
    c.x = 49152; bv_view_cursor(v, &c, NULL, 0); drain(100); look(9, 9, 5); chord(29); drain(200); SDL_GetMouseState(&x, &y);
    CHECK(fabsf(x - ww * .75f) < 4 && fabsf(y - wh * .25f) < 4, "with the host's pointer showing, ours comes back on top of it: %.0f,%.0f in %dx%d", x, y, ww, wh); }
  grab(); zero(); chord(5); CHECK(on == 0 && hot == 1, "opening the bar frees the mouse"); 
  grab(); zero(); chord(9); CHECK(on == -1 && hot == 2, "full screen keeps the mouse captured");
  zero(); chord(20); CHECK(on == 0 && hot == 3, "disconnect frees the mouse");
  grab(); zero(); bv_view_set(v, BV_VIEW_GRAB_KEYS); drain(100); CHECK(on == 0 && why == 4, "the app can end it");
  grab(); zero(); r = bv_view_set(v, BV_VIEW_GRAB_KEYS | BV_VIEW_CAPTURE | BV_VIEW_FULLSCREEN); drain(500); look(10, 0, 50); CHECK(r == 0 && on == -1 && fabs(sx - 500) < 2, "entering full screen while captured keeps looking: %.1f", sx);
  bv_view_set(v, BV_VIEW_GRAB_KEYS | BV_VIEW_CAPTURE); drain(500);
  zero(); pid_t kid = fork(); if (!kid) { execl("/proc/self/exe", argv[0], "other", NULL); _exit(1); } drain(1000);
  CHECK(on == 0 && why == 2 && released >= 1, "another window coming to the front frees the mouse: %d, %d", on, why);
  r = bv_view_set(v, BV_VIEW_GRAB_KEYS | BV_VIEW_CAPTURE); CHECK(r == BV_E_AGAIN, "capture refuses to start in the background: %d", r);
  waitpid(kid, NULL, 0); drain(300); zero(); if (!strcmp(SDL_GetCurrentVideoDriver(), "x11")) SDL_RaiseWindow(SDL_GetWindows(NULL)[0]); /* no window manager there */ drain(500); CHECK(on == -1, "coming back doesn't capture by itself");
  r = grab(); CHECK(r == 0 && on == 1, "and it can be started again");
  CHECK(bv_view_close(v) == 0, "closing while captured"); bv_host_close(); printf("%d failed\n", bad); return bad != 0;
}
