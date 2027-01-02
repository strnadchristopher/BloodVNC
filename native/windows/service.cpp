// The optional Windows service: keeps `bloodvnc host` running on the console screen as LocalSystem, the
// only account Windows lets see and control the sign-in screen and UAC prompts.
//
// The service itself does nothing but start the host and restart it when the console changes hands.
// It runs a copy in Program Files: a system service must not run a file that ordinary programs can replace.
//
// The same program does all of it. `--bv-service install DIR|remove|run` is handled before main().
#include "common.h"
#include <shellapi.h>
#include <shlobj.h>
#include <stdlib.h>

namespace {

const wchar_t kName[] = L"BloodVNC";
constexpr int kPath = 1024;

SERVICE_STATUS_HANDLE g_status;
HANDLE g_stop, g_session;

bool program_files(wchar_t *dir) {
  PWSTR base = nullptr;
  if (FAILED(SHGetKnownFolderPath(FOLDERID_ProgramFiles, 0, nullptr, &base))) return false;
  int n = swprintf(dir, kPath, L"%ls\\BloodVNC", base);
  CoTaskMemFree(base);
  return n > 0;
}

// Runs a Windows tool from System32 and waits for it.
DWORD tool(const wchar_t *exe, const wchar_t *args) {
  wchar_t sys[MAX_PATH], path[kPath], cmd[kPath];
  if (!GetSystemDirectoryW(sys, MAX_PATH)) return GetLastError();
  if (swprintf(path, kPath, L"%ls\\%ls", sys, exe) <= 0 || swprintf(cmd, kPath, L"\"%ls\" %ls", path, args) <= 0) return ERROR_BUFFER_OVERFLOW;
  STARTUPINFOW si = {};
  si.cb = sizeof si;
  PROCESS_INFORMATION pi;
  if (!CreateProcessW(path, cmd, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, sys, &si, &pi)) return GetLastError();
  DWORD code = ERROR_TIMEOUT;
  if (WaitForSingleObject(pi.hProcess, 20000) == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &code);
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return code;
}

// Only the rule for the service's own copy. Windows names the rules it makes for the portable app "bloodvnc",
// and netsh ignores case, so the name alone would delete those too.
void delete_rule(const wchar_t *exe) {
  wchar_t args[kPath];
  if (swprintf(args, kPath, L"advfirewall firewall delete rule name=BloodVNC program=\"%ls\"", exe) > 0) tool(L"netsh.exe", args);
}

DWORD stop_and_wait(SC_HANDLE s) {
  SERVICE_STATUS st;
  if (!ControlService(s, SERVICE_CONTROL_STOP, &st) && GetLastError() != ERROR_SERVICE_NOT_ACTIVE) return GetLastError();
  for (int i = 0; i < 100; i++) {
    if (!QueryServiceStatus(s, &st)) return GetLastError();
    if (st.dwCurrentState == SERVICE_STOPPED) return 0;
    Sleep(100);
  }
  return ERROR_TIMEOUT;
}

void copy_files(const wchar_t *from, const wchar_t *to) {
  wchar_t a[kPath], b[kPath];
  swprintf(a, kPath, L"%ls\\*", from);
  WIN32_FIND_DATAW f;
  HANDLE h = FindFirstFileW(a, &f);
  if (h == INVALID_HANDLE_VALUE) return;
  do {
    if (f.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) continue;
    // The service would keep its own copy, so turning AV1 off later wouldn't reach it. It stays off there.
    if (!_wcsnicmp(f.cFileName, L"av1.", 4)) continue;
    if (swprintf(a, kPath, L"%ls\\%ls", from, f.cFileName) > 0 && swprintf(b, kPath, L"%ls\\%ls", to, f.cFileName) > 0)
      CopyFileW(a, b, TRUE); // never replaces what the service already has
  } while (FindNextFileW(h, &f));
  FindClose(h);
}

// Brings this person's device key and paired devices along, so the host keeps its identity.
void copy_settings(const wchar_t *from) {
  PWSTR base = nullptr;
  if (FAILED(SHGetKnownFolderPath(FOLDERID_System, 0, nullptr, &base))) return;
  wchar_t to[kPath];
  swprintf(to, kPath, L"%ls\\config\\systemprofile\\AppData\\Local\\BloodVNC", base);
  CoTaskMemFree(base);
  // Inherits the system profile's access: LocalSystem and administrators only.
  if (int e = SHCreateDirectoryExW(nullptr, to, nullptr); e && e != ERROR_ALREADY_EXISTS) return;
  copy_files(from, to);
}

DWORD install(const wchar_t *settings) {
  wchar_t dir[kPath], exe[kPath], self[kPath], cmd[kPath];
  if (!program_files(dir) || swprintf(exe, kPath, L"%ls\\bloodvnc.exe", dir) <= 0) return ERROR_PATH_NOT_FOUND;
  DWORD n = GetModuleFileNameW(nullptr, self, kPath);
  if (!n || n >= kPath) return ERROR_BUFFER_OVERFLOW;
  SC_HANDLE m = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CREATE_SERVICE | SC_MANAGER_CONNECT);
  if (!m) return GetLastError();
  DWORD err = 0;
  SC_HANDLE s = OpenServiceW(m, kName, SERVICE_ALL_ACCESS);
  if (s) err = stop_and_wait(s); // updating: let go of the old file first
  if (!err && !CreateDirectoryW(dir, nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) err = GetLastError();
  if (!err && _wcsicmp(self, exe) && !CopyFileW(self, exe, FALSE)) err = GetLastError();
  if (!err && settings && *settings) copy_settings(settings);
  swprintf(cmd, kPath, L"\"%ls\" --bv-service run", exe);
  if (!err && !s) {
    s = CreateServiceW(m, kName, L"BloodVNC", SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL, cmd, nullptr, nullptr, nullptr, nullptr, nullptr);
    if (!s) err = GetLastError();
  }
  if (!err) {
    SERVICE_DESCRIPTIONW d = {(LPWSTR)L"Lets your paired devices reach this PC's screen, including the sign-in screen."};
    ChangeServiceConfig2W(s, SERVICE_CONFIG_DESCRIPTION, &d);
    SC_ACTION again[3] = {{SC_ACTION_RESTART, 2000}, {SC_ACTION_RESTART, 10000}, {SC_ACTION_RESTART, 60000}};
    SERVICE_FAILURE_ACTIONSW f = {86400, nullptr, nullptr, 3, again};
    ChangeServiceConfig2W(s, SERVICE_CONFIG_FAILURE_ACTIONS, &f);
    // Let private and Tailscale addresses in, and nothing from the internet.
    wchar_t rule[kPath];
    delete_rule(exe);
    swprintf(rule, kPath, L"advfirewall firewall add rule name=BloodVNC dir=in action=allow enable=yes profile=any program=\"%ls\" "
                          L"remoteip=LocalSubnet,10.0.0.0/8,172.16.0.0/12,192.168.0.0/16,100.64.0.0/10,fd7a:115c:a1e0::/48", exe);
    err = tool(L"netsh.exe", rule);
  }
  if (!err && !StartServiceW(s, 0, nullptr) && GetLastError() != ERROR_SERVICE_ALREADY_RUNNING) err = GetLastError();
  if (s) CloseServiceHandle(s);
  CloseServiceHandle(m);
  return err;
}

DWORD remove_service() {
  wchar_t dir[kPath], exe[kPath];
  SC_HANDLE m = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
  if (!m) return GetLastError();
  DWORD err = 0;
  if (SC_HANDLE s = OpenServiceW(m, kName, SERVICE_ALL_ACCESS)) {
    err = stop_and_wait(s);
    if (!DeleteService(s) && GetLastError() != ERROR_SERVICE_MARKED_FOR_DELETE) err = GetLastError();
    CloseServiceHandle(s);
  } else if (GetLastError() != ERROR_SERVICE_DOES_NOT_EXIST) err = GetLastError();
  CloseServiceHandle(m);
  if (program_files(dir) && swprintf(exe, kPath, L"%ls\\bloodvnc.exe", dir) > 0) {
    delete_rule(exe);
    // Removing it from its own copy: Windows deletes the file at the next restart.
    if (!DeleteFileW(exe) && GetLastError() == ERROR_ACCESS_DENIED) MoveFileExW(exe, nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
    if (!RemoveDirectoryW(dir)) MoveFileExW(dir, nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
  }
  return err;
}

// ---- Running as the service --------------------------------------------------------------------

void report(DWORD state, DWORD err = 0) {
  SERVICE_STATUS s = {};
  s.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
  s.dwCurrentState = state;
  s.dwWin32ExitCode = err;
  s.dwWaitHint = 5000;
  if (state == SERVICE_RUNNING) s.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN | SERVICE_ACCEPT_SESSIONCHANGE;
  SetServiceStatus(g_status, &s);
}

DWORD WINAPI control(DWORD c, DWORD type, LPVOID, LPVOID) {
  if (c == SERVICE_CONTROL_STOP || c == SERVICE_CONTROL_SHUTDOWN) { report(SERVICE_STOP_PENDING); SetEvent(g_stop); return NO_ERROR; }
  if (c == SERVICE_CONTROL_SESSIONCHANGE) { if (type == WTS_CONSOLE_CONNECT || type == WTS_CONSOLE_DISCONNECT) SetEvent(g_session); return NO_ERROR; }
  return c == SERVICE_CONTROL_INTERROGATE ? NO_ERROR : ERROR_CALL_NOT_IMPLEMENTED;
}

// Our own LocalSystem token, moved to the session that owns the screen.
HANDLE start_host(DWORD session, HANDLE job) {
  HANDLE own = nullptr, tok = nullptr;
  wchar_t exe[kPath], cmd[kPath + 16];
  DWORD n = GetModuleFileNameW(nullptr, exe, kPath);
  if (!n || n >= kPath) return nullptr;
  swprintf(cmd, kPath + 16, L"\"%ls\" host", exe);
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY, &own)) return nullptr;
  bool ok = DuplicateTokenEx(own, TOKEN_ALL_ACCESS, nullptr, SecurityIdentification, TokenPrimary, &tok);
  CloseHandle(own);
  if (!ok) return nullptr;
  PROCESS_INFORMATION pi = {};
  if (SetTokenInformation(tok, TokenSessionId, &session, sizeof session)) {
    STARTUPINFOW si = {};
    si.cb = sizeof si;
    si.lpDesktop = (LPWSTR)L"winsta0\\default";
    if (CreateProcessAsUserW(tok, exe, cmd, nullptr, nullptr, FALSE, CREATE_SUSPENDED | CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
      AssignProcessToJobObject(job, pi.hProcess); // it goes when the service goes
      ResumeThread(pi.hThread);
      CloseHandle(pi.hThread);
    }
  }
  CloseHandle(tok);
  return pi.hProcess;
}

void WINAPI service_main(DWORD, LPWSTR *) {
  g_status = RegisterServiceCtrlHandlerExW(kName, control, nullptr);
  if (!g_status) return;
  g_stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  g_session = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  HANDLE job = CreateJobObjectW(nullptr, nullptr);
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION lim = {};
  // Programs the host starts are not ours to end.
  lim.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_SILENT_BREAKAWAY_OK;
  SetInformationJobObject(job, JobObjectExtendedLimitInformation, &lim, sizeof lim);
  report(SERVICE_RUNNING);
  HANDLE host = nullptr;
  DWORD session = 0xffffffff, wait = 0;
  for (;;) {
    DWORD now = WTSGetActiveConsoleSessionId();
    if (host && now != session) { TerminateProcess(host, 0); WaitForSingleObject(host, 3000); CloseHandle(host); host = nullptr; wait = 0; }
    if (!host && now != 0xffffffff) {
      session = now;
      host = start_host(session, job);
    }
    uint64_t began = GetTickCount64();
    HANDLE on[3] = {g_stop, g_session, host};
    // With no host, look again after a pause; with one, sleep until something happens.
    DWORD r = WaitForMultipleObjects(host ? 3 : 2, on, FALSE, host ? INFINITE : 2000);
    if (r == WAIT_OBJECT_0) break;
    if (r == WAIT_OBJECT_0 + 2) {
      CloseHandle(host);
      host = nullptr;
      wait = GetTickCount64() - began > 60000 ? 0 : wait ? (wait < 30000 ? wait * 2 : 60000) : 500;
      if (WaitForSingleObject(g_stop, wait) == WAIT_OBJECT_0) break;
    }
  }
  if (host) { TerminateProcess(host, 0); CloseHandle(host); }
  CloseHandle(job);
  report(SERVICE_STOPPED);
}

} // namespace

// Called from common.cpp: a file nothing else refers to is left out of the program by the linker.
void bvw_service_before_main() {
  const wchar_t *line = GetCommandLineW();
  if (!wcsstr(line, L"--bv-service")) return;
  int n = 0;
  LPWSTR *a = CommandLineToArgvW(line, &n);
  if (!a || n < 3 || wcscmp(a[1], L"--bv-service")) return;
  DWORD r = ERROR_INVALID_PARAMETER;
  if (!wcscmp(a[2], L"install")) r = install(n > 3 ? a[3] : nullptr);
  else if (!wcscmp(a[2], L"remove")) r = remove_service();
  else if (!wcscmp(a[2], L"run")) {
    SERVICE_TABLE_ENTRYW t[] = {{(LPWSTR)kName, service_main}, {nullptr, nullptr}};
    r = StartServiceCtrlDispatcherW(t) ? 0 : GetLastError();
  }
  ExitProcess(r);
}

namespace {

int32_t query() {
  SC_HANDLE m = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
  if (!m) return bvw_fail(BV_E_FAIL, "could not ask Windows about the service", HRESULT_FROM_WIN32(GetLastError()));
  int32_t r = 0;
  if (SC_HANDLE s = OpenServiceW(m, kName, SERVICE_QUERY_STATUS)) {
    SERVICE_STATUS st = {};
    r = QueryServiceStatus(s, &st) && st.dwCurrentState == SERVICE_RUNNING ? 2 : 1;
    CloseServiceHandle(s);
  }
  CloseServiceHandle(m);
  return r;
}

} // namespace

extern "C" int32_t bv_shell_service(int32_t action) {
  if (action != 1 && action != 2) return query();
  wchar_t self[kPath], args[kPath] = L"--bv-service remove";
  DWORD n = GetModuleFileNameW(nullptr, self, kPath);
  if (!n || n >= kPath) return bvw_fail(BV_E_FAIL, "the program's path is too long");
  if (action == 1) {
    uint8_t dir8[kPath];
    wchar_t dir[kPath];
    int32_t len = bv_shell_data_dir(dir8, sizeof dir8);
    if (len < 0) return len;
    bvw_wide(dir8, (size_t)len, dir, kPath);
    swprintf(args, kPath, L"--bv-service install \"%ls\"", dir);
  }
  SHELLEXECUTEINFOW x = {};
  x.cbSize = sizeof x;
  x.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
  x.lpVerb = L"runas"; // Windows asks for approval; we never see a password
  x.lpFile = self;
  x.lpParameters = args;
  x.nShow = SW_HIDE;
  if (!ShellExecuteExW(&x)) {
    DWORD e = GetLastError();
    return bvw_fail(e == ERROR_CANCELLED ? BV_E_PERMISSION : BV_E_FAIL, e == ERROR_CANCELLED ? "approval was declined" : "could not ask for approval", HRESULT_FROM_WIN32(e));
  }
  DWORD code = ERROR_TIMEOUT;
  if (WaitForSingleObject(x.hProcess, 60000) == WAIT_OBJECT_0) GetExitCodeProcess(x.hProcess, &code);
  CloseHandle(x.hProcess);
  if (code) return bvw_fail(BV_E_FAIL, action == 1 ? "the service could not be installed" : "the service could not be removed", HRESULT_FROM_WIN32(code));
  if (action == 1) bv_shell_autostart(2); // one host at a time
  return query();
}
