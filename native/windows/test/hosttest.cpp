// Captures this desktop through bv_host_* and prints timings. Test machines only: it can move the pointer.
//   hosttest SECONDS [OUT.h264] [input|rel|hold|locks] [MONITOR [X]]
#include "../common.h"
#include <stdlib.h>

static uint64_t enc[20000], age[20000];
static int cmp(const void *a, const void *b) { uint64_t x = *(uint64_t *)a, y = *(uint64_t *)b; return x < y ? -1 : x > y; }
static void err(const char *what, int32_t r) { uint8_t m[256]; int k = bv_last_error(m, 256); printf("%s -> %d %.*s\n", what, r, k > 0 ? k : 0, m); }
static double cpu_ms() {
  FILETIME x, y, k, u;
  GetProcessTimes(GetCurrentProcess(), &x, &y, &k, &u);
  return (k.dwLowDateTime + k.dwHighDateTime * 4294967296.0 + u.dwLowDateTime + u.dwHighDateTime * 4294967296.0) / 1e4;
}

// What a game sees: raw mouse input, plus buttons and keys
static LONG raw_x, raw_y, raw_n, raw_down, raw_up, key_down, key_up;
static LRESULT CALLBACK raw_proc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
  if (m == WM_INPUT) {
    RAWINPUT in; UINT n = sizeof in;
    if (GetRawInputData((HRAWINPUT)lp, RID_INPUT, &in, &n, sizeof(RAWINPUTHEADER)) != (UINT)-1) {
      if (in.header.dwType == RIM_TYPEMOUSE) {
        if (!(in.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) { raw_x += in.data.mouse.lLastX; raw_y += in.data.mouse.lLastY; }
        else raw_n += 1000000; // a game would see a jump
        raw_n++;
        raw_down += !!(in.data.mouse.usButtonFlags & RI_MOUSE_LEFT_BUTTON_DOWN); raw_up += !!(in.data.mouse.usButtonFlags & RI_MOUSE_LEFT_BUTTON_UP);
      } else if (in.header.dwType == RIM_TYPEKEYBOARD) (in.data.keyboard.Flags & RI_KEY_BREAK ? key_up : key_down)++;
    }
  }
  return DefWindowProcW(w, m, wp, lp);
}
static void pump(DWORD ms) {
  for (uint64_t end = GetTickCount64() + ms; GetTickCount64() < end; Sleep(1))
    for (MSG m; PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE);) DispatchMessageW(&m);
}
static int check(const char *what, long long got, long long want) {
  printf("%-46s got %lld want %lld %s\n", what, got, want, got == want ? "ok" : "BAD");
  return got != want;
}
static void send(uint64_t s, uint32_t type, uint32_t code, int32_t x, int32_t y, int32_t value, uint32_t flags) {
  bv_input e = {}; e.type = type; e.code = code; e.x = x; e.y = y; e.value = value; e.flags = flags;
  int32_t r = bv_host_input(s, &e, 1);
  if (r < 0) err("input", r);
}
static int rel_test(uint64_t s) {
  WNDCLASSW k = {}; k.lpfnWndProc = raw_proc; k.lpszClassName = L"bvraw"; RegisterClassW(&k);
  HWND w = CreateWindowW(L"bvraw", L"raw", 0, 0, 0, 1, 1, HWND_MESSAGE, nullptr, nullptr, nullptr);
  RAWINPUTDEVICE d[2] = {{1, 2, RIDEV_INPUTSINK, w}, {1, 6, RIDEV_INPUTSINK, w}};
  if (!RegisterRawInputDevices(d, 2, sizeof d[0])) { printf("no raw input\n"); return 1; }
  int bad = check("host says it takes relative input", bv_host_features(s) & BV_FEATURE_RELATIVE, BV_FEATURE_RELATIVE);
  int params[3] = {}; SystemParametersInfoW(SPI_GETMOUSE, 0, params, 0);
  printf("pointer acceleration %d\n", params[2]);
  send(s, BV_IN_MOVE, 0, 32768, 32768, 0, 0); pump(200); raw_x = raw_y = raw_n = 0;
  for (int i = 0; i < 100; i++) { send(s, BV_IN_REL_MOVE, 0, 30 * 65536, -7 * 65536, 0, 0); pump(4); }
  pump(200); bad += check("fast: 100 moves of 30, x", raw_x, 3000); bad += check("fast: 100 moves of -7, y", raw_y, -700); bad += check("no absolute jumps", raw_n, 100);
  raw_x = raw_y = 0;
  for (int i = 0; i < 100; i++) { send(s, BV_IN_REL_MOVE, 0, 16384, -16384, 0, 0); pump(2); }
  pump(200); bad += check("slow: 100 moves of a quarter, x", raw_x, 25); bad += check("slow: 100 moves of a quarter, y", raw_y, -25);
  send(s, BV_IN_MOVE, 0, 32768, 32768, 0, 0); pump(200);
  POINT p, q; GetCursorPos(&p); raw_n = raw_down = raw_up = 0;
  send(s, BV_IN_BUTTON, 1, 0, 0, 1, BV_IN_NO_POS); pump(100); GetCursorPos(&q);
  bad += check("click without a position: pointer moved by", labs(p.x - q.x) + labs(p.y - q.y), 0); bad += check("left button down", raw_down, 1);
  key_down = key_up = 0;
  send(s, BV_IN_KEY, 0x69, 0, 0, 1, 0); pump(100); bad += check("F14 down", key_down, 1); // F14 does nothing on a normal desktop
  bad += check("still held: button ups + key ups", raw_up + key_up, 0);
  send(s, BV_IN_RELEASE_ALL, 0, 0, 0, 0, 0); pump(100);
  bad += check("release all: left button up", raw_up, 1); bad += check("release all: F14 up", key_up, 1);
  key_down = key_up = 0; send(s, BV_IN_KEY, 0x69, 0, 0, 2, 0); pump(100); bad += check("late repeat after release: key downs", key_down, 0);
  printf("relative %s\n", bad ? "FAIL" : "PASS");
  return bad;
}

