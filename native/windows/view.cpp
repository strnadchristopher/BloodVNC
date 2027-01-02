// VIEW for Windows: one Win32 window that decodes with Media Foundation and draws with D3D11.
//
// Threads: open, poll and close belong to the main thread, which also pumps the window. submit,
// cursor, overlay and stats may come from any thread. A separate thread owns the keyboard hook, so a
// busy main thread never delays typing in the rest of Windows. Another draws: submit only decodes, so
// a slow screen skips pictures instead of falling behind.
#include "decode.h"
#include <windowsx.h>
#include <dwmapi.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <stdlib.h>
#include <initializer_list>

namespace {

constexpr int kQueue = 512;
constexpr UINT WM_BV_CURSOR = WM_APP + 1, WM_BV_LET_GO = WM_APP + 2;
constexpr uint64_t kStuckMs = 1500; // nobody polls the window: give the mouse and keyboard back
constexpr int kMaxViews = 8;

const char kShader[] = R"(
cbuffer C : register(b0) { float2 crop; float2 texel; float full; float3 pad; };
Texture2D ty : register(t0); Texture2D tc : register(t1); SamplerState s : register(s0);
struct V { float4 p : SV_Position; float2 uv : TEXCOORD0; };
V vs(uint i : SV_VertexID) { V o; o.uv = float2(i & 1, i >> 1); o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1); return o; }
float4 video(V i) : SV_Target {
  float2 uv = i.uv * crop;
  float y = ty.Sample(s, min(uv, crop - texel * .5)).r;
  // H.264 and HEVC chroma sits on the left luma column, half a pixel left of the texel centre.
  float2 c = tc.Sample(s, min(uv + float2(texel.x * .5, 0), crop - texel)).rg;
  if (full < .5) { y = (y - 16. / 255) * (255. / 219); c = (c - 128. / 255) * (255. / 224); }
  else c -= 128. / 255;
  return float4(saturate(float3(y + 1.5748 * c.y, y - .1873 * c.x - .4681 * c.y, y + 1.8556 * c.x)), 1);
}
float4 picture(V i) : SV_Target { return ty.Sample(s, i.uv); }
)";

struct Constants { float crop[2], texel[2], full, pad[3]; };

struct View {
  HWND hwnd = nullptr;
  uint32_t flags = 0, codec = 0;
  WINDOWPLACEMENT placed = {sizeof(WINDOWPLACEMENT)};
  HICON icon = nullptr, small_icon = nullptr;

  // Events for poll.
  SRWLOCK qlock = SRWLOCK_INIT;
  bv_event queue[kQueue];
  int qhead = 0, qlen = 0;
  HANDLE wake = nullptr;
  bool keys[256] = {};
  bool muted[256] = {}; // still down after a shortcut or release; ignored until let go
  uint32_t buttons = 0;
  volatile LONG locks = 0;      // BV_LOCK_*: what the host is told
  volatile LONG64 lock_at = 0;  // when a lock key last moved
  bool focused = false, over_overlay = false, tracking = false;
  HANDLE hook_thread = nullptr;
  DWORD hook_tid = 0;

  // Captured mouse. Any thread may end it; only the main thread starts it.
  SRWLOCK cap_lock = SRWLOCK_INIT;
  HWINEVENTHOOK switch_hook = nullptr;
  volatile bool captured = false;
  volatile bool hush = false;           // just let go of a game that may still hold the host's pointer
  POINT let_go_at = {};                 // where the pointer reappears
  int abs_x = 0, abs_y = 0;             // last position from a device that reports positions
  bool abs_known = false;
  volatile LONG64 polled = 0;           // GetTickCount64 at the last poll

  // Pointer image.
  SRWLOCK clock = SRWLOCK_INIT;
  HCURSOR cursor = nullptr;
  bool cursor_visible = true;
  bv_cursor remote = {};      // the host's pointer, drawn into the picture while the mouse is captured
  uint8_t *remote_px = nullptr;
  bool remote_new = false;
  bool remote_moved = false;  // the drawing thread has yet to show it

  // Everything drawn. gpu guards the context, the swap chain and the fields below it.
  SRWLOCK dec_lock = SRWLOCK_INIT;
  Decoder decoder;
  bool tried_software = false, need_key = true;
  int av1_fails = 0;
  uint32_t dec_w = 0, dec_h = 0;
  SRWLOCK gpu = SRWLOCK_INIT;
  Com<ID3D11Device> dev;
  Com<ID3D11DeviceContext> ctx;
  Com<IDXGISwapChain1> swap;
  Com<ID3D11RenderTargetView> rtv;
  Com<ID3D11VertexShader> vs;
  Com<ID3D11PixelShader> ps_video, ps_picture;
  Com<ID3D11SamplerState> sampler;
  Com<ID3D11BlendState> blend;
  Com<ID3D11Buffer> constants;
  Com<ID3D11Query> done;
  Com<ID3D11Texture2D> nv12, luma, chroma, over_tex, remote_tex;
  Com<ID3D11ShaderResourceView> srv_y, srv_c, over_srv, remote_srv;
  bool planes = false;
  uint32_t tex_w = 0, tex_h = 0;
  bool has_frame = false;
  uint32_t vid_w = 0, vid_h = 0, frame_flags = 0;
  int client_w = 0, client_h = 0;
  uint8_t *over_px = nullptr;
  int over_x = 0, over_y = 0;
  uint32_t over_w = 0, over_h = 0;
  bv_view_stats stats = {};
  bool soft_gpu = false; // Windows is drawing on the CPU

  // The newest decoded picture, until the drawing thread takes it. Locks go dec_lock, gpu, next_lock.
  SRWLOCK next_lock = SRWLOCK_INIT;
  Picture next;
  bv_frame next_info = {};
  uint64_t next_t0 = 0, next_t1 = 0;
  bool has_next = false, stop = false;
  HANDLE next_ready = nullptr, draw_thread = nullptr;
};

void swap(Picture &a, Picture &b) {
  auto x = [](auto &p, auto &q) { auto t = p.p; p.p = q.p; q.p = t; };
  x(a.sample, b.sample); x(a.texture, b.texture); x(a.memory, b.memory);
  auto y = [](auto &p, auto &q) { auto t = p; p = q; q = t; };
  y(a.slice, b.slice); y(a.coded_w, b.coded_w); y(a.coded_h, b.coded_h); y(a.stride, b.stride);
}

struct Slot { SRWLOCK lock = SRWLOCK_INIT; View *v = nullptr; };
Slot g_slots[kMaxViews];
View *volatile g_hooked; // the view the keyboard hook serves

struct Use { // keeps a view alive for the length of a call
  Slot *s = nullptr;
  View *v = nullptr;
  explicit Use(uint64_t h) {
    if (!h || h > kMaxViews) return;
    s = &g_slots[h - 1];
    AcquireSRWLockShared(&s->lock);
    v = s->v;
  }
  ~Use() { if (s) ReleaseSRWLockShared(&s->lock); }
};

bool env_on(const wchar_t *name) { wchar_t b[4]; return GetEnvironmentVariableW(name, b, 4) == 1 && b[0] == L'1'; }

// ---- Events -----------------------------------------------------------------------------------

void push(View *v, const bv_event &e) {
  {
    Lock l(v->qlock);
    if (v->qlen) { // only the latest position or size matters
      bv_event &last = v->queue[(v->qhead + v->qlen - 1) % kQueue];
      bool move = e.type == BV_EV_INPUT && e.input.type == BV_IN_MOVE && last.type == BV_EV_INPUT && last.input.type == BV_IN_MOVE;
      if (e.type == BV_EV_INPUT && e.input.type == BV_IN_REL_MOVE && last.type == BV_EV_INPUT && last.input.type == BV_IN_REL_MOVE) {
        int64_t x = (int64_t)last.input.x + e.input.x, y = (int64_t)last.input.y + e.input.y;
        if (x == (int32_t)x && y == (int32_t)y) { last.input.x = (int32_t)x; last.input.y = (int32_t)y; return; }
      }
      if (move || (e.type == BV_EV_RESIZE && last.type == BV_EV_RESIZE)) { last = e; return; }
    }
    if (v->qlen == kQueue) { // nobody is polling: forget the backlog, but leave nothing held down
      v->qhead = 0; v->qlen = 1;
      v->queue[0] = {};
      v->queue[0].type = BV_EV_INPUT; v->queue[0].input.type = BV_IN_RELEASE_ALL;
      if (e.type == BV_EV_INPUT) return;
    }
    v->queue[(v->qhead + v->qlen++) % kQueue] = e;
  }
  SetEvent(v->wake);
}
void push(View *v, uint32_t type, int a = 0, int b = 0, int c = 0) {
  bv_event e = {};
  e.type = type; e.a = a; e.b = b; e.c = c;
  push(v, e);
}
void push_input(View *v, uint32_t type, uint32_t code, int x, int y, int value, uint32_t flags = 0) {
  bv_event e = {};
  e.type = BV_EV_INPUT;
  e.input = {type, code, x, y, value, flags};
  push(v, e);
}
void release_all(View *v) {
  memset(v->keys, 0, sizeof v->keys);
  v->buttons = 0;
  push_input(v, BV_IN_RELEASE_ALL, 0, 0, 0, 0);
}

