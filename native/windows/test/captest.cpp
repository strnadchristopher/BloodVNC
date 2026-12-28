// Opens an empty view and prints what a captured mouse and keyboard send. Steer it by writing a letter to cap.cmd:
//   c capture, u let go, f full screen, w window, h stop polling for 4 s, a raise UAC, q quit
#include "../common.h"
#include <shellapi.h>
#include <stdlib.h>

static void state(const char *when) {
  RECT k; GetClipCursor(&k);
  POINT p; GetCursorPos(&p);
  CURSORINFO ci = {sizeof ci}; GetCursorInfo(&ci);
  printf("%s: clip %ldx%ld, pointer %ld,%ld shown %d, held:", when, k.right - k.left, k.bottom - k.top, p.x, p.y, ci.flags == CURSOR_SHOWING && ci.hCursor);
  for (int i = 1; i < 255; i++) if (GetAsyncKeyState(i) < 0) printf(" %02x", i);
  printf("\n");
}

int main(int argc, char **) {
  if (argc > 1) { state("now"); return 0; }
  bv_view_config cfg = {900, 600, 1, 0, {}};
  uint64_t view;
  if (bv_view_open(&cfg, (const uint8_t *)"Capture test", 12, &view) < 0) return 1;
  uint32_t flags = 0;
  long long sx = 0, sy = 0; // motion since the last line
  uint32_t moves = 0;
  uint64_t t0 = GetTickCount64(), checked = 0;
  auto at = [&] { return (unsigned)(GetTickCount64() - t0); };
  auto flush = [&] { if (moves) printf("%6u moved %lld %lld in %u\n", at(), sx, sy, moves); sx = sy = moves = 0; };
  for (;;) {
    bv_event e[64];
    int32_t n = bv_view_poll(view, 100, e, 64);
    for (int i = 0; i < n; i++) {
      if (e[i].type == BV_EV_INPUT && e[i].input.type == BV_IN_REL_MOVE) { sx += e[i].input.x / 65536; sy += e[i].input.y / 65536; moves++; continue; }
      if (e[i].type == BV_EV_INPUT && e[i].input.type == BV_IN_MOVE) continue;
      flush();
      if (e[i].type == BV_EV_INPUT) printf("%6u input %u code 0x%x x %d y %d value %d flags %u\n", at(), e[i].input.type, e[i].input.code, e[i].input.x, e[i].input.y, e[i].input.value, e[i].input.flags);
      else printf("%6u event %u %d %d %d\n", at(), e[i].type, e[i].a, e[i].b, e[i].c);
      if (e[i].type == BV_EV_CAPTURE && !e[i].a) flags &= ~BV_VIEW_CAPTURE;
      if (e[i].type == BV_EV_CLOSE) return 0;
    }
    if (GetTickCount64() - checked < 150) { fflush(stdout); continue; }
    checked = GetTickCount64();
    flush();
    if (FILE *f = fopen("cap.cmd", "rb")) {
      int c = fgetc(f);
      fclose(f);
      DeleteFileA("cap.cmd");
      if (c == 'q') break;
      if (c == 'a') { // ask for administrator rights, from the window in front
        CloseHandle(CreateThread(nullptr, 0, [](void *) -> DWORD { ShellExecuteW(nullptr, L"runas", L"cmd.exe", L"/c exit", nullptr, SW_HIDE); return 0; }, nullptr, 0, nullptr));
        printf("%6u asked for UAC\n", at()); fflush(stdout); continue;
      }
      if (c == 'h') { printf("%6u hang\n", at()); fflush(stdout); Sleep(4000); printf("%6u back\n", at()); continue; }
      if (c == 'c') flags |= BV_VIEW_CAPTURE;
      if (c == 'u') flags &= ~BV_VIEW_CAPTURE;
      if (c == 'f') flags |= BV_VIEW_FULLSCREEN;
      if (c == 'w') flags &= ~BV_VIEW_FULLSCREEN;
      int32_t r = bv_view_set(view, flags);
      RECT k; GetClipCursor(&k); POINT p; GetCursorPos(&p);
      printf("%6u set '%c' -> %d, clip %ldx%ld, pointer %ld,%ld\n", at(), c, r, k.right - k.left, k.bottom - k.top, p.x, p.y);
    }
    fflush(stdout);
  }
  bv_view_close(view);
  state("closed");
  return 0;
}
