// Tray icon, start at sign-in, clipboard text and the private data folder.
#include "common.h"
#include <shellapi.h>
#include <shlobj.h>
#include <aclapi.h>
#include <sddl.h>
#include <stdlib.h>

namespace {

constexpr UINT WM_BV_TRAY = WM_APP + 10;
constexpr int kItems = 32;

struct Tray {
  HWND hwnd;
  NOTIFYICONDATAW nid;
  UINT taskbar_created;
  int32_t chosen;
  struct { int32_t id; wchar_t text[128]; bool disabled, checked; } items[kItems];
  int count;
  bool connected;
  int icon; // the one showing
} g_tray;

// ---- Just enough JSON for bv_shell_tray_set ---------------------------------------------------

struct Json {
  const uint8_t *p, *end;
  void ws() { while (p < end && (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')) p++; }
  bool eat(char c) { ws(); if (p < end && *p == c) { p++; return true; } return false; }
  int hex4() {
    if (end - p < 4) return -1;
    int v = 0;
    for (int i = 0; i < 4; i++) {
      int c = p[i], d = c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10 : -1;
      if (d < 0) return -1;
      v = v << 4 | d;
    }
    p += 4;
    return v;
  }
  bool str(wchar_t *out, int cap) { // truncates to cap
    if (!eat('"')) return false;
    int n = 0;
    auto put = [&](wchar_t c) { if (out && n < cap - 1) out[n++] = c; };
    while (p < end && *p != '"') {
      if (*p == '\\') {
        if (++p >= end) return false;
        int c = *p++;
        if (c == 'u') { int u = hex4(); if (u < 0) return false; put((wchar_t)u); }
        else put(c == 'n' ? L'\n' : c == 't' ? L'\t' : c == 'r' ? L'\r' : c == 'b' ? L'\b' : c == 'f' ? L'\f' : (wchar_t)c);
        continue;
      }
      const uint8_t *s = p++;
      while (p < end && (*p & 0xc0) == 0x80) p++;
      wchar_t w[3];
      int k = MultiByteToWideChar(CP_UTF8, 0, (const char *)s, (int)(p - s), w, 3);
      for (int i = 0; i < k; i++) put(w[i]);
    }
    if (out && cap) out[n] = 0;
    return eat('"');
  }
  bool num(int64_t *out) {
    ws();
    bool neg = p < end && *p == '-';
    if (neg) p++;
    if (p >= end || *p < '0' || *p > '9') return false;
    int64_t v = 0;
    while (p < end && *p >= '0' && *p <= '9' && v < 1000000000000ll) v = v * 10 + (*p++ - '0');
    *out = neg ? -v : v;
    return true;
  }
  bool word(const char *w) { ws(); size_t n = strlen(w); if ((size_t)(end - p) >= n && !memcmp(p, w, n)) { p += n; return true; } return false; }
  bool skip(int depth = 0) {
    ws();
    if (depth > 16 || p >= end) return false;
    if (*p == '"') return str(nullptr, 0);
    if (*p == '{' || *p == '[') {
      char close = *p == '{' ? '}' : ']';
      bool obj = *p++ == '{';
      if (eat(close)) return true;
      do { if (obj && (!str(nullptr, 0) || !eat(':'))) return false; if (!skip(depth + 1)) return false; } while (eat(','));
      return eat(close);
    }
    int64_t n;
    return word("true") || word("false") || word("null") || num(&n);
  }
};

void show_menu() {
  HMENU m = CreatePopupMenu();
  for (int i = 0; i < g_tray.count; i++) {
    auto &it = g_tray.items[i];
    if (!it.id) AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    else AppendMenuW(m, MF_STRING | (it.disabled ? MF_GRAYED : 0) | (it.checked ? MF_CHECKED : 0), (UINT_PTR)it.id, it.text);
  }
  POINT p;
  GetCursorPos(&p);
  SetForegroundWindow(g_tray.hwnd); // so the menu closes when the person clicks elsewhere
  int id = TrackPopupMenuEx(m, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, p.x, p.y, g_tray.hwnd, nullptr);
  PostMessageW(g_tray.hwnd, WM_NULL, 0, 0);
  DestroyMenu(m);
  if (id > 0) g_tray.chosen = id;
}

void tray_icon() { // the taskbar's colour, not the apps', decides which one can be seen
  DWORD light = 0, n = sizeof light;
  RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"SystemUsesLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &n);
  int size = GetSystemMetricsForDpi(SM_CXSMICON, GetDpiForSystem()), id = BVW_ICON_TRAY + (light ? 1 : 0) + (g_tray.connected ? 2 : 0);
  if (id == g_tray.icon) return;
  HICON old = g_tray.nid.hIcon;
  g_tray.nid.hIcon = bvw_icon(id, size);
  if (g_tray.icon) Shell_NotifyIconW(NIM_MODIFY, &g_tray.nid);
  g_tray.icon = id;
  if (old) DestroyIcon(old);
}

void tray_add() {
  Shell_NotifyIconW(NIM_ADD, &g_tray.nid);
  g_tray.nid.uVersion = NOTIFYICON_VERSION_4;
  Shell_NotifyIconW(NIM_SETVERSION, &g_tray.nid);
}

LRESULT CALLBACK tray_proc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
  if (m == WM_BV_TRAY) {
    UINT e = LOWORD(lp);
    if (e == NIN_SELECT || e == NIN_KEYSELECT) g_tray.chosen = BV_TRAY_ACTIVATE;
    else if (e == WM_CONTEXTMENU) show_menu();
    return 0;
  }
  if (m == g_tray.taskbar_created && m) { tray_add(); return 0; } // Explorer restarted
  if (m == WM_SETTINGCHANGE) tray_icon(); // light or dark
  return DefWindowProcW(h, m, wp, lp);
}

// ---- Clipboard ----------------------------------------------------------------------------------

struct Clip {
  SRWLOCK lock;
  HANDLE changed;
  HWND hwnd;
  uint32_t own_seq;
  bool pending;
} g_clip = {SRWLOCK_INIT};
INIT_ONCE g_clip_once = INIT_ONCE_STATIC_INIT;

LRESULT CALLBACK clip_proc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
  if (m == WM_CLIPBOARDUPDATE) {
    Lock l(g_clip.lock);
    if (GetClipboardSequenceNumber() != g_clip.own_seq) { g_clip.pending = true; SetEvent(g_clip.changed); }
    return 0;
  }
  return DefWindowProcW(h, m, wp, lp);
}

DWORD WINAPI clip_main(void *ready) {
  WNDCLASSEXW wc = {sizeof wc};
  wc.lpfnWndProc = clip_proc; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"BloodVNC.Clipboard";
  RegisterClassExW(&wc);
  g_clip.hwnd = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
  if (g_clip.hwnd) AddClipboardFormatListener(g_clip.hwnd);
  SetEvent((HANDLE)ready);
  MSG m;
  while (GetMessageW(&m, nullptr, 0, 0) > 0) DispatchMessageW(&m);
  return 0;
}

BOOL CALLBACK clip_start(PINIT_ONCE, PVOID, PVOID *) {
  g_clip.changed = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  HANDLE t = CreateThread(nullptr, 64 << 10, clip_main, ready, 0, nullptr);
  if (t) { WaitForSingleObject(ready, 2000); CloseHandle(t); }
  CloseHandle(ready);
  return TRUE;
}

bool clip_open() { // another program may hold it for a moment
  for (int i = 0; i < 20; i++) { if (OpenClipboard(g_clip.hwnd)) return true; Sleep(5); }
  return false;
}

const wchar_t kRun[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";

} // namespace

extern "C" int32_t bv_shell_tray_open(const uint8_t *title, size_t len) {
  if (g_tray.hwnd) return 0;
  // Under the service we are LocalSystem. A menu there could start programs with full control of the PC.
  if (bvw_is_system()) return bvw_fail(BV_E_UNSUPPORTED, "the service has no tray icon; the app shows its own");
  WNDCLASSEXW wc = {sizeof wc};
  wc.lpfnWndProc = tray_proc; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"BloodVNC.Tray";
  RegisterClassExW(&wc);
  g_tray.taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  g_tray.hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, L"BloodVNC", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, wc.hInstance, nullptr);
  if (!g_tray.hwnd) return bvw_fail(BV_E_FAIL, "could not create the tray window", HRESULT_FROM_WIN32(GetLastError()));
  NOTIFYICONDATAW &n = g_tray.nid;
  n = {};
  n.cbSize = sizeof n; n.hWnd = g_tray.hwnd; n.uID = 1; n.uCallbackMessage = WM_BV_TRAY;
  n.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP | NIF_SHOWTIP;
  tray_icon();
  bvw_wide(title, len < 127 ? len : 127, n.szTip, 128);
  tray_add();
  return 0;
}

extern "C" int32_t bv_shell_tray_set(const uint8_t *json, size_t len) {
  if (!g_tray.hwnd) return bvw_fail(BV_E_INVALID, "the tray is closed");
  Json j = {json, json + len};
  static decltype(g_tray.items) items;
  int count = 0;
  bool connected = false;
  wchar_t key[32], status[32];
  if (!j.eat('{')) return bvw_fail(BV_E_INVALID, "bad tray JSON");
  if (!j.eat('}')) {
    do {
      if (!j.str(key, 32) || !j.eat(':')) return bvw_fail(BV_E_INVALID, "bad tray JSON");
      if (!wcscmp(key, L"status")) {
        if (!j.str(status, 32)) return bvw_fail(BV_E_INVALID, "bad tray JSON");
        connected = !wcscmp(status, L"connected");
        continue;
      }
      if (wcscmp(key, L"items") || !j.eat('[')) { if (!j.skip()) return bvw_fail(BV_E_INVALID, "bad tray JSON"); continue; }
      if (j.eat(']')) continue;
      do {
        auto it = items[count < kItems ? count : kItems - 1];
        it = {};
        if (!j.eat('{')) return bvw_fail(BV_E_INVALID, "bad tray JSON");
        if (!j.eat('}')) {
          do {
            int64_t n = 0;
            if (!j.str(key, 32) || !j.eat(':')) return bvw_fail(BV_E_INVALID, "bad tray JSON");
            bool ok = true;
            if (!wcscmp(key, L"id")) { ok = j.num(&n); it.id = (int32_t)n; }
            else if (!wcscmp(key, L"text")) ok = j.str(it.text, 128);
            else if (!wcscmp(key, L"disabled")) { it.disabled = j.word("true"); ok = it.disabled || j.skip(); }
            else if (!wcscmp(key, L"checked")) { it.checked = j.word("true"); ok = it.checked || j.skip(); }
            else ok = j.skip();
            if (!ok) return bvw_fail(BV_E_INVALID, "bad tray JSON");
          } while (j.eat(','));
          if (!j.eat('}')) return bvw_fail(BV_E_INVALID, "bad tray JSON");
        }
        if (count < kItems) items[count++] = it;
      } while (j.eat(','));
      if (!j.eat(']')) return bvw_fail(BV_E_INVALID, "bad tray JSON");
    } while (j.eat(','));
  }
  memcpy(g_tray.items, items, sizeof items);
  g_tray.count = count;
  g_tray.connected = connected;
  tray_icon();
  return 0;
}

extern "C" int32_t bv_shell_tray_poll(uint32_t timeout_ms) {
  if (!g_tray.hwnd) return bvw_fail(BV_E_INVALID, "the tray is closed");
  uint64_t end = GetTickCount64() + timeout_ms;
  for (;;) {
    MSG m;
    while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); }
    if (g_tray.chosen) { int32_t c = g_tray.chosen; g_tray.chosen = 0; return c; }
    uint64_t now = GetTickCount64();
    if (now >= end) return 0;
    MsgWaitForMultipleObjectsEx(0, nullptr, (DWORD)(end - now), QS_ALLINPUT, MWMO_INPUTAVAILABLE);
  }
}