uint32_t lock_bit(uint32_t hid) { return hid == 0x39 ? BV_LOCK_CAPS : hid == 0x53 ? BV_LOCK_NUM : 0; }
void tell_locks(View *v) { push_input(v, BV_IN_LOCKS, (uint32_t)v->locks, 0, 0, BV_LOCK_CAPS | BV_LOCK_NUM); }
LONG locks_now() { return (GetKeyState(VK_CAPITAL) & 1 ? BV_LOCK_CAPS : 0) | (GetKeyState(VK_NUMLOCK) & 1 ? BV_LOCK_NUM : 0); } // main thread

// Keys down right now stay quiet until they are let go, so their repeats never reach the host.
void mute_held(View *v) { for (int i = 0; i < 256; i++) if (v->keys[i]) v->muted[i] = true; }

// ---- Captured mouse ----------------------------------------------------------------------------

bool grabbing(const View *v) { return v->captured || (v->flags & BV_VIEW_GRAB_KEYS); }
bool stuck(const View *v) { return GetTickCount64() - (uint64_t)v->polled > kStuckMs; }

void confine(View *v) { // the pointer sits still in the middle, away from hot corners and the taskbar
  RECT c;
  GetClientRect(v->hwnd, &c);
  POINT p = {c.right / 2, c.bottom / 2};
  ClientToScreen(v->hwnd, &p);
  RECT r = {p.x, p.y, p.x + 1, p.y + 1};
  Lock l(v->cap_lock);
  if (v->captured) ClipCursor(&r);
}

enum { WHY_USER = 1, WHY_FOCUS, WHY_ERROR, WHY_FLAG };

void let_go(View *v, int why) { // any thread, and it must work while the main thread hangs
  {
    Lock l(v->cap_lock);
    if (!v->captured) return;
    v->captured = false;
    { Lock c(v->clock); v->hush = !v->remote.visible; }
    ClipCursor(nullptr);
    if (GetForegroundWindow() == v->hwnd) SetCursorPos(v->let_go_at.x, v->let_go_at.y);
  }
  if (why == WHY_ERROR) { Lock l(v->qlock); v->qlen = 0; } // nothing typed into a hung window arrives late
  mute_held(v); // or the next repeat of a held key would press it again
  release_all(v);
  push(v, BV_EV_CAPTURE, 0, why);
  PostMessageW(v->hwnd, WM_BV_LET_GO, 0, 0);
}

// Which of our shortcuts a key is: by its place on a US keyboard, or by the letter it types here.
int shortcut(View *v, uint32_t hid) {
  static const struct { uint8_t hid; char letter; uint8_t what; } all[] = {{0x05, 'B', 1}, {0x09, 'F', 2}, {0x14, 'Q', 3}, {0x1d, 'Z', 4}};
  UINT letter = MapVirtualKeyExW(bvw_scan_from_hid(hid), MAPVK_VSC_TO_VK_EX, GetKeyboardLayout(GetWindowThreadProcessId(v->hwnd, nullptr)));
  for (auto &a : all) if (letter == (UINT)a.letter) return a.what;
  for (auto &a : all) if (hid == a.hid) return a.what;
  return 0;
}

void key(View *v, uint32_t hid, bool down) {
  if (!hid || hid > 255) return;
  if (v->muted[hid]) { if (!down) v->muted[hid] = false; return; }
  bool was = v->keys[hid];
  if (!down && !was) return; // its press happened somewhere else
  bool ctrl = v->keys[0xe0] || v->keys[0xe4], alt = v->keys[0xe2] || v->keys[0xe6], shift = v->keys[0xe1] || v->keys[0xe5], win = v->keys[0xe3] || v->keys[0xe7];
  if (down && !was && ctrl && alt && shift && !win) {
    if (int hot = shortcut(v, hid)) { // stays on this computer
      v->keys[hid] = true;
      mute_held(v);
      if (hot == 4 && v->captured) { let_go(v, WHY_USER); return; }
      release_all(v);
      push(v, BV_EV_HOTKEY, hot);
      return;
    }
  }
  v->keys[hid] = down;
  // Counted here, in the order of the keys: Windows itself knows about a lock only after the next keys have passed the hook.
  if (uint32_t bit = lock_bit(hid)) { if (down && !was) InterlockedXor(&v->locks, (LONG)bit); InterlockedExchange64(&v->lock_at, (LONG64)GetTickCount64()); }
  else if (down && !was) tell_locks(v);
  push_input(v, BV_IN_KEY, hid, 0, 0, down ? was ? 2 : 1 : 0);
}

// ---- Keyboard hook: keys Windows would otherwise keep (Win, Alt+Tab, Ctrl+Esc) -----------------

LRESULT CALLBACK hook_proc(int code, WPARAM wp, LPARAM lp) {
  View *v = g_hooked;
  if (code == HC_ACTION && v && v->focused && grabbing(v) && !stuck(v) && GetForegroundWindow() == v->hwnd) {
    auto *k = (KBDLLHOOKSTRUCT *)lp;
    if (k->vkCode == VK_PACKET) return CallNextHookEx(nullptr, code, wp, lp);
    if (k->scanCode == 0x21d) return 1; // the Ctrl that Windows invents for AltGr
    uint32_t scan = k->scanCode & 0xff;
    bool ext = k->flags & LLKHF_EXTENDED;
    if (!scan) { UINT m = MapVirtualKeyW(k->vkCode, MAPVK_VK_TO_VSC_EX); scan = m & 0xff; ext = (m >> 8) == 0xe0; }
    uint32_t hid = bvw_hid_from_scan(scan, ext && scan != 0x36);
    if (lock_bit(hid)) { key(v, hid, wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN); return CallNextHookEx(nullptr, code, wp, lp); } // the locks here must move too
    if (hid) {
      static bool kept[256]; // Windows never saw these go down, so it mustn't see them come up, and the reverse
      bool down = wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN, was = kept[hid];
      kept[hid] = down;
      key(v, hid, down);
      if (down || was) return 1;
    }
  }
  return CallNextHookEx(nullptr, code, wp, lp);
}

DWORD WINAPI hook_main(void *ready) {
  MSG m;
  PeekMessageW(&m, nullptr, 0, 0, PM_NOREMOVE);
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
  HHOOK h = SetWindowsHookExW(WH_KEYBOARD_LL, hook_proc, GetModuleHandleW(nullptr), 0);
  SetEvent((HANDLE)ready);
  for (bool run = true; run;) { // wakes by itself only while the mouse is captured
    View *v = g_hooked;
    MsgWaitForMultipleObjectsEx(0, nullptr, v && v->captured ? 250 : INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) if (m.message == WM_QUIT) run = false;
    if (run && v && v->captured && stuck(v)) let_go(v, WHY_ERROR);
  }
  if (h) UnhookWindowsHookEx(h);
  return 0;
}

void hook_set(View *v, bool on) {
  if (on && !v->hook_thread) {
    HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_hooked = v;
    v->hook_thread = CreateThread(nullptr, 64 << 10, hook_main, ready, 0, &v->hook_tid);
    if (v->hook_thread) WaitForSingleObject(ready, 1000);
    CloseHandle(ready);
  } else if (!on && v->hook_thread) {
    PostThreadMessageW(v->hook_tid, WM_QUIT, 0, 0);
    WaitForSingleObject(v->hook_thread, 1000);
    CloseHandle(v->hook_thread);
    v->hook_thread = nullptr;
    if (g_hooked == v) g_hooked = nullptr;
  }
}

// ---- Drawing (gpu lock held) -------------------------------------------------------------------

