#include "common.h"

static thread_local char t_err[256];

int32_t bvw_fail(int32_t code, const char *what, HRESULT hr) {
  if (hr != S_OK) snprintf(t_err, sizeof t_err, "%s (0x%08lx)", what, (unsigned long)hr);
  else snprintf(t_err, sizeof t_err, "%s", what);
  return code;
}

extern "C" int32_t bv_last_error(uint8_t *buf, size_t cap) {
  size_t n = strlen(t_err);
  if (n > cap) return BV_E_SPACE;
  memcpy(buf, t_err, n);
  return (int32_t)n;
}

extern "C" int32_t bv_abi_version(void) { return BV_ABI_VERSION; }

uint64_t bvw_now_ns() {
  static LARGE_INTEGER f;
  if (!f.QuadPart) QueryPerformanceFrequency(&f);
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  uint64_t q = (uint64_t)t.QuadPart, hz = (uint64_t)f.QuadPart;
  return q / hz * 1000000000ull + q % hz * 1000000000ull / hz;
}

void bvw_wide(const uint8_t *s, size_t len, wchar_t *out, int cap) {
  int n = len ? MultiByteToWideChar(CP_UTF8, 0, (const char *)s, (int)len, out, cap - 1) : 0;
  out[n > 0 ? n : 0] = 0;
}

// A plain drop, drawn here so the tray and windows have an icon without a resource file.
HICON bvw_app_icon(int size) {
  BITMAPV5HEADER h = {};
  h.bV5Size = sizeof h; h.bV5Width = size; h.bV5Height = -size; h.bV5Planes = 1; h.bV5BitCount = 32;
  h.bV5Compression = BI_BITFIELDS;
  h.bV5RedMask = 0xff0000; h.bV5GreenMask = 0xff00; h.bV5BlueMask = 0xff; h.bV5AlphaMask = 0xff000000;
  uint32_t *px = nullptr;
  HDC dc = GetDC(nullptr);
  HBITMAP color = CreateDIBSection(dc, (BITMAPINFO *)&h, DIB_RGB_COLORS, (void **)&px, nullptr, 0);
  ReleaseDC(nullptr, dc);
  HBITMAP mask = CreateBitmap(size, size, 1, 1, nullptr);
  if (!color || !mask) { if (color) DeleteObject(color); if (mask) DeleteObject(mask); return nullptr; }
  for (int y = 0; y < size; y++)
    for (int x = 0; x < size; x++) {
      int hit = 0;
      for (int s = 0; s < 16; s++) {
        float u = (x + (s % 4 + .5f) / 4) / size * 2 - 1, v = (y + (s / 4 + .5f) / 4) / size * 2 - 1;
        // Circle of radius .58 centred at (0,.3), with straight sides tangent to it from (0,-.92).
        float cy = v - .3f, r2 = .58f * .58f;
        bool in = u * u + cy * cy <= r2;
        float d = 1.22f, ty = .3f - r2 / d, tw = .58f * .8797f; // tangent height and half width
        if (!in && v >= -.92f && v <= ty) { float w = (v + .92f) / (ty + .92f) * tw; in = u <= w && u >= -w; }
        hit += in;
      }
      uint32_t a = (uint32_t)hit * 255 / 16;
      px[y * size + x] = a << 24 | (0xE5 * a / 255) << 16 | (0x3B * a / 255) << 8 | (0x44 * a / 255);
    }
  ICONINFO ii = {TRUE, 0, 0, mask, color};
  HICON icon = CreateIconIndirect(&ii);
  DeleteObject(color); DeleteObject(mask);
  return icon;
}

// Index: set 1 scan code. Value: HID usage.
static const uint8_t kBase[0x80] = {
  /*00*/ 0, 0x29, 0x1e, 0x1f, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x2d, 0x2e, 0x2a, 0x2b,
  /*10*/ 0x14, 0x1a, 0x08, 0x15, 0x17, 0x1c, 0x18, 0x0c, 0x12, 0x13, 0x2f, 0x30, 0x28, 0xe0, 0x04, 0x16,
  /*20*/ 0x07, 0x09, 0x0a, 0x0b, 0x0d, 0x0e, 0x0f, 0x33, 0x34, 0x35, 0xe1, 0x31, 0x1d, 0x1b, 0x06, 0x19,
  /*30*/ 0x05, 0x11, 0x10, 0x36, 0x37, 0x38, 0xe5, 0x55, 0xe2, 0x2c, 0x39, 0x3a, 0x3b, 0x3c, 0x3d, 0x3e,
  /*40*/ 0x3f, 0x40, 0x41, 0x42, 0x43, 0x48, 0x47, 0x5f, 0x60, 0x61, 0x56, 0x5c, 0x5d, 0x5e, 0x57, 0x59,
  /*50*/ 0x5a, 0x5b, 0x62, 0x63, 0x46, 0, 0x64, 0x44, 0x45, 0x67, 0, 0, 0x8c, 0, 0, 0,
  /*60*/ 0, 0, 0, 0, 0x68, 0x69, 0x6a, 0x6b, 0x6c, 0x6d, 0x6e, 0x6f, 0x70, 0x71, 0x72, 0,
  /*70*/ 0x88, 0, 0, 0x87, 0, 0, 0x73, 0x93, 0x92, 0x8a, 0, 0x8b, 0, 0x89, 0x85, 0,
};
static const struct { uint8_t scan, hid; } kExt[] = {
  {0x1c, 0x58}, {0x1d, 0xe4}, {0x20, 0x7f}, {0x2e, 0x81}, {0x30, 0x80}, {0x35, 0x54}, {0x37, 0x46},
  {0x38, 0xe6}, {0x45, 0x53}, {0x46, 0x48}, {0x47, 0x4a}, {0x48, 0x52}, {0x49, 0x4b}, {0x4b, 0x50},
  {0x4d, 0x4f}, {0x4f, 0x4d}, {0x50, 0x51}, {0x51, 0x4e}, {0x52, 0x49}, {0x53, 0x4c}, {0x5b, 0xe3},
  {0x5c, 0xe7}, {0x5d, 0x65}, {0x5e, 0x66},
};

uint32_t bvw_hid_from_scan(uint32_t scan, bool extended) {
  if (extended) {
    for (auto &e : kExt) if (e.scan == scan) return e.hid;
    return 0;
  }
  return scan < 0x80 ? kBase[scan] : 0;
}

uint32_t bvw_scan_from_hid(uint32_t usage) {
  if (!usage) return 0;
  for (auto &e : kExt) if (e.hid == usage && usage != 0x48) return 0xE000u | e.scan;
  for (uint32_t i = 1; i < 0x80; i++) if (kBase[i] == usage) return i;
  return 0;
}

bool bvw_is_system() {
  HANDLE t;
  BYTE info[256];
  DWORD n;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t)) return false;
  bool yes = GetTokenInformation(t, TokenUser, info, sizeof info, &n) && IsWellKnownSid(((TOKEN_USER *)info)->User.Sid, WinLocalSystemSid);
  CloseHandle(t);
  return yes;
}

namespace { struct BeforeMain { BeforeMain() { bvw_service_before_main(); } } g_before_main; }