extern "C" int32_t bv_shell_tray_close(void) {
  if (!g_tray.hwnd) return 0;
  Shell_NotifyIconW(NIM_DELETE, &g_tray.nid);
  if (g_tray.nid.hIcon) DestroyIcon(g_tray.nid.hIcon);
  DestroyWindow(g_tray.hwnd);
  memset(&g_tray, 0, sizeof g_tray);
  return 0;
}

extern "C" int32_t bv_shell_autostart(int32_t action) {
  if (action == 1) {
    wchar_t exe[MAX_PATH], cmd[MAX_PATH + 16];
    DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (!n || n >= MAX_PATH) return bvw_fail(BV_E_FAIL, "the program's path is too long");
    int len = swprintf(cmd, MAX_PATH + 16, L"\"%ls\" host", exe);
    LSTATUS s = RegSetKeyValueW(HKEY_CURRENT_USER, kRun, L"BloodVNC", REG_SZ, cmd, (DWORD)(len + 1) * 2);
    if (s) return bvw_fail(BV_E_PERMISSION, "Windows refused to add the start-up entry", HRESULT_FROM_WIN32(s));
  } else if (action == 2) {
    LSTATUS s = RegDeleteKeyValueW(HKEY_CURRENT_USER, kRun, L"BloodVNC");
    if (s && s != ERROR_FILE_NOT_FOUND) return bvw_fail(BV_E_PERMISSION, "Windows refused to remove the start-up entry", HRESULT_FROM_WIN32(s));
  }
  return RegGetValueW(HKEY_CURRENT_USER, kRun, L"BloodVNC", RRF_RT_REG_SZ, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
}

extern "C" int32_t bv_shell_data_dir(uint8_t *buf, size_t cap) {
  PWSTR base = nullptr;
  if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_CREATE, nullptr, &base))) return bvw_fail(BV_E_FAIL, "no local data folder");
  wchar_t dir[MAX_PATH];
  int n = swprintf(dir, MAX_PATH, L"%ls\\BloodVNC", base);
  CoTaskMemFree(base);
  if (n <= 0) return bvw_fail(BV_E_FAIL, "the data folder's path is too long");
  // Only this user and the system: no inherited access.
  HANDLE tok;
  PSECURITY_DESCRIPTOR sd = nullptr;
  if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
    BYTE info[256];
    DWORD got;
    LPWSTR sid = nullptr;
    if (GetTokenInformation(tok, TokenUser, info, sizeof info, &got)) ConvertSidToStringSidW(((TOKEN_USER *)info)->User.Sid, &sid);
    CloseHandle(tok);
    if (sid) {
      wchar_t sddl[256];
      swprintf(sddl, 256, L"D:P(A;OICI;FA;;;%ls)(A;OICI;FA;;;SY)", sid);
      ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &sd, nullptr);
      LocalFree(sid);
    }
  }
  if (!sd) return bvw_fail(BV_E_FAIL, "could not make the data folder private");
  SECURITY_ATTRIBUTES sa = {sizeof sa, sd, FALSE};
  DWORD err = CreateDirectoryW(dir, &sa) ? 0 : GetLastError();
  if (err == ERROR_ALREADY_EXISTS) {
    BOOL present, dflt;
    PACL acl = nullptr;
    GetSecurityDescriptorDacl(sd, &present, &acl, &dflt);
    err = SetNamedSecurityInfoW(dir, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr, nullptr, acl, nullptr);
  }
  LocalFree(sd);
  if (err) return bvw_fail(BV_E_PERMISSION, "could not make the data folder private", HRESULT_FROM_WIN32(err));
  int need = WideCharToMultiByte(CP_UTF8, 0, dir, n, nullptr, 0, nullptr, nullptr);
  if ((size_t)need > cap) return BV_E_SPACE;
  return WideCharToMultiByte(CP_UTF8, 0, dir, n, (char *)buf, (int)cap, nullptr, nullptr);
}