RECT video_rect(const View *v) {
  RECT r = {0, 0, v->client_w, v->client_h};
  if (!v->vid_w || !v->vid_h || !v->client_w || !v->client_h) return r;
  int64_t cw = v->client_w, ch = v->client_h, w = cw, h = cw * v->vid_h / v->vid_w;
  if (h > ch) { h = ch; w = ch * v->vid_w / v->vid_h; }
  if (cw - w <= 2) w = cw; // don't draw hairline bars for rounding
  if (ch - h <= 2) h = ch;
  r.left = (LONG)((cw - w) / 2); r.top = (LONG)((ch - h) / 2);
  r.right = r.left + (LONG)w; r.bottom = r.top + (LONG)h;
  return r;
}

HRESULT compile(const char *entry, const char *target, Com<ID3DBlob> &out) {
  static pD3DCompile fn;
  if (!fn) {
    HMODULE m = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (m) fn = (pD3DCompile)(void *)GetProcAddress(m, "D3DCompile");
    if (!fn) return E_NOTIMPL;
  }
  return fn(kShader, sizeof kShader - 1, nullptr, nullptr, nullptr, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, out.out(), nullptr);
}

void gfx_close(View *v) {
  v->rtv.reset(); v->swap.reset(); v->srv_y.reset(); v->srv_c.reset(); v->over_srv.reset(); v->over_tex.reset(); v->remote_srv.reset(); v->remote_tex.reset(); v->remote_new = true;
  v->nv12.reset(); v->luma.reset(); v->chroma.reset(); v->vs.reset(); v->ps_video.reset(); v->ps_picture.reset();
  v->sampler.reset(); v->blend.reset(); v->constants.reset(); v->done.reset();
  if (v->ctx) { v->ctx->ClearState(); v->ctx->Flush(); }
  v->ctx.reset(); v->dev.reset();
  v->tex_w = v->tex_h = 0; v->has_frame = false;
}

HRESULT upload(View *v, const uint8_t *px, uint32_t w, uint32_t h, Com<ID3D11Texture2D> &tex, Com<ID3D11ShaderResourceView> &srv) {
  srv.reset(); tex.reset();
  if (!px || !v->dev) return S_OK;
  D3D11_TEXTURE2D_DESC d = {};
  d.Width = w; d.Height = h; d.MipLevels = d.ArraySize = 1; d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  d.SampleDesc.Count = 1; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  D3D11_SUBRESOURCE_DATA s = {px, w * 4, 0};
  HRESULT hr = v->dev->CreateTexture2D(&d, &s, tex.out());
  if (SUCCEEDED(hr)) hr = v->dev->CreateShaderResourceView(tex.p, nullptr, srv.out());
  return hr;
}
HRESULT overlay_upload(View *v) { return upload(v, v->over_px, v->over_w, v->over_h, v->over_tex, v->over_srv); }

HRESULT gfx_open(View *v) {
  UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
  const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
  HRESULT hr = E_FAIL;
  for (D3D_DRIVER_TYPE type : {D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP}) {
    // Without a GPU decoder VIDEO_SUPPORT fails, so fall back to a plain device.
    for (UINT extra : {(UINT)D3D11_CREATE_DEVICE_VIDEO_SUPPORT, 0u}) {
      hr = D3D11CreateDevice(nullptr, type, nullptr, flags | extra, levels, 4, D3D11_SDK_VERSION, v->dev.out(), nullptr, v->ctx.out());
      if (SUCCEEDED(hr)) break;
    }
    if (SUCCEEDED(hr)) break;
  }
  if (FAILED(hr)) return hr;
  Com<ID3D11Multithread> mt;
  if (SUCCEEDED(v->ctx.as(mt))) mt->SetMultithreadProtected(TRUE);

  Com<IDXGIDevice1> dx;
  Com<IDXGIAdapter> ad;
  Com<IDXGIFactory2> fac;
  hr = v->dev.as(dx);
  if (SUCCEEDED(hr)) { dx->SetMaximumFrameLatency(1); hr = dx->GetAdapter(ad.out()); }
  if (SUCCEEDED(hr)) hr = ad->GetParent(__uuidof(IDXGIFactory2), (void **)fac.out());
  if (FAILED(hr)) return hr;
  Com<IDXGIAdapter1> ad1;
  DXGI_ADAPTER_DESC1 about = {};
  v->soft_gpu = SUCCEEDED(ad.as(ad1)) && SUCCEEDED(ad1->GetDesc1(&about)) && ((about.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) || (about.VendorId == 0x1414 && about.DeviceId == 0x8c));
  DXGI_SWAP_CHAIN_DESC1 d = {};
  d.Width = v->client_w > 0 ? v->client_w : 1; d.Height = v->client_h > 0 ? v->client_h : 1;
  d.Format = DXGI_FORMAT_B8G8R8A8_UNORM; d.SampleDesc.Count = 1; d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  d.BufferCount = 3; d.Scaling = DXGI_SCALING_NONE; d.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
  d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD; // with interval 0 a newer picture replaces a waiting one
  hr = fac->CreateSwapChainForHwnd(v->dev.p, v->hwnd, &d, nullptr, nullptr, v->swap.out());
  if (FAILED(hr)) return hr;
  fac->MakeWindowAssociation(v->hwnd, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);

  Com<ID3DBlob> b;
  hr = compile("vs", "vs_4_0", b);
  if (SUCCEEDED(hr)) hr = v->dev->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, v->vs.out());
  if (SUCCEEDED(hr)) hr = compile("video", "ps_4_0", b);
  if (SUCCEEDED(hr)) hr = v->dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, v->ps_video.out());
  if (SUCCEEDED(hr)) hr = compile("picture", "ps_4_0", b);
  if (SUCCEEDED(hr)) hr = v->dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, v->ps_picture.out());
  D3D11_SAMPLER_DESC sd = {};
  sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
  sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  if (SUCCEEDED(hr)) hr = v->dev->CreateSamplerState(&sd, v->sampler.out());
  D3D11_BLEND_DESC bd = {};
  bd.RenderTarget[0] = {TRUE, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_ALL};
  if (SUCCEEDED(hr)) hr = v->dev->CreateBlendState(&bd, v->blend.out());
  D3D11_BUFFER_DESC cd = {sizeof(Constants), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
  if (SUCCEEDED(hr)) hr = v->dev->CreateBuffer(&cd, nullptr, v->constants.out());
  D3D11_QUERY_DESC qd = {D3D11_QUERY_EVENT, 0};
  if (SUCCEEDED(hr)) hr = v->dev->CreateQuery(&qd, v->done.out());
  if (SUCCEEDED(hr)) hr = overlay_upload(v);
  return hr;
}

void draw_quad(View *v, float x, float y, float w, float h, ID3D11PixelShader *ps, ID3D11ShaderResourceView *a, ID3D11ShaderResourceView *b, bool blend) {
  D3D11_VIEWPORT vp = {x, y, w, h, 0, 1};
  v->ctx->RSSetViewports(1, &vp);
  v->ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
  v->ctx->VSSetShader(v->vs.p, nullptr, 0);
  v->ctx->PSSetShader(ps, nullptr, 0);
  v->ctx->PSSetSamplers(0, 1, &v->sampler.p);
  v->ctx->PSSetConstantBuffers(0, 1, &v->constants.p);
  ID3D11ShaderResourceView *srv[2] = {a, b};
  v->ctx->PSSetShaderResources(0, 2, srv);
  v->ctx->OMSetBlendState(blend ? v->blend.p : nullptr, nullptr, ~0u);
  v->ctx->Draw(4, 0);
  ID3D11ShaderResourceView *none[2] = {};
  v->ctx->PSSetShaderResources(0, 2, none);
}

