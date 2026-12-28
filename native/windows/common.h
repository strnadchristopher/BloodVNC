// Shared by the Windows half of the native library. C++ without exceptions, RTTI or the C++ runtime.
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#define NOMINMAX
#define UNICODE
#define _UNICODE
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../include/bloodvnc.h"

// COM pointer that releases itself. Only what this library needs.
template <class T> struct Com {
  T *p = nullptr;
  Com() {}
  Com(const Com &) = delete;
  Com &operator=(const Com &) = delete;
  ~Com() { reset(); }
  void reset() { if (p) { T *q = p; p = nullptr; q->Release(); } }
  T **out() { reset(); return &p; }
  T *operator->() const { return p; }
  explicit operator bool() const { return p != nullptr; }
  template <class U> HRESULT as(Com<U> &o) const { return p->QueryInterface(__uuidof(U), (void **)o.out()); }
};

struct Lock {
  SRWLOCK *l;
  explicit Lock(SRWLOCK &x) : l(&x) { AcquireSRWLockExclusive(l); }
  ~Lock() { ReleaseSRWLockExclusive(l); }
};

// Records the calling thread's last failure and returns code.
int32_t bvw_fail(int32_t code, const char *what, HRESULT hr = S_OK);
uint64_t bvw_now_ns();
// UTF-8 to a NUL-terminated UTF-16 buffer; always terminates.
void bvw_wide(const uint8_t *s, size_t len, wchar_t *out, int cap);
// Icons that tools/build-windows.sh puts into the programs. Tray: + 1 on a light taskbar, + 2 while connected.
enum { BVW_ICON_APP = 1, BVW_ICON_TRAY = 10 };
HICON bvw_icon(int id, int size); // the caller destroys it
bool bvw_is_system(); // running as LocalSystem, so under the service
void bvw_service_before_main(); // runs and exits when started as `--bv-service ...`
// USB HID usage (page 7) for a set 1 scan code, 0 if unknown.
uint32_t bvw_hid_from_scan(uint32_t scan, bool extended);
// The reverse: scan code, with 0xE000 added for extended keys. 0 if unknown.
uint32_t bvw_scan_from_hid(uint32_t usage);