extern "C" int32_t bv_clipboard_next(uint32_t timeout_ms, uint8_t *buf, size_t cap) {
  InitOnceExecuteOnce(&g_clip_once, clip_start, nullptr, nullptr);
  if (!g_clip.hwnd) return bvw_fail(BV_E_UNSUPPORTED, "no clipboard in this session");
  bool pending;
  { Lock l(g_clip.lock); pending = g_clip.pending; }
  if (!pending && WaitForSingleObject(g_clip.changed, timeout_ms) != WAIT_OBJECT_0) return 0;
  Sleep(80); // programs often reopen the clipboard right after a copy, and fail if we hold it
  // Password managers mark what must not be copied elsewhere.
  static const UINT secret = RegisterClipboardFormatW(L"ExcludeClipboardContentFromMonitorProcessing");
  { Lock l(g_clip.lock); g_clip.pending = false; }
  if (!IsClipboardFormatAvailable(CF_UNICODETEXT) || IsClipboardFormatAvailable(secret)) return 0;
  if (!clip_open()) return 0;
  int32_t r = 0;
  HANDLE h = GetClipboardData(CF_UNICODETEXT);
  auto *w = h ? (const wchar_t *)GlobalLock(h) : nullptr;
  if (w) {
    size_t max = GlobalSize(h) / 2, n = 0;
    while (n < max && w[n]) n++;
    int need = n && n < 1u << 28 ? WideCharToMultiByte(CP_UTF8, 0, w, (int)n, nullptr, 0, nullptr, nullptr) : 0;
    if ((size_t)need > cap) { r = BV_E_SPACE; Lock l(g_clip.lock); g_clip.pending = true; }
    else if (need) r = WideCharToMultiByte(CP_UTF8, 0, w, (int)n, (char *)buf, (int)cap, nullptr, nullptr);
    GlobalUnlock(h);
  }
  CloseClipboard();
  return r;
}