HRESULT draw(View *v) {
  if (!v->swap || v->client_w <= 0 || v->client_h <= 0) return S_OK;
  HRESULT hr;
  if (!v->rtv) {
    Com<ID3D11Texture2D> back;
    hr = v->swap->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)back.out());
    if (SUCCEEDED(hr)) hr = v->dev->CreateRenderTargetView(back.p, nullptr, v->rtv.out());
    if (FAILED(hr)) return hr;
  }
  const float black[4] = {0, 0, 0, 1};
  v->ctx->OMSetRenderTargets(1, &v->rtv.p, nullptr);
  v->ctx->ClearRenderTargetView(v->rtv.p, black);
  if (v->has_frame) {
    Constants c = {{(float)v->vid_w / v->tex_w, (float)v->vid_h / v->tex_h}, {1.f / v->tex_w, 1.f / v->tex_h}, v->frame_flags & BV_FRAME_FULL_RANGE ? 1.f : 0.f, {}};
    v->ctx->UpdateSubresource(v->constants.p, 0, nullptr, &c, 0, 0);
    RECT r = video_rect(v);
    draw_quad(v, (float)r.left, (float)r.top, (float)(r.right - r.left), (float)(r.bottom - r.top), v->ps_video.p, v->srv_y.p, v->srv_c.p, false);
  }
  if (v->captured && v->has_frame) { // the local pointer is hidden, so show the host's
    Lock l(v->clock);
    const bv_cursor &c = v->remote;
    if (v->remote_new) { v->remote_new = false; upload(v, v->remote_px, c.width, c.height, v->remote_tex, v->remote_srv); }
    RECT r = video_rect(v);
    if (c.visible && v->remote_srv) draw_quad(v, (float)(r.left + (int64_t)c.x * (r.right - r.left - 1) / 65535 - c.hot_x), (float)(r.top + (int64_t)c.y * (r.bottom - r.top - 1) / 65535 - c.hot_y), (float)c.width, (float)c.height, v->ps_picture.p, v->remote_srv.p, nullptr, true);
  }
  if (v->over_srv) draw_quad(v, (float)v->over_x, (float)v->over_y, (float)v->over_w, (float)v->over_h, v->ps_picture.p, v->over_srv.p, nullptr, true);
  hr = v->swap->Present(0, 0);
  v->ctx->OMSetRenderTargets(0, nullptr, nullptr);
  return hr;
}

void place_let_go(View *v) { // the host's pointer, or the middle of the picture. No lock held.
  RECT r;
  { Lock l(v->gpu); r = video_rect(v); }
  POINT p = {(r.left + r.right) / 2, (r.top + r.bottom) / 2};
  {
    Lock l(v->clock);
    if (v->remote.visible) p = {(LONG)(r.left + (int64_t)v->remote.x * (r.right - r.left - 1) / 65535), (LONG)(r.top + (int64_t)v->remote.y * (r.bottom - r.top - 1) / 65535)};
  }
  ClientToScreen(v->hwnd, &p);
  Lock l(v->cap_lock);
  v->let_go_at = p;
}

void resized(View *v, int w, int h) {
  if (w == v->client_w && h == v->client_h) return;
  v->client_w = w; v->client_h = h;
  if (!v->swap || !w || !h) return;
  v->rtv.reset();
  if (SUCCEEDED(v->swap->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, 0))) draw(v);
}

HRESULT ensure_textures(View *v, uint32_t w, uint32_t h, bool planes) {
  if (v->tex_w == w && v->tex_h == h && v->planes == planes && v->srv_y) return S_OK;
  v->srv_y.reset(); v->srv_c.reset(); v->nv12.reset(); v->luma.reset(); v->chroma.reset();
  v->has_frame = false;
  D3D11_TEXTURE2D_DESC d = {};
  d.Width = w; d.Height = h; d.MipLevels = d.ArraySize = 1; d.SampleDesc.Count = 1; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  HRESULT hr;
  D3D11_SHADER_RESOURCE_VIEW_DESC s = {};
  s.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; s.Texture2D.MipLevels = 1;
  if (planes) {
    d.Format = DXGI_FORMAT_R8_UNORM;
    hr = v->dev->CreateTexture2D(&d, nullptr, v->luma.out());
    d.Format = DXGI_FORMAT_R8G8_UNORM; d.Width = w / 2; d.Height = h / 2;
    if (SUCCEEDED(hr)) hr = v->dev->CreateTexture2D(&d, nullptr, v->chroma.out());
    if (SUCCEEDED(hr)) hr = v->dev->CreateShaderResourceView(v->luma.p, nullptr, v->srv_y.out());
    if (SUCCEEDED(hr)) hr = v->dev->CreateShaderResourceView(v->chroma.p, nullptr, v->srv_c.out());
  } else {
    d.Format = DXGI_FORMAT_NV12;
    hr = v->dev->CreateTexture2D(&d, nullptr, v->nv12.out());
    s.Format = DXGI_FORMAT_R8_UNORM;
    if (SUCCEEDED(hr)) hr = v->dev->CreateShaderResourceView(v->nv12.p, &s, v->srv_y.out());
    s.Format = DXGI_FORMAT_R8G8_UNORM;
    if (SUCCEEDED(hr)) hr = v->dev->CreateShaderResourceView(v->nv12.p, &s, v->srv_c.out());
  }
  v->tex_w = w; v->tex_h = h; v->planes = planes;
  return hr;
}

HRESULT take_picture(View *v, Picture &p) {
  HRESULT hr;
  if (p.texture) {
    D3D11_TEXTURE2D_DESC d;
    p.texture->GetDesc(&d);
    hr = ensure_textures(v, d.Width, d.Height, false);
    if (SUCCEEDED(hr)) v->ctx->CopySubresourceRegion(v->nv12.p, 0, 0, 0, 0, p.texture.p, p.slice, nullptr);
    return hr;
  }
  hr = ensure_textures(v, p.coded_w, p.coded_h, true);
  if (FAILED(hr)) return hr;
  BYTE *px = nullptr;
  DWORD len = 0;
  LONG pitch = (LONG)p.stride;
  Com<IMF2DBuffer> two;
  bool is2d = SUCCEEDED(p.memory.as(two)) && SUCCEEDED(two->Lock2D(&px, &pitch));
  if (!is2d) { hr = p.memory->Lock(&px, nullptr, &len); pitch = (LONG)p.stride; }
  if (FAILED(hr)) return hr;
  if (!is2d && len < (uint64_t)pitch * p.coded_h * 3 / 2) hr = E_FAIL;
  else {
    v->ctx->UpdateSubresource(v->luma.p, 0, nullptr, px, pitch, 0);
    v->ctx->UpdateSubresource(v->chroma.p, 0, nullptr, px + (size_t)pitch * p.coded_h, pitch, 0);
  }
  if (is2d) two->Unlock2D(); else p.memory->Unlock();
  return hr;
}

// ---- Window ------------------------------------------------------------------------------------

bool in_overlay(View *v, int x, int y) {
  Lock l(v->gpu);
  x -= v->over_x; y -= v->over_y;
  if (!v->over_px || x < 0 || y < 0 || x >= (int)v->over_w || y >= (int)v->over_h) return false;
  return v->over_px[((size_t)y * v->over_w + x) * 4 + 3] != 0; // clear pixels let clicks through
}

bool to_video(View *v, int x, int y, int *ox, int *oy) {
  RECT r;
  { Lock l(v->gpu); r = video_rect(v); }
  int w = r.right - r.left, h = r.bottom - r.top;
  bool inside = x >= r.left && y >= r.top && x < r.right && y < r.bottom;
  auto map = [](int p, int n) { p = p < 0 ? 0 : p >= n ? n - 1 : p; return n > 1 ? (int)((int64_t)p * 65535 / (n - 1)) : 0; };
  *ox = map(x - r.left, w); *oy = map(y - r.top, h);
  return inside;
}

void mouse(View *v, HWND h, int x, int y, uint32_t button, bool down) {
  if (v->captured) { // motion comes from raw_input
    uint32_t bit = 1u << button;
    if (!button) { // another program can undo the confinement
      POINT p = {x, y};
      RECT c;
      GetClientRect(h, &c);
      if (p.x != c.right / 2 || p.y != c.bottom / 2) confine(v);
      return;
    }
    if (down == !!(v->buttons & bit)) return;
    v->buttons ^= bit;
    push_input(v, BV_IN_BUTTON, button, 0, 0, down, BV_IN_NO_POS);
    return;
  }
  if (!v->tracking) { TRACKMOUSEEVENT t = {sizeof t, TME_LEAVE, h, 0}; v->tracking = TrackMouseEvent(&t); }
  if (!v->buttons && (in_overlay(v, x, y) || (v->over_overlay && button && !down))) {
    v->over_overlay = true;
    int ox, oy;
    { Lock l(v->gpu); ox = x - v->over_x; oy = y - v->over_y; }
    if (!button) push(v, BV_EV_OVERLAY, ox, oy, 0);
    else if (button == 1) push(v, BV_EV_OVERLAY, ox, oy, down ? 1 : 2);
    return;
  }
  if (v->over_overlay) { v->over_overlay = false; push(v, BV_EV_OVERLAY, 0, 0, 3); }
  int rx, ry;
  bool inside = to_video(v, x, y, &rx, &ry);
  if (v->hush) { // a position would jerk the view of a game that holds the pointer
    Lock l(v->clock);
    if (v->remote.visible || (down && inside)) v->hush = false;
  }
  if (!button) { if (!v->hush && (inside || v->buttons)) push_input(v, BV_IN_MOVE, 0, rx, ry, 0); return; }
  uint32_t bit = 1u << button;
  if (down ? !inside : !(v->buttons & bit)) return;
  if (down) { if (!v->buttons) SetCapture(h); v->buttons |= bit; }
  else { v->buttons &= ~bit; if (!v->buttons) ReleaseCapture(); }
  push_input(v, BV_IN_BUTTON, button, rx, ry, down);
}