// Another program's view of the locks: the state of a fresh process can't be out of date.
static int locks_seen() {
  wchar_t me[MAX_PATH], cmd[MAX_PATH + 16]; GetModuleFileNameW(nullptr, me, MAX_PATH); swprintf(cmd, MAX_PATH + 16, L"\"%ls\" lockstate", me);
  STARTUPINFOW si = {}; si.cb = sizeof si; PROCESS_INFORMATION p = {}; DWORD r = 99;
  if (!CreateProcessW(nullptr, cmd, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &p)) return 99;
  WaitForSingleObject(p.hProcess, 5000); GetExitCodeProcess(p.hProcess, &r); CloseHandle(p.hThread); CloseHandle(p.hProcess);
  return (int)r;
}
static int lock_test(uint64_t s) { // leaves the locks as it found them. Waits longer than the host trusts its own count
  int was = locks_seen(), bad = 0; const int C = BV_LOCK_CAPS, N = BV_LOCK_NUM;
  auto step = [&](const char *what, uint32_t type, uint32_t code, int32_t value, int want) { send(s, type, code, 0, 0, value, 0); Sleep(600); bad += check(what, locks_seen(), want); };
  for (int i = 0; i < 2; i++) { // no message loop here, as in the real host
    step("viewer with both off", BV_IN_LOCKS, 0, C | N, 0);
    step("Caps Lock pressed", BV_IN_KEY, 0x39, 1, C); step("and let go", BV_IN_KEY, 0x39, 0, C);
    step("told it's on", BV_IN_LOCKS, C, C | N, C);
    step("told both are on", BV_IN_LOCKS, C | N, C | N, C | N);
    step("the viewer left", BV_IN_RELEASE_ALL, 0, 0, was);
  }
  step("Caps Lock pressed, no state sent", BV_IN_KEY, 0x39, 1, was ^ C); step("the viewer left", BV_IN_RELEASE_ALL, 0, 0, was);
  printf("locks %s\n", bad ? "FAIL" : "PASS");
  return bad;
}