extern "C" int32_t bv_clipboard_set(const uint8_t *text, size_t len) {
  InitOnceExecuteOnce(&g_clip_once, clip_start, nullptr, nullptr);
  if (len > 64u << 20) return bvw_fail(BV_E_INVALID, "the text is too long");
  int n = len ? MultiByteToWideChar(CP_UTF8, 0, (const char *)text, (int)len, nullptr, 0) : 0;
  HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, ((size_t)n + 1) * 2);
  if (!g) return bvw_fail(BV_E_FAIL, "out of memory");
  auto *w = (wchar_t *)GlobalLock(g);
  if (n) MultiByteToWideChar(CP_UTF8, 0, (const char *)text, (int)len, w, n);
  w[n] = 0;
  GlobalUnlock(g);
  Lock l(g_clip.lock); // the listener waits here until own_seq is right
  if (!clip_open()) { GlobalFree(g); return bvw_fail(BV_E_AGAIN, "another program is using the clipboard"); }
  EmptyClipboard();
  bool ok = SetClipboardData(CF_UNICODETEXT, g);
  CloseClipboard();
  g_clip.own_seq = GetClipboardSequenceNumber();
  if (!ok) { GlobalFree(g); return bvw_fail(BV_E_FAIL, "could not set the clipboard"); }
  return 0;
}