bool raw_mouse(HWND to) {
  RAWINPUTDEVICE d = {1, 2, to ? 0u : (DWORD)RIDEV_REMOVE, to};
  return RegisterRawInputDevices(&d, 1, sizeof d);
}

int32_t capture_start(View *v) {
  if (v->captured) return 0;
  if (!v->focused || GetForegroundWindow() != v->hwnd) return bvw_fail(BV_E_AGAIN, "the window needs focus first");
  mute_held(v);
  release_all(v);
  if (GetCapture() == v->hwnd) ReleaseCapture();
  if (!raw_mouse(v->hwnd)) return bvw_fail(BV_E_FAIL, "could not read the mouse", HRESULT_FROM_WIN32(GetLastError()));
  if (v->over_overlay) { v->over_overlay = false; push(v, BV_EV_OVERLAY, 0, 0, 3); }
  v->abs_known = false;
  InterlockedExchange64(&v->polled, (LONG64)GetTickCount64());
  hook_set(v, true);
  { Lock l(v->cap_lock); v->captured = true; v->hush = false; }
  confine(v);
  place_let_go(v);
  { Lock l(v->gpu); draw(v); }
  if (v->hook_tid) PostThreadMessageW(v->hook_tid, WM_NULL, 0, 0); // start watching for a stuck viewer
  SetCursor(nullptr);
  push(v, BV_EV_CAPTURE, 1);
  return 0;
}

void raw_input(View *v, HRAWINPUT h) {
  RAWINPUT r;
  UINT n = sizeof r;
  if (!v->captured || GetRawInputData(h, RID_INPUT, &r, &n, sizeof(RAWINPUTHEADER)) == (UINT)-1 || r.header.dwType != RIM_TYPEMOUSE) return;
  const RAWMOUSE &m = r.data.mouse;
  int64_t dx = m.lLastX, dy = m.lLastY;
  if (m.usFlags & MOUSE_MOVE_ABSOLUTE) { // a tablet, a virtual machine or another remote desktop
    bool all = m.usFlags & MOUSE_VIRTUAL_DESKTOP;
    int x = (int)(dx * GetSystemMetrics(all ? SM_CXVIRTUALSCREEN : SM_CXSCREEN) / 65535), y = (int)(dy * GetSystemMetrics(all ? SM_CYVIRTUALSCREEN : SM_CYSCREEN) / 65535);
    dx = v->abs_known ? x - v->abs_x : 0; dy = v->abs_known ? y - v->abs_y : 0;
    v->abs_x = x; v->abs_y = y; v->abs_known = true;
  }
  if (dx > 32767) dx = 32767; else if (dx < -32767) dx = -32767;
  if (dy > 32767) dy = 32767; else if (dy < -32767) dy = -32767;
  if (dx || dy) push_input(v, BV_IN_REL_MOVE, 0, (int)dx * 65536, (int)dy * 65536, 0);
}

View *g_main_view; // for the desktop switch notice, which carries no pointer of ours
void CALLBACK desktop_switched(HWINEVENTHOOK, DWORD, HWND, LONG, LONG, DWORD, DWORD) {
  // UAC, the lock screen and Ctrl+Alt+Del take the keyboard without taking focus away.
  View *v = g_main_view;
  if (!v) return;
  if (v->captured) let_go(v, WHY_FOCUS); else if (v->focused) release_all(v);
  memset(v->muted, 0, sizeof v->muted);
}

void focus(View *v, bool on) {
  if (v->focused == on) return;
  v->focused = on;
  if (!on) { let_go(v, WHY_FOCUS); release_all(v); }
  // A key already down when the window comes to the front was not meant for the host.
  for (UINT i = 0; i < 256; i++) v->muted[i] = false;
  if (on) for (uint32_t i = 1; i < 256; i++) {
    UINT vk = MapVirtualKeyW(bvw_scan_from_hid(i), MAPVK_VSC_TO_VK_EX);
    if (vk && GetAsyncKeyState(vk) < 0) v->muted[i] = true;
  }
  hook_set(v, on && grabbing(v));
  push(v, BV_EV_FOCUS, on);
  if (on) { v->locks = locks_now(); tell_locks(v); }
}