int main(int c, char **v) {
  if (c > 1 && !strcmp(v[1], "lockstate")) return (GetKeyState(VK_CAPITAL) & 1 ? BV_LOCK_CAPS : 0) | (GetKeyState(VK_NUMLOCK) & 1 ? BV_LOCK_NUM : 0);
  int secs = c > 1 ? atoi(v[1]) : 5;
  FILE *out = c > 2 && strcmp(v[2], "-") ? fopen(v[2], "wb") : nullptr;
  int32_t r = bv_host_open();
  if (r < 0) { err("open", r); return 1; }
  static uint8_t js[8192];
  r = bv_host_sessions(js, sizeof js);
  printf("sessions %.*s\n", r > 0 ? r : 0, js);
  r = bv_host_presence((const uint8_t *)"Test laptop", 11);
  if (r < 0) err("presence", r);
  bv_stream_config cfg = {};
  cfg.codecs = BV_CODEC_H264;
  if (c > 4) { cfg.target_kind = BV_TARGET_MONITOR; cfg.target_id = atoi(v[4]); } // the session list has the ids
  uint64_t s = 0;
  r = bv_host_stream_start(&cfg, &s);
  if (r < 0) { err("start", r); return 1; }

  if (c > 3 && !strcmp(v[3], "input")) { // every corner and the middle must land on the exact pixel
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    MONITORINFO m = {}; m.cbSize = sizeof m; POINT o = {0, 0}, far_off = {c > 5 ? atoi(v[5]) : 0, 100}; // a point on the streamed monitor
    GetMonitorInfoW(MonitorFromPoint(c > 5 ? far_off : o, MONITOR_DEFAULTTONEAREST), &m);
    int X = m.rcMonitor.left, Y = m.rcMonitor.top, W = m.rcMonitor.right - X, H = m.rcMonitor.bottom - Y, bad = 0;
    int pts[5][2] = {{0, 0}, {W - 1, 0}, {0, H - 1}, {W - 1, H - 1}, {W / 2, H / 2}};
    for (auto &p : pts) {
      bv_input e = {BV_IN_MOVE, 0, (int32_t)((int64_t)p[0] * 65535 / (W - 1)), (int32_t)((int64_t)p[1] * 65535 / (H - 1)), 0, 0};
      r = bv_host_input(s, &e, 1);
      if (r < 0) err("input", r);
      Sleep(50);
      POINT q = {-1, -1};
      GetCursorPos(&q);
      q.x -= X; q.y -= Y;
      bool ok = abs(q.x - p[0]) <= 1 && abs(q.y - p[1]) <= 1;
      bad += !ok;
      printf("move want %d,%d got %ld,%ld %s\n", p[0], p[1], q.x, q.y, ok ? "ok" : "BAD");
    }
    printf("input %s\n", bad ? "FAIL" : "PASS");
  }

  if (c > 3 && !strcmp(v[3], "locks")) { int bad = lock_test(s); bv_host_stream_stop(s); bv_host_close(); return bad; }
  if (c > 3 && !strcmp(v[3], "rel")) {
    rel_test(s);
    // hold a button and a key, then drop the stream: the host has to let go by itself
    send(s, BV_IN_BUTTON, 1, 0, 0, 1, BV_IN_NO_POS); send(s, BV_IN_KEY, 0x69, 0, 0, 1, 0); pump(200);
    raw_up = key_up = 0; bv_host_stream_stop(s); pump(300);
    int bad = check("stream stopped: left button up", raw_up, 1) + check("stream stopped: F14 up", key_up, 1);
    printf("stop %s\n", bad ? "FAIL" : "PASS");
    bv_host_close();
    return bad;
  }

  if (c > 3 && !strcmp(v[3], "hold")) { // to be killed meanwhile
    send(s, BV_IN_BUTTON, 5, 0, 0, 1, BV_IN_NO_POS); send(s, BV_IN_KEY, 0x69, 0, 0, 1, 0); send(s, BV_IN_KEY, 0x1a, 0, 0, 1, 0); send(s, BV_IN_KEY, 0xe5, 0, 0, 1, 0); send(s, BV_IN_KEY, 0xe4, 0, 0, 1, 0); // also W, right Shift, right Ctrl
    printf("holding\n"); fflush(stdout);
  }

  static uint8_t buf[8 << 20];
  uint32_t n = 0, keys = 0;
  uint64_t bytes = 0, end = GetTickCount64() + (uint64_t)secs * 1000;
  double c0 = cpu_ms();
  bv_frame f = {};
  while (GetTickCount64() < end) {
    r = bv_host_stream_next(s, 250, &f, buf, sizeof buf);
    if (r < 0) { err("next", r); if (r != BV_E_AGAIN) break; continue; }
    if (!r) continue;
    if (n < 20000) { enc[n] = f.encode_ns; age[n] = bvw_now_ns() - f.capture_ns; n++; }
    keys += f.flags & BV_FRAME_KEY;
    bytes += (uint64_t)r;
    if (out) fwrite(buf, 1, (size_t)r, out);
  }
  printf("frames %u keys %u bytes %llu size %ux%u\n", n, keys, (unsigned long long)bytes, f.width, f.height);
  printf("cpu ms over %d s: %.0f\n", secs, cpu_ms() - c0);
  if (n) {
    qsort(enc, n, 8, cmp); qsort(age, n, 8, cmp);
    printf("encode ms   p50 %.2f p95 %.2f max %.2f\n", enc[n / 2] / 1e6, enc[n * 95 / 100] / 1e6, enc[n - 1] / 1e6);
    printf("capture-to-bytes ms p50 %.2f p95 %.2f max %.2f\n", age[n / 2] / 1e6, age[n * 95 / 100] / 1e6, age[n - 1] / 1e6);
  }
  if (out) fclose(out);
  printf("stop %d\n", bv_host_stream_stop(s));
  bv_host_close();
  return 0;
}