void fullscreen(View *v, bool on) {
  bool is = !(GetWindowLongPtrW(v->hwnd, GWL_STYLE) & WS_CAPTION);
  if (is == on) return;
  LONG_PTR vis = GetWindowLongPtrW(v->hwnd, GWL_STYLE) & WS_VISIBLE;
  if (on) {
    GetWindowPlacement(v->hwnd, &v->placed);
    MONITORINFO m = {sizeof m};
    GetMonitorInfoW(MonitorFromWindow(v->hwnd, MONITOR_DEFAULTTONEAREST), &m);
    SetWindowLongPtrW(v->hwnd, GWL_STYLE, WS_POPUP | vis);
    SetWindowPos(v->hwnd, HWND_TOP, m.rcMonitor.left, m.rcMonitor.top, m.rcMonitor.right - m.rcMonitor.left, m.rcMonitor.bottom - m.rcMonitor.top, SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
  } else {
    SetWindowLongPtrW(v->hwnd, GWL_STYLE, WS_OVERLAPPEDWINDOW | vis);
    if (!vis) v->placed.showCmd = SW_HIDE;
    SetWindowPlacement(v->hwnd, &v->placed);
    SetWindowPos(v->hwnd, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE);
  }
}

LRESULT CALLBACK wnd_proc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
  auto *v = (View *)GetWindowLongPtrW(h, GWLP_USERDATA);
  if (m == WM_NCCREATE) SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)((CREATESTRUCTW *)lp)->lpCreateParams);
  if (!v) return DefWindowProcW(h, m, wp, lp);
  // Typed or clicked while this program hung: too late to be meant for the host.
  if ((m == WM_KEYDOWN || m == WM_SYSKEYDOWN || m == WM_LBUTTONDOWN || m == WM_RBUTTONDOWN || m == WM_MBUTTONDOWN || m == WM_XBUTTONDOWN) && GetTickCount() - (DWORD)GetMessageTime() > kStuckMs) return 0;
  int x = GET_X_LPARAM(lp), y = GET_Y_LPARAM(lp);
  switch (m) {
    case WM_CLOSE: push(v, BV_EV_CLOSE); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: { PAINTSTRUCT ps; BeginPaint(h, &ps); EndPaint(h, &ps); Lock l(v->gpu); draw(v); return 0; }
    case WM_SIZE:
      if (wp == SIZE_MINIMIZED) return 0;
      { Lock l(v->gpu); resized(v, LOWORD(lp), HIWORD(lp)); }
      if (v->captured) { confine(v); place_let_go(v); }
      push(v, BV_EV_RESIZE, LOWORD(lp), HIWORD(lp), (int)GetDpiForWindow(h) * 1000 / 96);
      return 0;
    case WM_MOVE: if (v->captured) { confine(v); place_let_go(v); } return 0;
    case WM_INPUT: raw_input(v, (HRAWINPUT)lp); break; // DefWindowProc frees it
    case WM_BV_LET_GO:
      if (!v->captured) { raw_mouse(nullptr); hook_set(v, v->focused && grabbing(v)); Lock l(v->gpu); draw(v); }
      SendMessageW(h, WM_BV_CURSOR, 0, 0);
      return 0;
    case WM_DPICHANGED: {
      auto *r = (RECT *)lp;
      SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
      RECT c; GetClientRect(h, &c);
      push(v, BV_EV_RESIZE, c.right, c.bottom, (int)LOWORD(wp) * 1000 / 96);
      return 0;
    }
    case WM_GETMINMAXINFO: { UINT d = GetDpiForWindow(h); ((MINMAXINFO *)lp)->ptMinTrackSize = {(LONG)(320 * d / 96), (LONG)(200 * d / 96)}; return 0; }
    case WM_SETFOCUS: focus(v, true); return 0;
    case WM_KILLFOCUS: focus(v, false); return 0;
    case WM_CAPTURECHANGED:
      if (v->buttons && (HWND)lp != h) release_all(v);
      return 0;
    case WM_MOUSEMOVE: mouse(v, h, x, y, 0, false); return 0;
    case WM_MOUSELEAVE:
      v->tracking = false;
      if (v->over_overlay) { v->over_overlay = false; push(v, BV_EV_OVERLAY, 0, 0, 3); }
      return 0;
    case WM_LBUTTONDOWN: case WM_LBUTTONUP: mouse(v, h, x, y, 1, m == WM_LBUTTONDOWN); return 0;
    case WM_MBUTTONDOWN: case WM_MBUTTONUP: mouse(v, h, x, y, 2, m == WM_MBUTTONDOWN); return 0;
    case WM_RBUTTONDOWN: case WM_RBUTTONUP: mouse(v, h, x, y, 3, m == WM_RBUTTONDOWN); return 0;
    case WM_XBUTTONDOWN: case WM_XBUTTONUP: mouse(v, h, x, y, GET_XBUTTON_WPARAM(wp) == XBUTTON1 ? 4 : 5, m == WM_XBUTTONDOWN); return TRUE;
    case WM_MOUSEWHEEL: push_input(v, BV_IN_SCROLL, 0, 0, -GET_WHEEL_DELTA_WPARAM(wp), 0, v->captured ? BV_IN_NO_POS : 0); return 0;
    case WM_MOUSEHWHEEL: push_input(v, BV_IN_SCROLL, 0, GET_WHEEL_DELTA_WPARAM(wp), 0, 0, v->captured ? BV_IN_NO_POS : 0); return 0;
    case WM_KEYDOWN: case WM_SYSKEYDOWN: case WM_KEYUP: case WM_SYSKEYUP: { // only when the hook isn't on
      if (wp == VK_PACKET) return 0; // TranslateMessage turns it into WM_CHAR
      if (wp == VK_F4 && m == WM_SYSKEYDOWN) break;
      bool ext = lp >> 24 & 1;
      uint32_t scan = lp >> 16 & 0xff;
      uint32_t hid = bvw_hid_from_scan(scan, ext && scan != 0x36);
      bool down = m == WM_KEYDOWN || m == WM_SYSKEYDOWN;
      if (lock_bit(hid) && v->hook_thread) return 0; // the hook has sent it
      if (hid == 0x46 && !down && !v->keys[hid]) key(v, hid, true); // Print Screen only reports its release
      key(v, hid, down);
      return 0;
    }
    case WM_CHAR: { // injected text, such as a touch keyboard or dictation
      static wchar_t high;
      if (wp >= 0xd800 && wp < 0xdc00) { high = (wchar_t)wp; return 0; }
      uint32_t c = (uint32_t)wp;
      if (c >= 0xdc00 && c < 0xe000) { if (!high) return 0; c = 0x10000 + ((high - 0xd800u) << 10) + (c - 0xdc00); }
      high = 0;
      push_input(v, BV_IN_TEXT, c, 0, 0, 0);
      return 0;
    }
    case WM_SYSCOMMAND: if ((wp & 0xfff0) == SC_KEYMENU) return 0; break; // Alt never opens a menu
    case WM_SETCURSOR:
      if (v->captured) { SetCursor(nullptr); return TRUE; }
      if (LOWORD(lp) == HTCLIENT) {
        Lock l(v->clock);
        SetCursor(v->over_overlay ? LoadCursorW(nullptr, IDC_ARROW) : !v->cursor_visible ? nullptr : v->cursor ? v->cursor : LoadCursorW(nullptr, IDC_ARROW));
        return TRUE;
      }
      break;
    case WM_BV_CURSOR: {
      POINT p; RECT c;
      GetCursorPos(&p); GetClientRect(h, &c);
      if (WindowFromPoint(p) == h && ScreenToClient(h, &p) && PtInRect(&c, p)) SendMessageW(h, WM_SETCURSOR, (WPARAM)h, MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
      return 0;
    }
  }
  return DefWindowProcW(h, m, wp, lp);
}

DWORD WINAPI draw_loop(void *arg) {
  View *v = (View *)arg;
  bool sync = env_on(L"BLOODVNC_GPU_SYNC"); // for measuring only
  // While captured, the host's pointer is part of the picture. It goes along with the next one while video is flowing,
  // and gets a drawing of its own only when no picture comes.
  const uint64_t ms = 1000000, video_gap = 25 * ms, pointer_gap = 8 * ms;
  uint64_t picture_at = 0, drawn_at = 0;
  bool moved = false;
  for (;;) {
    uint64_t at = picture_at + video_gap > drawn_at + pointer_gap ? picture_at + video_gap : drawn_at + pointer_gap, now = bvw_now_ns();
    WaitForSingleObject(v->next_ready, !moved ? INFINITE : at > now ? (DWORD)((at - now + ms - 1) / ms) : 0);
    {
      Lock l(v->clock);
      if (v->remote_moved) { moved = true; v->remote_moved = false; }
    }
    if (!v->captured) moved = false;
    bool due = moved && bvw_now_ns() >= at;
    HRESULT hr = S_OK;
    bool drew = false;
    {
      Picture pic;
      Lock gl(v->gpu);
      bv_frame f;
      uint64_t t0, t1;
      bool fresh;
      {
        Lock l(v->next_lock);
        if (v->stop) return 0;
        fresh = v->has_next;
        if (fresh) { swap(v->next, pic); f = v->next_info; t0 = v->next_t0; t1 = v->next_t1; v->has_next = false; }
      }
      if (fresh) {
        hr = v->dev ? take_picture(v, pic) : DXGI_ERROR_DEVICE_REMOVED;
        if (SUCCEEDED(hr)) { v->vid_w = f.width; v->vid_h = f.height; v->frame_flags = f.flags; v->has_frame = true; }
      }
      if (SUCCEEDED(hr) && (fresh || due)) {
        hr = draw(v);
        drew = true;
        if (sync && SUCCEEDED(hr)) { v->ctx->End(v->done.p); BOOL ok; while (v->ctx->GetData(v->done.p, &ok, sizeof ok, 0) == S_FALSE) YieldProcessor(); }
      }
      if (fresh && SUCCEEDED(hr)) {
        uint64_t t2 = bvw_now_ns();
        if (v->stats.last_id && f.id > v->stats.last_id + 1) v->stats.dropped += f.id - v->stats.last_id - 1;
        v->stats.last_id = f.id; v->stats.decode_ns = t1 - t0; v->stats.present_ns = t2 - t0;
        v->stats.presented_at_ns = picture_at = t2;
      }
    }
    if (drew) {
      drawn_at = bvw_now_ns();
      if (moved && v->captured) place_let_go(v);
      moved = false;
    }
    if (FAILED(hr)) { // driver update, sleep or a GPU switch
      {
        Lock dl(v->dec_lock);
        Lock gl(v->gpu);
        { Lock l(v->next_lock); Picture none; swap(v->next, none); v->has_next = false; }
        v->decoder.close();
        v->need_key = true;
        gfx_close(v);
        hr = gfx_open(v);
      }
      if (FAILED(hr)) Sleep(250); // the graphics driver is still coming back
      push(v, BV_EV_NEED_KEY);
    }
  }
}

void destroy(View *v) {
  let_go(v, WHY_FLAG);
  if (v->switch_hook) UnhookWinEvent(v->switch_hook);
  if (g_main_view == v) g_main_view = nullptr;
  hook_set(v, false);
  if (v->draw_thread) {
    { Lock l(v->next_lock); v->stop = true; }
    SetEvent(v->next_ready);
    WaitForSingleObject(v->draw_thread, INFINITE);
    CloseHandle(v->draw_thread);
  }
  if (v->next_ready) CloseHandle(v->next_ready);
  if (v->hwnd) { SetWindowLongPtrW(v->hwnd, GWLP_USERDATA, 0); }
  v->decoder.close();
  gfx_close(v);
  if (v->hwnd) DestroyWindow(v->hwnd);
  if (v->cursor) DestroyCursor(v->cursor);
  if (v->icon) DestroyIcon(v->icon);
  if (v->small_icon) DestroyIcon(v->small_icon);
  if (v->wake) CloseHandle(v->wake);
  free(v->over_px);
  free(v->remote_px);
  delete v;
}

int32_t open_decoder(View *v, const bv_frame *f) {
  v->need_key = true;
  int32_t r = BV_E_UNSUPPORTED;
  if (f->codec == BV_CODEC_AV1) { // never on the CPU: the host has HEVC or H.264, which cost less there
    r = v->decoder.open(f->codec, f->width, f->height, v->dev.p, true);
    if (r < 0) bvw_av1_failed();
    v->dec_w = f->width; v->dec_h = f->height; v->codec = f->codec;
    return r;
  }
  if (!v->tried_software && !env_on(L"BLOODVNC_SOFTWARE_DECODE")) r = v->decoder.open(f->codec, f->width, f->height, v->dev.p, true);
  if (r < 0) { v->tried_software = true; r = v->decoder.open(f->codec, f->width, f->height, nullptr, false); }
  v->dec_w = f->width; v->dec_h = f->height; v->codec = f->codec;
  return r;
}

} // namespace

// ---- ABI -----------------------------------------------------------------------------------------

// Microsoft's HEVC decoder can hold pictures back (10 of them, measured), so a still screen would miss its last change.
extern "C" int32_t bv_view_codecs(void) {
  int32_t m = bvw_decoder_codecs();
  return m & BV_CODEC_H264 ? m | BV_CODEC_H264_FIRST : m;
}

extern "C" int32_t bv_view_open(const bv_view_config *cfg, const uint8_t *title, size_t title_len, uint64_t *out) {
  if (!cfg || !out) return bvw_fail(BV_E_INVALID, "missing view settings");
  int slot = -1;
  for (int i = 0; i < kMaxViews && slot < 0; i++) if (!g_slots[i].v) slot = i;
  if (slot < 0) return bvw_fail(BV_E_FAIL, "too many views");
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  bvw_mf();
  HINSTANCE inst = GetModuleHandleW(nullptr);
  View *v = new View;
  v->flags = cfg->flags; v->codec = cfg->codec;
  v->wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  static ATOM cls;
  if (!cls) {
    WNDCLASSEXW wc = {sizeof wc};
    wc.lpfnWndProc = wnd_proc; wc.hInstance = inst; wc.lpszClassName = L"BloodVNC.View";
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    cls = RegisterClassExW(&wc);
  }
  wchar_t name[256];
  bvw_wide(title, title_len < 255 ? title_len : 255, name, 256);

  POINT at;
  GetCursorPos(&at);
  HMONITOR mon = MonitorFromPoint(at, MONITOR_DEFAULTTOPRIMARY); // open where the person is looking
  MONITORINFO mi = {sizeof mi};
  GetMonitorInfoW(mon, &mi);
  int aw = mi.rcWork.right - mi.rcWork.left, ah = mi.rcWork.bottom - mi.rcWork.top;
  v->hwnd = CreateWindowExW(0, L"BloodVNC.View", name, WS_OVERLAPPEDWINDOW, mi.rcWork.left, mi.rcWork.top, 640, 400, nullptr, nullptr, inst, v);
  if (!v->hwnd) { destroy(v); return bvw_fail(BV_E_FAIL, "could not create a window", HRESULT_FROM_WIN32(GetLastError())); }
  UINT dpi = GetDpiForWindow(v->hwnd);
  RECT frame = {0, 0, 0, 0};
  AdjustWindowRectExForDpi(&frame, WS_OVERLAPPEDWINDOW, FALSE, 0, dpi);
  int fw = frame.right - frame.left, fh = frame.bottom - frame.top;
  int64_t w = cfg->width ? cfg->width : aw * 4 / 5, h = cfg->height ? cfg->height : ah * 4 / 5;
  if (w > aw - fw) { h = h * (aw - fw) / w; w = aw - fw; } // fit the screen, keep the shape
  if (h > ah - fh) { w = w * (ah - fh) / h; h = ah - fh; }
  SetWindowPos(v->hwnd, nullptr, mi.rcWork.left + (aw - (int)w - fw) / 2, mi.rcWork.top + (ah - (int)h - fh) / 2, (int)w + fw, (int)h + fh, SWP_NOZORDER | SWP_NOACTIVATE);
  BOOL dark = TRUE;
  DwmSetWindowAttribute(v->hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof dark);
  v->icon = bvw_icon(BVW_ICON_APP, GetSystemMetricsForDpi(SM_CXICON, dpi));
  v->small_icon = bvw_icon(BVW_ICON_APP, GetSystemMetricsForDpi(SM_CXSMICON, dpi));
  SendMessageW(v->hwnd, WM_SETICON, ICON_BIG, (LPARAM)v->icon);
  SendMessageW(v->hwnd, WM_SETICON, ICON_SMALL, (LPARAM)v->small_icon);
  RECT c;
  GetClientRect(v->hwnd, &c);
  HRESULT hr;
  { Lock l(v->gpu); v->client_w = c.right; v->client_h = c.bottom; hr = gfx_open(v); }
  if (FAILED(hr)) { destroy(v); return bvw_fail(BV_E_UNSUPPORTED, "could not start graphics", hr); }
  v->next_ready = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  v->draw_thread = CreateThread(nullptr, 0, draw_loop, v, 0, nullptr);
  if (!v->draw_thread) { destroy(v); return bvw_fail(BV_E_FAIL, "could not start drawing"); }
  SetThreadPriority(v->draw_thread, THREAD_PRIORITY_ABOVE_NORMAL);
  { Lock l(g_slots[slot].lock); g_slots[slot].v = v; }
  *out = (uint64_t)slot + 1;
  g_main_view = v;
  InterlockedExchange64(&v->polled, (LONG64)GetTickCount64());
  v->switch_hook = SetWinEventHook(EVENT_SYSTEM_DESKTOPSWITCH, EVENT_SYSTEM_DESKTOPSWITCH, nullptr, desktop_switched, 0, 0, WINEVENT_OUTOFCONTEXT);
  if (cfg->flags & BV_VIEW_FULLSCREEN) fullscreen(v, true);
  if (!(cfg->flags & BV_VIEW_HIDDEN)) { ShowWindow(v->hwnd, SW_SHOWNORMAL); SetForegroundWindow(v->hwnd); }
  push(v, BV_EV_RESIZE, v->client_w, v->client_h, (int)dpi * 1000 / 96);
  return 0;
}

extern "C" int32_t bv_view_submit(uint64_t view, const bv_frame *f, const uint8_t *data, size_t len) {
  Use u(view);
  View *v = u.v;
  if (!v) return bvw_fail(BV_E_GONE, "the view is closed");
  if (!f || !data || !f->width || !f->height || f->width > 16384 || f->height > 16384) return bvw_fail(BV_E_INVALID, "bad frame");
  uint64_t t0 = bvw_now_ns();
  Lock dl(v->dec_lock);
  if (f->codec == BV_CODEC_AV1 && !(bvw_decoder_codecs() & BV_CODEC_AV1)) return bvw_fail(BV_E_UNSUPPORTED, "this PC doesn't decode AV1");
  if (!v->decoder.ready() || v->codec != f->codec || v->dec_w != f->width || v->dec_h != f->height) {
    if (!(f->flags & BV_FRAME_KEY)) return BV_E_AGAIN;
    int32_t r = open_decoder(v, f);
    if (r < 0) return r;
  }
  if (v->need_key && !(f->flags & BV_FRAME_KEY)) return BV_E_AGAIN;
  Picture pic;
  int32_t got = v->decoder.decode(data, len, f->id, &pic);
  if (f->codec == BV_CODEC_AV1) { // a picture held back is as bad as none
    if (got > 0) v->av1_fails = 0;
    else if (++v->av1_fails == 3) bvw_av1_failed(); // the core then asks for another format
    if (got <= 0) { v->decoder.close(); return BV_E_AGAIN; }
  }
  if (got < 0 && v->decoder.hardware()) { // the GPU decoder failed: use the CPU from here on
    v->tried_software = true;
    v->decoder.close();
    return BV_E_AGAIN;
  }
  if (got < 0) { v->decoder.close(); return BV_E_AGAIN; }
  v->need_key = false;
  uint64_t t1 = bvw_now_ns();
  if (!got) return 0;

  {
    Lock l(v->next_lock);
    swap(v->next, pic); // an undrawn older picture is dropped here
    v->next_info = *f; v->next_t0 = t0; v->next_t1 = t1; v->has_next = true;
  }
  SetEvent(v->next_ready);
  return 0;
}

extern "C" int32_t bv_view_poll(uint64_t view, uint32_t timeout_ms, bv_event *ev, size_t max) {
  Use u(view);
  View *v = u.v;
  if (!v) return bvw_fail(BV_E_GONE, "the view is closed");
  if (!ev || !max) return bvw_fail(BV_E_INVALID, "no room for events");
  uint64_t end = GetTickCount64() + timeout_ms;
  for (;;) {
    InterlockedExchange64(&v->polled, (LONG64)GetTickCount64());
    MSG m;
    while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
      if (m.message != WM_KEYDOWN || m.wParam == VK_PACKET) { // plain keys travel as key codes, not text
        if (m.wParam == VK_PACKET) TranslateMessage(&m);
      }
      DispatchMessageW(&m);
    }
    // Something else may have switched a lock, or another program took the key.
    if (v->focused && !v->keys[0x39] && !v->keys[0x53] && GetTickCount64() - (uint64_t)v->lock_at > 500)
      if (LONG now = locks_now(); now != v->locks) { v->locks = now; tell_locks(v); }
    int32_t n = 0;
    {
      Lock l(v->qlock);
      while (v->qlen && (size_t)n < max) { ev[n++] = v->queue[v->qhead]; v->qhead = (v->qhead + 1) % kQueue; v->qlen--; }
    }
    if (n) return n;
    uint64_t now = GetTickCount64();
    if (now >= end) return 0;
    MsgWaitForMultipleObjectsEx(1, &v->wake, (DWORD)(end - now), QS_ALLINPUT, MWMO_INPUTAVAILABLE);
  }
}

extern "C" int32_t bv_view_set(uint64_t view, uint32_t flags) {
  Use u(view);
  View *v = u.v;
  if (!v) return bvw_fail(BV_E_GONE, "the view is closed");
  if (GetWindowThreadProcessId(v->hwnd, nullptr) != GetCurrentThreadId()) return bvw_fail(BV_E_INVALID, "bv_view_set needs the main thread on Windows");
  uint32_t was = v->flags;
  v->flags = flags & ~BV_VIEW_CAPTURE;
  if (!(flags & BV_VIEW_CAPTURE)) let_go(v, WHY_FLAG);
  if ((was ^ flags) & BV_VIEW_GRAB_KEYS) { release_all(v); hook_set(v, v->focused && grabbing(v)); }
  if ((was ^ flags) & BV_VIEW_FULLSCREEN) { fullscreen(v, flags & BV_VIEW_FULLSCREEN); push(v, BV_EV_FULLSCREEN, !!(flags & BV_VIEW_FULLSCREEN)); }
  if ((was ^ flags) & BV_VIEW_HIDDEN) { ShowWindow(v->hwnd, flags & BV_VIEW_HIDDEN ? SW_HIDE : SW_SHOW); if (!(flags & BV_VIEW_HIDDEN)) SetForegroundWindow(v->hwnd); }
  if (flags & BV_VIEW_CAPTURE) return capture_start(v);
  return 0;
}

extern "C" int32_t bv_view_title(uint64_t view, const uint8_t *title, size_t len) {
  Use u(view);
  if (!u.v) return bvw_fail(BV_E_GONE, "the view is closed");
  wchar_t name[256];
  bvw_wide(title, len < 255 ? len : 255, name, 256);
  SetWindowTextW(u.v->hwnd, name);
  return 0;
}

extern "C" int32_t bv_view_cursor(uint64_t view, const bv_cursor *c, const uint8_t *bgra, size_t len) {
  Use u(view);
  View *v = u.v;
  if (!v) return bvw_fail(BV_E_GONE, "the view is closed");
  if (!c) return bvw_fail(BV_E_INVALID, "no cursor");
  HCURSOR fresh = nullptr;
  if (bgra && len) {
    if (!c->width || !c->height || c->width > 512 || c->height > 512 || len < (size_t)c->width * c->height * 4) return bvw_fail(BV_E_INVALID, "bad cursor image");
    BITMAPV5HEADER h = {};
    h.bV5Size = sizeof h; h.bV5Width = (LONG)c->width; h.bV5Height = -(LONG)c->height; h.bV5Planes = 1; h.bV5BitCount = 32;
    h.bV5Compression = BI_BITFIELDS; h.bV5RedMask = 0xff0000; h.bV5GreenMask = 0xff00; h.bV5BlueMask = 0xff; h.bV5AlphaMask = 0xff000000;
    void *px = nullptr;
    HDC dc = GetDC(nullptr);
    HBITMAP color = CreateDIBSection(dc, (BITMAPINFO *)&h, DIB_RGB_COLORS, &px, nullptr, 0);
    ReleaseDC(nullptr, dc);
    HBITMAP mask = CreateBitmap((int)c->width, (int)c->height, 1, 1, nullptr);
    if (color && mask) {
      memcpy(px, bgra, (size_t)c->width * c->height * 4);
      ICONINFO ii = {FALSE, c->hot_x < c->width ? c->hot_x : 0, c->hot_y < c->height ? c->hot_y : 0, mask, color};
      fresh = (HCURSOR)CreateIconIndirect(&ii);
    }
    if (color) DeleteObject(color);
    if (mask) DeleteObject(mask);
    if (!fresh) return bvw_fail(BV_E_FAIL, "could not make the cursor");
  }
  HCURSOR old = nullptr;
  {
    Lock l(v->clock);
    if (fresh) { old = v->cursor; v->cursor = fresh; }
    v->cursor_visible = c->visible != 0;
    if (fresh) {
      size_t n = (size_t)c->width * c->height * 4;
      if (auto *px = (uint8_t *)malloc(n)) { memcpy(px, bgra, n); free(v->remote_px); v->remote_px = px; v->remote = *c; v->remote_new = true; }
    }
    v->remote.x = c->x; v->remote.y = c->y; v->remote.visible = c->visible;
    v->remote_moved = true;
  }
  if (v->captured && v->next_ready) SetEvent(v->next_ready); // never draw here: a busy mouse would hold up the video
  PostMessageW(v->hwnd, WM_BV_CURSOR, 0, 0);
  if (old) DestroyCursor(old);
  return 0;
}

extern "C" int32_t bv_view_overlay(uint64_t view, int32_t x, int32_t y, uint32_t w, uint32_t h, const uint8_t *bgra, size_t len) {
  Use u(view);
  View *v = u.v;
  if (!v) return bvw_fail(BV_E_GONE, "the view is closed");
  if (w && (!h || !bgra || w > 8192 || h > 8192 || len < (size_t)w * h * 4)) return bvw_fail(BV_E_INVALID, "bad overlay");
  Lock l(v->gpu);
  v->over_x = x; v->over_y = y;
  if (!w) { free(v->over_px); v->over_px = nullptr; v->over_w = v->over_h = 0; v->over_srv.reset(); v->over_tex.reset(); }
  else {
    bool same = v->over_px && v->over_w == w && v->over_h == h;
    if (!same) { free(v->over_px); v->over_px = (uint8_t *)malloc((size_t)w * h * 4); v->over_w = w; v->over_h = h; }
    if (!v->over_px) { v->over_w = v->over_h = 0; return bvw_fail(BV_E_FAIL, "out of memory"); }
    memcpy(v->over_px, bgra, (size_t)w * h * 4);
    HRESULT hr = S_OK;
    if (same && v->over_tex) v->ctx->UpdateSubresource(v->over_tex.p, 0, nullptr, bgra, w * 4, 0);
    else hr = overlay_upload(v);
    if (FAILED(hr)) return bvw_fail(BV_E_FAIL, "could not draw the overlay", hr);
  }
  draw(v);
  return 0;
}

extern "C" int32_t bv_view_get_stats(uint64_t view, bv_view_stats *out) {
  Use u(view);
  if (!u.v || !out) return bvw_fail(BV_E_GONE, "the view is closed");
  Lock l(u.v->gpu);
  *out = u.v->stats;
  out->hardware = u.v->decoder.hardware() && !u.v->soft_gpu;
  return 0;
}

extern "C" int32_t bv_view_close(uint64_t view) {
  if (!view || view > kMaxViews) return bvw_fail(BV_E_GONE, "the view is closed");
  Slot &s = g_slots[view - 1];
  View *v;
  { Lock l(s.lock); v = s.v; s.v = nullptr; }
  if (!v) return bvw_fail(BV_E_GONE, "the view is closed");
  destroy(v);
  return 0;
}
