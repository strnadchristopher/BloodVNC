// HOST for Windows: desktop duplication, H.264, SendInput, and a visible "connected" sign.
//
// One thread calls stream_next for a stream; recover, tune, cursor and input may come from others.
#include "encode.h"
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <stdlib.h>
#include <math.h>
#include <initializer_list>

namespace {

constexpr int kMaxStreams = 8, kMaxOutputs = 8;

const char kShader[] = R"(
cbuffer C : register(b0) { float4 rot; float2 off; float2 texel; };
Texture2D src : register(t0); SamplerState s : register(s0);
struct V { float4 p : SV_Position; float2 uv : TEXCOORD0; };
V vs(uint i : SV_VertexID) {
  V o; float2 q = float2(i & 1, i >> 1);
  o.uv = float2(dot(rot.xy, q), dot(rot.zw, q)) + off;
  o.p = float4(q * float2(2, -2) + float2(-1, 1), 0, 1); return o;
}
float4 copy(V i) : SV_Target { return float4(src.Sample(s, i.uv).rgb, 1); }
float luma(V i) : SV_Target { return dot(src.Sample(s, i.uv).rgb, float3(.2126, .7152, .0722)) * (219. / 255) + 16. / 255; }
float2 chroma(V i) : SV_Target {
  // Average the pair of rows, centred on the left column, where H.264 puts its chroma samples.
  float3 a = src.Sample(s, i.uv - float2(texel.x, 0)).rgb, b = src.Sample(s, i.uv).rgb;
  float3 c = (a + b) * .5; float y = dot(c, float3(.2126, .7152, .0722));
  return float2((c.b - y) / 1.8556, (c.r - y) / 1.5748) * (224. / 255) + 128. / 255;
}
)";
struct Constants { float rot[4], off[2], texel[2]; };

struct Output {
  Com<IDXGIOutput1> out;
  Com<IDXGIOutputDuplication> dup;
  Com<ID3D11Texture2D> copy; // rotated screens go through here
  Com<ID3D11ShaderResourceView> copy_srv;
  RECT rect = {};
  DXGI_MODE_ROTATION rotation = DXGI_MODE_ROTATION_IDENTITY;
};

struct Stream {
  bv_stream_config cfg = {};
  RECT rect = {}; // what is shown, in desktop coordinates; read by input threads under `lock`
  SRWLOCK lock = SRWLOCK_INIT;
  Com<ID3D11Device> dev;
  Com<ID3D11DeviceContext> ctx;
  Com<ID3D11VertexShader> vs;
  Com<ID3D11PixelShader> ps_copy, ps_luma, ps_chroma;
  Com<ID3D11SamplerState> sampler;
  Com<ID3D11Buffer> constants;
  Com<ID3D11Texture2D> canvas, nv12, y, uv, y_read, uv_read;
  Com<ID3D11ShaderResourceView> canvas_srv;
  Com<ID3D11RenderTargetView> canvas_rtv, y_rtv, uv_rtv;
  Output outs[kMaxOutputs];
  int count = 0;
  bool open = false, dirty = false, resized = false, no_hardware = false, no_av1 = false;
  Encoder enc;
  uint32_t w = 0, h = 0, fps = 60, kbps = 0;
  uint64_t id = 0, captured = 0, last_sent = 0;
  const uint8_t *pending = nullptr; // an encoded frame the caller had no room for
  int32_t pending_len = 0;
  bv_frame pending_info = {};
  volatile LONG want_key = 1, new_kbps = 0, new_fps = 0;

  // Cursor
  SRWLOCK clock = SRWLOCK_INIT;
  HANDLE cursor_event = nullptr;
  uint8_t *shape = nullptr;
  uint32_t sw = 0, sh = 0, shot_x = 0, shot_y = 0;
  uint64_t serial = 0;
  int cx = 0, cy = 0, cursor_output = -1;
  bool cvisible = false, cmoved = false;
};

struct Slot { SRWLOCK lock = SRWLOCK_INIT; Stream *s = nullptr; };
Slot g_streams[kMaxStreams];
struct Use {
  Slot *slot = nullptr;
  Stream *s = nullptr;
  explicit Use(uint64_t h) {
    if (!h || h > kMaxStreams) return;
    slot = &g_streams[h - 1];
    AcquireSRWLockShared(&slot->lock);
    s = slot->s;
  }
  ~Use() { if (slot) ReleaseSRWLockShared(&slot->lock); }
};
int32_t gone() { return bvw_fail(BV_E_GONE, "the stream is closed"); }

// As a service, follow the desktop that has the keyboard: the user's, the sign-in screen or UAC.
// As a normal program this only ever succeeds for the user's own desktop.
bool join_input_desktop() {
  static thread_local HDESK held;
  HDESK d = OpenInputDesktop(0, FALSE, GENERIC_ALL);
  if (!d) return false;
  wchar_t now[64] = L"", want[64] = L"";
  DWORD n;
  GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME, now, sizeof now, &n);
  GetUserObjectInformationW(d, UOI_NAME, want, sizeof want, &n);
  if (!wcscmp(now, want)) { CloseDesktop(d); return true; }
  if (!SetThreadDesktop(d)) { CloseDesktop(d); return false; }
  if (held) CloseDesktop(held);
  held = d;
  return true;
}

// ---- Monitors ---------------------------------------------------------------------------------

struct Mon { int64_t id; RECT r; uint32_t scale, refresh, transform; bool primary; wchar_t dev[32]; };
struct Mons { Mon m[16]; int n; };

BOOL CALLBACK add_mon(HMONITOR h, HDC, LPRECT, LPARAM p) {
  auto *l = (Mons *)p;
  MONITORINFOEXW mi = {};
  mi.cbSize = sizeof mi;
  if (l->n == 16 || !GetMonitorInfoW(h, &mi)) return TRUE;
  Mon &m = l->m[l->n++];
  m = {};
  const wchar_t *d = mi.szDevice;
  while (*d && (*d < L'0' || *d > L'9')) d++;
  m.id = _wtoi(d);
  m.r = mi.rcMonitor;
  m.primary = mi.dwFlags & MONITORINFOF_PRIMARY;
  wcscpy_s(m.dev, 32, mi.szDevice);
  static HRESULT(WINAPI * dpi)(HMONITOR, int, UINT *, UINT *);
  static bool looked;
  if (!looked) { looked = true; if (HMODULE s = LoadLibraryExW(L"shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) *(FARPROC *)&dpi = GetProcAddress(s, "GetDpiForMonitor"); }
  UINT x = 96, y = 96;
  if (dpi) dpi(h, 0, &x, &y);
  m.scale = x * 1000 / 96;
  DEVMODEW dm = {};
  dm.dmSize = sizeof dm;
  if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm)) { m.refresh = dm.dmDisplayFrequency; m.transform = dm.dmDisplayOrientation; }
  if (m.refresh < 2) m.refresh = 60;
  return TRUE;
}
void list_mons(Mons *l) {
  l->n = 0;
  // Real pixels on this thread, whatever the program as a whole asked for.
  DPI_AWARENESS_CONTEXT was = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  EnumDisplayMonitors(nullptr, nullptr, add_mon, (LPARAM)l);
  if (was) SetThreadDpiAwarenessContext(was);
}

// ---- Capture ----------------------------------------------------------------------------------

HRESULT shaders(Stream *s) {
  HMODULE m = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  auto fn = m ? (pD3DCompile)(void *)GetProcAddress(m, "D3DCompile") : nullptr;
  if (!fn) return E_NOTIMPL;
  auto build = [&](const char *entry, const char *target, Com<ID3DBlob> &b) {
    return fn(kShader, sizeof kShader - 1, nullptr, nullptr, nullptr, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, b.out(), nullptr);
  };
  Com<ID3DBlob> b;
  HRESULT hr = build("vs", "vs_4_0", b);
  if (SUCCEEDED(hr)) hr = s->dev->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, s->vs.out());
  struct { const char *name; Com<ID3D11PixelShader> *ps; } list[] = {{"copy", &s->ps_copy}, {"luma", &s->ps_luma}, {"chroma", &s->ps_chroma}};
  for (auto &e : list) {
    if (SUCCEEDED(hr)) hr = build(e.name, "ps_4_0", b);
    if (SUCCEEDED(hr)) hr = s->dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, e.ps->out());
  }
  D3D11_SAMPLER_DESC sd = {};
  sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
  sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  if (SUCCEEDED(hr)) hr = s->dev->CreateSamplerState(&sd, s->sampler.out());
  D3D11_BUFFER_DESC cd = {sizeof(Constants), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
  if (SUCCEEDED(hr)) hr = s->dev->CreateBuffer(&cd, nullptr, s->constants.out());
  return hr;
}

void draw(Stream *s, ID3D11RenderTargetView *to, float x, float y, float w, float h, ID3D11PixelShader *ps, ID3D11ShaderResourceView *from, const Constants &c) {
  D3D11_VIEWPORT vp = {x, y, w, h, 0, 1};
  s->ctx->UpdateSubresource(s->constants.p, 0, nullptr, &c, 0, 0);
  s->ctx->OMSetRenderTargets(1, &to, nullptr);
  s->ctx->RSSetViewports(1, &vp);
  s->ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
  s->ctx->VSSetShader(s->vs.p, nullptr, 0);
  s->ctx->VSSetConstantBuffers(0, 1, &s->constants.p);
  s->ctx->PSSetConstantBuffers(0, 1, &s->constants.p);
  s->ctx->PSSetShader(ps, nullptr, 0);
  s->ctx->PSSetSamplers(0, 1, &s->sampler.p);
  s->ctx->PSSetShaderResources(0, 1, &from);
  s->ctx->Draw(4, 0);
  ID3D11ShaderResourceView *none = nullptr;
  s->ctx->PSSetShaderResources(0, 1, &none);
  s->ctx->OMSetRenderTargets(0, nullptr, nullptr);
}

void capture_close(Stream *s) {
  s->enc.close();
  for (int i = 0; i < s->count; i++) { Output &o = s->outs[i]; o.dup.reset(); o.out.reset(); o.copy_srv.reset(); o.copy.reset(); }
  s->count = 0;
  s->canvas_srv.reset(); s->canvas_rtv.reset(); s->canvas.reset();
  s->y_rtv.reset(); s->uv_rtv.reset(); s->nv12.reset(); s->y.reset(); s->uv.reset(); s->y_read.reset(); s->uv_read.reset();
  s->vs.reset(); s->ps_copy.reset(); s->ps_luma.reset(); s->ps_chroma.reset(); s->sampler.reset(); s->constants.reset();
  s->ctx.reset(); s->dev.reset();
  s->open = false; s->pending = nullptr;
}

HRESULT texture(Stream *s, uint32_t w, uint32_t h, DXGI_FORMAT f, UINT bind, bool read, Com<ID3D11Texture2D> &t) {
  D3D11_TEXTURE2D_DESC d = {};
  d.Width = w; d.Height = h; d.MipLevels = d.ArraySize = 1; d.Format = f; d.SampleDesc.Count = 1; d.BindFlags = bind;
  if (read) { d.Usage = D3D11_USAGE_STAGING; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; }
  return s->dev->CreateTexture2D(&d, nullptr, t.out());
}

HRESULT encoder_open(Stream *s) {
  s->y_rtv.reset(); s->uv_rtv.reset(); s->nv12.reset(); s->y.reset(); s->uv.reset(); s->y_read.reset(); s->uv_read.reset();
  wchar_t v[2];
  bool cpu = s->no_hardware || GetEnvironmentVariableW(L"BLOODVNC_SOFTWARE_ENCODE", v, 2);
  if (s->enc.open(s->dev.p, s->w, s->h, s->fps, s->kbps, !cpu, (s->cfg.codecs & BV_CODEC_AV1) && !s->no_av1) < 0) return E_NOTIMPL;
  HRESULT hr;
  if (s->enc.hardware()) {
    hr = texture(s, s->w, s->h, DXGI_FORMAT_NV12, D3D11_BIND_RENDER_TARGET, false, s->nv12);
    D3D11_RENDER_TARGET_VIEW_DESC r = {};
    r.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    r.Format = DXGI_FORMAT_R8_UNORM;
    if (SUCCEEDED(hr)) hr = s->dev->CreateRenderTargetView(s->nv12.p, &r, s->y_rtv.out());
    r.Format = DXGI_FORMAT_R8G8_UNORM;
    if (SUCCEEDED(hr)) hr = s->dev->CreateRenderTargetView(s->nv12.p, &r, s->uv_rtv.out());
    if (SUCCEEDED(hr)) return hr;
    if (s->enc.codec() == BV_CODEC_AV1) s->no_av1 = true;
    else s->no_hardware = true; // an old GPU that can't draw into NV12
    return encoder_open(s);
  }
  hr = texture(s, s->w, s->h, DXGI_FORMAT_R8_UNORM, D3D11_BIND_RENDER_TARGET, false, s->y);
  if (SUCCEEDED(hr)) hr = texture(s, s->w / 2, s->h / 2, DXGI_FORMAT_R8G8_UNORM, D3D11_BIND_RENDER_TARGET, false, s->uv);
  if (SUCCEEDED(hr)) hr = texture(s, s->w, s->h, DXGI_FORMAT_R8_UNORM, 0, true, s->y_read);
  if (SUCCEEDED(hr)) hr = texture(s, s->w / 2, s->h / 2, DXGI_FORMAT_R8G8_UNORM, 0, true, s->uv_read);
  if (SUCCEEDED(hr)) hr = s->dev->CreateRenderTargetView(s->y.p, nullptr, s->y_rtv.out());
  if (SUCCEEDED(hr)) hr = s->dev->CreateRenderTargetView(s->uv.p, nullptr, s->uv_rtv.out());
  return hr;
}

static uint32_t own_kbps(const Stream *s) { return (uint32_t)((double)s->w * s->h * (s->fps > 60 ? 60 : s->fps) * .16 / 1000); }

int32_t capture_open(Stream *s) {
  capture_close(s);
  if (!join_input_desktop()) return bvw_fail(BV_E_AGAIN, "Windows is showing a screen only the service can share");
  Mons mons;
  list_mons(&mons);
  RECT want = {};
  uint32_t refresh = 60;
  bool any = false;
  for (int i = 0; i < mons.n; i++) {
    const Mon &m = mons.m[i];
    if (s->cfg.target_kind == BV_TARGET_MONITOR ? m.id != s->cfg.target_id : s->cfg.target_kind == BV_TARGET_LOGIN && !m.primary) continue;
    if (!any) want = m.r; else UnionRect(&want, &want, &m.r);
    if (m.refresh > refresh || !any) refresh = m.refresh;
    any = true;
  }
  if (!any) return bvw_fail(mons.n ? BV_E_GONE : BV_E_AGAIN, "that monitor isn't connected");

  Com<IDXGIFactory1> fac;
  HRESULT hr = CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)fac.out());
  if (FAILED(hr)) return bvw_fail(BV_E_FAIL, "could not start graphics", hr);
  int missed = 0;
  Com<IDXGIAdapter1> ad;
  for (UINT a = 0; fac->EnumAdapters1(a, ad.out()) == S_OK; a++) {
    Com<IDXGIOutput> o;
    for (UINT i = 0; ad->EnumOutputs(i, o.out()) == S_OK; i++) {
      DXGI_OUTPUT_DESC d;
      RECT both;
      o->GetDesc(&d);
      if (!d.AttachedToDesktop || !IntersectRect(&both, &d.DesktopCoordinates, &want) || !EqualRect(&both, &d.DesktopCoordinates)) continue;
      if (!s->dev) {
        const D3D_FEATURE_LEVEL lv[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
        for (UINT extra : {(UINT)D3D11_CREATE_DEVICE_VIDEO_SUPPORT, 0u}) {
          hr = D3D11CreateDevice(ad.p, D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT | extra, lv, 4, D3D11_SDK_VERSION, s->dev.out(), nullptr, s->ctx.out());
          if (SUCCEEDED(hr)) break;
        }
        if (FAILED(hr)) return bvw_fail(BV_E_FAIL, "could not start graphics", hr);
        Com<ID3D11Multithread> mt;
        if (SUCCEEDED(s->ctx.as(mt))) mt->SetMultithreadProtected(TRUE);
      }
      if (s->count == kMaxOutputs) break;
      Output &n = s->outs[s->count];
      n.rect = d.DesktopCoordinates; n.rotation = d.Rotation;
      hr = o.as(n.out);
      if (SUCCEEDED(hr)) hr = n.out->DuplicateOutput(s->dev.p, n.dup.out());
      if (hr == E_ACCESSDENIED || hr == DXGI_ERROR_SESSION_DISCONNECTED) { s->count++; capture_close(s); return bvw_fail(BV_E_AGAIN, "Windows isn't letting this screen be shared right now", hr); }
      if (FAILED(hr)) { n.out.reset(); missed++; continue; } // plugged into another GPU
      s->count++;
    }
  }
  if (!s->count) { capture_close(s); return bvw_fail(missed ? BV_E_UNSUPPORTED : BV_E_AGAIN, "Windows can't capture this screen", missed ? hr : S_OK); }

  uint32_t W = want.right - want.left, H = want.bottom - want.top;
  hr = texture(s, W, H, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, false, s->canvas);
  if (SUCCEEDED(hr)) hr = s->dev->CreateRenderTargetView(s->canvas.p, nullptr, s->canvas_rtv.out());
  if (SUCCEEDED(hr)) hr = s->dev->CreateShaderResourceView(s->canvas.p, nullptr, s->canvas_srv.out());
  if (SUCCEEDED(hr)) hr = shaders(s);
  // Fit the wanted size and what H.264 allows, keep the shape, never enlarge.
  double k = 1;
  if (s->cfg.width && s->cfg.height) k = fmin(k, fmin((double)s->cfg.width / W, (double)s->cfg.height / H));
  k = fmin(k, fmin(4096.0 / W, 4096.0 / H));
  k = fmin(k, sqrt(4096.0 * 2304.0 / ((double)W * H)));
  uint32_t w = (uint32_t)(W * k + .5) & ~1u, h = (uint32_t)(H * k + .5) & ~1u;
  w = w < 64 ? 64 : w; h = h < 64 ? 64 : h;
  s->resized = s->id && (w != s->w || h != s->h);
  s->w = w; s->h = h;
  s->fps = s->cfg.max_fps && s->cfg.max_fps < refresh ? s->cfg.max_fps : refresh;
  if (!s->kbps) s->kbps = s->cfg.bitrate_kbps ? s->cfg.bitrate_kbps : own_kbps(s);
  if (SUCCEEDED(hr)) hr = encoder_open(s);
  if (FAILED(hr)) { capture_close(s); return bvw_fail(hr == E_NOTIMPL ? BV_E_UNSUPPORTED : BV_E_FAIL, "could not set up the stream", hr); }
  const float black[4] = {0, 0, 0, 1};
  s->ctx->ClearRenderTargetView(s->canvas_rtv.p, black);
  { Lock l(s->lock); s->rect = want; }
  InterlockedExchange(&s->want_key, 1);
  s->open = true;
  return 0;
}

void cursor_shape(Stream *s, Output &o, UINT size) {
  auto *raw = (uint8_t *)malloc(size);
  if (!raw) return;
  DXGI_OUTDUPL_POINTER_SHAPE_INFO in;
  UINT need;
  if (SUCCEEDED(o.dup->GetFramePointerShape(size, raw, &need, &in))) {
    bool mono = in.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME;
    uint32_t w = in.Width, h = mono ? in.Height / 2 : in.Height;
    auto *px = w && h && w <= 512 && h <= 512 ? (uint8_t *)malloc((size_t)w * h * 4) : nullptr;
    if (px) {
      for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
          uint8_t *d = px + ((size_t)y * w + x) * 4;
          if (mono) {
            bool a = raw[y * in.Pitch + x / 8] >> (7 - x % 8) & 1, b = raw[(y + h) * in.Pitch + x / 8] >> (7 - x % 8) & 1;
            d[0] = d[1] = d[2] = !a && b ? 255 : 0; // "invert the screen" becomes black
            d[3] = a && !b ? 0 : 255;
          } else {
            const uint8_t *p = raw + (size_t)y * in.Pitch + x * 4;
            uint32_t al = p[3];
            if (in.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR) al = al ? (p[0] | p[1] | p[2] ? 255 : 0) : 255;
            for (int c = 0; c < 3; c++) d[c] = (uint8_t)(p[c] * al / 255);
            d[3] = (uint8_t)al;
          }
        }
      Lock l(s->clock);
      free(s->shape);
      s->shape = px; s->sw = w; s->sh = h; s->shot_x = in.HotSpot.x; s->shot_y = in.HotSpot.y;
      s->serial++;
    }
  }
  free(raw);
}

// Takes what's new from one screen. S_OK changed the picture, S_FALSE nothing to draw.
HRESULT grab(Stream *s, int i, UINT timeout) {
  Output &o = s->outs[i];
  DXGI_OUTDUPL_FRAME_INFO f;
  Com<IDXGIResource> res;
  HRESULT hr = o.dup->AcquireNextFrame(timeout, &f, res.out());
  if (hr == DXGI_ERROR_WAIT_TIMEOUT) return S_FALSE;
  if (FAILED(hr)) return hr;
  if (f.LastMouseUpdateTime.QuadPart) {
    if (f.PointerShapeBufferSize) cursor_shape(s, o, f.PointerShapeBufferSize);
    Lock l(s->clock);
    if (f.PointerPosition.Visible || s->cursor_output == i) {
      s->cvisible = f.PointerPosition.Visible;
      if (s->cvisible) {
        s->cursor_output = i;
        s->cx = o.rect.left + f.PointerPosition.Position.x + (int)s->shot_x;
        s->cy = o.rect.top + f.PointerPosition.Position.y + (int)s->shot_y;
      }
      s->cmoved = true;
    }
    SetEvent(s->cursor_event);
  }
  if (!f.LastPresentTime.QuadPart) { o.dup->ReleaseFrame(); return S_FALSE; } // only the pointer moved
  s->captured = bvw_now_ns();
  Com<ID3D11Texture2D> t;
  hr = res.as(t);
  if (SUCCEEDED(hr)) {
    D3D11_TEXTURE2D_DESC d;
    t->GetDesc(&d);
    float x = (float)(o.rect.left - s->rect.left), y = (float)(o.rect.top - s->rect.top);
    bool plain = o.rotation <= DXGI_MODE_ROTATION_IDENTITY && d.Format == DXGI_FORMAT_B8G8R8A8_UNORM;
    if (plain) s->ctx->CopySubresourceRegion(s->canvas.p, 0, (UINT)x, (UINT)y, 0, t.p, 0, nullptr);
    else {
      if (!o.copy) {
        hr = texture(s, d.Width, d.Height, d.Format, D3D11_BIND_SHADER_RESOURCE, false, o.copy);
        if (SUCCEEDED(hr)) hr = s->dev->CreateShaderResourceView(o.copy.p, nullptr, o.copy_srv.out());
      }
      if (SUCCEEDED(hr)) {
        s->ctx->CopyResource(o.copy.p, t.p);
        Constants c = {{1, 0, 0, 1}, {0, 0}, {0, 0}};
        if (o.rotation == DXGI_MODE_ROTATION_ROTATE90) c = {{0, 1, -1, 0}, {0, 1}, {0, 0}};
        else if (o.rotation == DXGI_MODE_ROTATION_ROTATE180) c = {{-1, 0, 0, -1}, {1, 1}, {0, 0}};
        else if (o.rotation == DXGI_MODE_ROTATION_ROTATE270) c = {{0, -1, 1, 0}, {1, 0}, {0, 0}};
        draw(s, s->canvas_rtv.p, x, y, (float)(o.rect.right - o.rect.left), (float)(o.rect.bottom - o.rect.top), s->ps_copy.p, o.copy_srv.p, c);
      }
    }
  }
  o.dup->ReleaseFrame();
  return hr;
}

int32_t encode(Stream *s, bool key) {
  Constants c = {{1, 0, 0, 1}, {0, 0}, {.5f / s->w, .5f / s->h}};
  draw(s, s->y_rtv.p, 0, 0, (float)s->w, (float)s->h, s->ps_luma.p, s->canvas_srv.p, c);
  draw(s, s->uv_rtv.p, 0, 0, (float)(s->w / 2), (float)(s->h / 2), s->ps_chroma.p, s->canvas_srv.p, c);
  if (s->enc.hardware()) { s->ctx->Flush(); return s->enc.encode(s->nv12.p, nullptr, 0, nullptr, 0, s->id, key); }
  s->ctx->CopyResource(s->y_read.p, s->y.p);
  s->ctx->CopyResource(s->uv_read.p, s->uv.p);
  D3D11_MAPPED_SUBRESOURCE a, b;
  HRESULT hr = s->ctx->Map(s->y_read.p, 0, D3D11_MAP_READ, 0, &a);
  if (FAILED(hr)) return bvw_fail(BV_E_FAIL, "could not read the picture", hr);
  hr = s->ctx->Map(s->uv_read.p, 0, D3D11_MAP_READ, 0, &b);
  int32_t r = FAILED(hr) ? bvw_fail(BV_E_FAIL, "could not read the picture", hr) : s->enc.encode(nullptr, (uint8_t *)a.pData, a.RowPitch, (uint8_t *)b.pData, b.RowPitch, s->id, key);
  if (SUCCEEDED(hr)) s->ctx->Unmap(s->uv_read.p, 0);
  s->ctx->Unmap(s->y_read.p, 0);
  return r;
}

// ---- Input ------------------------------------------------------------------------------------

SRWLOCK g_ilock = SRWLOCK_INIT;
bool g_keys[256];
uint32_t g_buttons;
int64_t g_rel_x, g_rel_y; // relative motion not sent yet, 16.16

void send_key(uint32_t hid, bool down) {
  INPUT i = {};
  i.type = INPUT_KEYBOARD;
  i.ki.dwFlags = down ? 0 : KEYEVENTF_KEYUP;
  if (hid == 0x48) i.ki.wVk = VK_PAUSE; // has no single scan code
  else if (hid == 0x46) i.ki.wVk = VK_SNAPSHOT;
  else if (hid == 0x53) i.ki.wVk = VK_NUMLOCK; // Windows reports it as extended but doesn't take it back that way
  else {
    uint32_t sc = bvw_scan_from_hid(hid);
    if (!sc) return;
    i.ki.wScan = (WORD)(sc & 0xff);
    i.ki.dwFlags |= KEYEVENTF_SCANCODE | (sc >> 8 ? KEYEVENTF_EXTENDEDKEY : 0);
  }
  SendInput(1, &i, sizeof i);
}
void send_button(uint32_t b, bool down) {
  static const DWORD on[] = {0, MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_MIDDLEDOWN, MOUSEEVENTF_RIGHTDOWN, MOUSEEVENTF_XDOWN, MOUSEEVENTF_XDOWN};
  if (GetSystemMetrics(SM_SWAPBUTTON)) b = b == 1 ? 3 : b == 3 ? 1 : b; // SendInput counts physical buttons
  INPUT i = {};
  i.type = INPUT_MOUSE;
  i.mi.dwFlags = down ? on[b] : on[b] << 1;
  if (b >= 4) i.mi.mouseData = b == 4 ? XBUTTON1 : XBUTTON2;
  SendInput(1, &i, sizeof i);
}
void tap_nothing() {
  INPUT none[2] = {};
  none[0].type = none[1].type = INPUT_KEYBOARD;
  none[0].ki.wVk = none[1].ki.wVk = 0xe8;
  none[1].ki.dwFlags = KEYEVENTF_KEYUP;
  SendInput(2, none, sizeof(INPUT));
}

void move_to(const RECT &r, int x, int y) {
  DPI_AWARENESS_CONTEXT was = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN), vw = GetSystemMetrics(SM_CXVIRTUALSCREEN), vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
  auto clamp = [](int v) { return v < 0 ? 0 : v > 65535 ? 65535 : v; };
  int64_t px = r.left + ((int64_t)clamp(x) * (r.right - r.left - 1) + 32767) / 65535 - vx;
  int64_t py = r.top + ((int64_t)clamp(y) * (r.bottom - r.top - 1) + 32767) / 65535 - vy;
  INPUT i = {};
  i.type = INPUT_MOUSE;
  // Aim at the middle of the pixel: Windows maps 0..65535 back to pixels by rounding down.
  i.mi.dx = vw > 0 ? (LONG)((px * 65536 + 32768) / vw) : 0;
  i.mi.dy = vh > 0 ? (LONG)((py * 65536 + 32768) / vh) : 0;
  i.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
  SendInput(1, &i, sizeof i);
  if (was) SetThreadDpiAwarenessContext(was);
}

// Caps Lock and Num Lock belong to everyone at this computer, so they go back to how they were when the viewer leaves.
static const struct { int vk; uint32_t hid; } kLocks[] = {{VK_CAPITAL, 0x39}, {VK_NUMLOCK, 0x53}}; // in BV_LOCK_* order
bool g_lock_on[2], g_lock_base[2], g_lock_used[2];
uint64_t g_lock_at[2];

bool lock_on(int i) { // g_ilock held
  // Windows needs a moment to take in a key we sent. Until then our own count is right.
  if (!g_lock_at[i] || GetTickCount64() - g_lock_at[i] > 300) g_lock_on[i] = GetKeyState(kLocks[i].vk) & 1;
  if (!g_lock_used[i]) { g_lock_used[i] = true; g_lock_base[i] = g_lock_on[i]; }
  return g_lock_on[i];
}
void lock_pressed(uint32_t hid) { // before each press that isn't a repeat
  for (int i = 0; i < 2; i++) if (hid == kLocks[i].hid) { g_lock_on[i] = !lock_on(i); g_lock_at[i] = GetTickCount64(); }
}
void lock_set(int i, bool on) {
  if (lock_on(i) == on) return;
  uint32_t k = kLocks[i].hid;
  if (g_keys[k]) { g_keys[k] = false; send_key(k, false); }
  lock_pressed(k);
  send_key(k, true); send_key(k, false);
}
void release_everything() { // g_ilock held
  bool mods = false, others = false;
  for (uint32_t k = 1; k < 256; k++) if (g_keys[k]) (k >= 0xe0 && k <= 0xe7 ? mods : others) = true;
  // Letting go of modifiers alone can switch the keyboard language or open Start. An unused key in between prevents it.
  if (mods && !others) tap_nothing();
  for (uint32_t k = 1; k < 256; k++) if (g_keys[k]) { g_keys[k] = false; send_key(k, false); }
  for (uint32_t b = 1; b <= 5; b++) if (g_buttons >> b & 1) send_button(b, false);
  g_buttons = 0;
  g_rel_x = g_rel_y = 0;
  for (int i = 0; i < 2; i++) if (g_lock_used[i]) { lock_set(i, g_lock_base[i]); g_lock_used[i] = false; }
}

// Windows keeps simulated keys down when the program that pressed them is killed. The next host lets them go.
void release_leftovers() {
  if (!join_input_desktop()) return;
  static const struct { int vk; DWORD up, data; } buttons[] = {{VK_LBUTTON, MOUSEEVENTF_LEFTUP, 0}, {VK_RBUTTON, MOUSEEVENTF_RIGHTUP, 0}, {VK_MBUTTON, MOUSEEVENTF_MIDDLEUP, 0}, {VK_XBUTTON1, MOUSEEVENTF_XUP, XBUTTON1}, {VK_XBUTTON2, MOUSEEVENTF_XUP, XBUTTON2}};
  for (auto &b : buttons) if (GetAsyncKeyState(b.vk) < 0) {
    INPUT i = {};
    i.type = INPUT_MOUSE; i.mi.dwFlags = b.up; i.mi.mouseData = b.data;
    SendInput(1, &i, sizeof i);
  }
  bool tapped = false;
  for (int vk = 8; vk < 255; vk++) {
    if ((vk >= VK_SHIFT && vk <= VK_MENU) || GetAsyncKeyState(vk) >= 0) continue; // the left and right ones follow
    if (!tapped) { tap_nothing(); tapped = true; }
    UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC_EX);
    INPUT i = {};
    i.type = INPUT_KEYBOARD; i.ki.wVk = (WORD)vk; i.ki.wScan = (WORD)(sc & 0xff);
    i.ki.dwFlags = KEYEVENTF_KEYUP | (sc >> 8 ? KEYEVENTF_EXTENDEDKEY : 0);
    SendInput(1, &i, sizeof i);
  }
}

// ---- The sign that someone is connected, and display change notices ----------------------------

struct Sign {
  HANDLE thread, changed;
  HWND watch, pill;
  wchar_t text[96];
} g_sign;
constexpr UINT WM_BV_SIGN = WM_APP + 20;
SRWLOCK g_sign_lock = SRWLOCK_INIT;

LRESULT CALLBACK pill_proc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
  if (m == WM_PAINT) {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    RECT r;
    GetClientRect(h, &r);
    int dpi = (int)GetDpiForWindow(h);
    HBRUSH bg = CreateSolidBrush(RGB(22, 22, 24)), dot = CreateSolidBrush(RGB(0xE5, 0x3B, 0x44));
    FillRect(dc, &r, bg);
    HGDIOBJ ob = SelectObject(dc, dot), op = SelectObject(dc, GetStockObject(NULL_PEN));
    int d = MulDiv(8, dpi, 96), x = MulDiv(14, dpi, 96), y = (r.bottom - d) / 2;
    Ellipse(dc, x, y, x + d + 1, y + d + 1);
    HFONT f = CreateFontW(-MulDiv(12, dpi, 96), 0, 0, 0, FW_MEDIUM, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    HGDIOBJ of = SelectObject(dc, f);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(236, 236, 238));
    r.left = x + d + MulDiv(8, dpi, 96); r.right -= MulDiv(14, dpi, 96);
    wchar_t t[96];
    { Lock l(g_sign_lock); wcscpy_s(t, 96, g_sign.text); }
    DrawTextW(dc, t, -1, &r, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
    SelectObject(dc, of); SelectObject(dc, op); SelectObject(dc, ob);
    DeleteObject(f); DeleteObject(bg); DeleteObject(dot);
    EndPaint(h, &ps);
    return 0;
  }
  return DefWindowProcW(h, m, wp, lp);
}

void place_pill() {
  wchar_t t[96];
  { Lock l(g_sign_lock); wcscpy_s(t, 96, g_sign.text); }
  if (!*t) { ShowWindow(g_sign.pill, SW_HIDE); return; }
  int dpi = (int)GetDpiForWindow(g_sign.pill);
  HDC dc = GetDC(g_sign.pill);
  HFONT f = CreateFontW(-MulDiv(12, dpi, 96), 0, 0, 0, FW_MEDIUM, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
  HGDIOBJ of = SelectObject(dc, f);
  SIZE z = {};
  GetTextExtentPoint32W(dc, t, (int)wcslen(t), &z);
  SelectObject(dc, of);
  DeleteObject(f);
  ReleaseDC(g_sign.pill, dc);
  int w = z.cx + MulDiv(46, dpi, 96), h = MulDiv(28, dpi, 96), sw = GetSystemMetrics(SM_CXSCREEN);
  SetWindowRgn(g_sign.pill, CreateRoundRectRgn(0, 0, w + 1, h + 1, h, h), FALSE);
  SetWindowPos(g_sign.pill, HWND_TOPMOST, (sw - w) / 2, MulDiv(8, dpi, 96), w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
  InvalidateRect(g_sign.pill, nullptr, TRUE);
}

LRESULT CALLBACK watch_proc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
  if (m == WM_DISPLAYCHANGE || m == 0x02B1 /* WM_WTSSESSION_CHANGE */) { SetEvent(g_sign.changed); if (m == WM_DISPLAYCHANGE) place_pill(); return 0; }
  if (m == WM_BV_SIGN) { place_pill(); return 0; }
  return DefWindowProcW(h, m, wp, lp);
}

DWORD WINAPI sign_main(void *ready) {
  SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  WNDCLASSEXW a = {sizeof a}, b = {sizeof b};
  a.lpfnWndProc = watch_proc; a.hInstance = GetModuleHandleW(nullptr); a.lpszClassName = L"BloodVNC.Watch";
  b.lpfnWndProc = pill_proc; b.hInstance = a.hInstance; b.lpszClassName = L"BloodVNC.Sign";
  RegisterClassExW(&a);
  RegisterClassExW(&b);
  g_sign.watch = CreateWindowExW(WS_EX_TOOLWINDOW, a.lpszClassName, L"", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, a.hInstance, nullptr);
  g_sign.pill = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT, b.lpszClassName, L"", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr, b.hInstance, nullptr);
  SetLayeredWindowAttributes(g_sign.pill, 0, 235, LWA_ALPHA);
  SetWindowDisplayAffinity(g_sign.pill, 0x11 /* WDA_EXCLUDEFROMCAPTURE */); // the person connecting doesn't need it
  if (HMODULE w = LoadLibraryExW(L"wtsapi32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) {
    auto reg = (BOOL(WINAPI *)(HWND, DWORD))(void *)GetProcAddress(w, "WTSRegisterSessionNotification");
    if (reg) reg(g_sign.watch, 0);
  }
  SetEvent((HANDLE)ready);
  MSG m;
  while (GetMessageW(&m, nullptr, 0, 0) > 0) DispatchMessageW(&m);
  return 0;
}

struct Text { // appends JSON to a fixed buffer
  uint8_t *p;
  size_t cap, n = 0;
  void raw(const char *s) { for (; *s; s++, n++) if (n < cap) p[n] = (uint8_t)*s; }
  void num(const char *k, long long v) { char b[64]; snprintf(b, sizeof b, "\"%s\":%lld", k, v); raw(b); }
};

} // namespace

// ---- ABI -----------------------------------------------------------------------------------------

extern "C" int32_t bv_host_open(void) {
  if (g_sign.thread) return 0;
  if (!bvw_mf()) return bvw_fail(BV_E_UNSUPPORTED, "Media Foundation is not installed on this Windows");
  g_sign.changed = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  g_sign.thread = CreateThread(nullptr, 64 << 10, sign_main, ready, 0, nullptr);
  if (g_sign.thread) WaitForSingleObject(ready, 3000);
  CloseHandle(ready);
  release_leftovers();
  return g_sign.thread ? 0 : bvw_fail(BV_E_FAIL, "could not start the host");
}

extern "C" int32_t bv_host_stream_stop(uint64_t h) {
  if (!h || h > kMaxStreams) return gone();
  Stream *s;
  { Lock l(g_streams[h - 1].lock); s = g_streams[h - 1].s; g_streams[h - 1].s = nullptr; }
  if (!s) return gone();
  { Lock l(g_ilock); release_everything(); }
  capture_close(s);
  CloseHandle(s->cursor_event);
  free(s->shape);
  delete s;
  return 0;
}

extern "C" void bv_host_close(void) {
  for (uint64_t i = 1; i <= kMaxStreams; i++) bv_host_stream_stop(i);
  bv_host_presence(nullptr, 0);
}

extern "C" int32_t bv_host_sessions(uint8_t *buf, size_t cap) {
  Mons l;
  list_mons(&l);
  HDESK d = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
  wchar_t name[64] = L"";
  DWORD n;
  if (d) { GetUserObjectInformationW(d, UOI_NAME, name, sizeof name, &n); CloseDesktop(d); }
  Text t = {buf, cap};
  t.raw("{\"backend\":\"windows\",\"state\":\"");
  t.raw(!l.n ? "asleep" : !wcscmp(name, L"Default") ? "ready" : "locked");
  t.raw("\",\"monitors\":[");
  for (int i = 0; i < l.n; i++) {
    const Mon &m = l.m[i];
    char s[160];
    t.raw(i ? ",{" : "{");
    t.num("id", m.id);
    snprintf(s, sizeof s, ",\"name\":\"Display %lld\",\"x\":%ld,\"y\":%ld,\"width\":%ld,\"height\":%ld,", (long long)m.id, m.r.left, m.r.top, m.r.right - m.r.left, m.r.bottom - m.r.top);
    t.raw(s);
    snprintf(s, sizeof s, "\"scale\":%u.%03u,\"transform\":%u,\"refresh\":%u,\"primary\":%s}", m.scale / 1000, m.scale % 1000, m.transform, m.refresh, m.primary ? "true" : "false");
    t.raw(s);
  }
  t.raw("],\"workspaces\":[]}");
  return t.n > cap ? BV_E_SPACE : (int32_t)t.n;
}

extern "C" int32_t bv_host_sessions_wait(uint32_t timeout_ms) {
  if (!g_sign.changed) return bvw_fail(BV_E_INVALID, "the host isn't open");
  return WaitForSingleObject(g_sign.changed, timeout_ms) == WAIT_OBJECT_0;
}

extern "C" int32_t bv_host_stream_start(const bv_stream_config *cfg, uint64_t *out) {
  if (!cfg || !out) return bvw_fail(BV_E_INVALID, "missing stream settings");
  if (cfg->target_kind == BV_TARGET_WORKSPACE) return bvw_fail(BV_E_UNSUPPORTED, "Windows has no numbered workspaces to share");
  if (cfg->codecs && !(cfg->codecs & BV_CODEC_H264)) return bvw_fail(BV_E_UNSUPPORTED, "the other computer can't show H.264");
  Stream *s = new Stream;
  s->cfg = *cfg;
  s->cursor_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  int32_t r = capture_open(s);
  if (r < 0 && r != BV_E_AGAIN) { CloseHandle(s->cursor_event); delete s; return r; }
  for (int i = 0; i < kMaxStreams; i++) {
    Lock l(g_streams[i].lock);
    if (!g_streams[i].s) { g_streams[i].s = s; *out = (uint64_t)i + 1; return 0; }
  }
  capture_close(s);
  CloseHandle(s->cursor_event);
  delete s;
  return bvw_fail(BV_E_FAIL, "too many streams");
}

extern "C" int32_t bv_host_stream_next(uint64_t h, uint32_t timeout_ms, bv_frame *info, uint8_t *buf, size_t cap) {
  Use u(h);
  Stream *s = u.s;
  if (!s) return gone();
  if (!info || !buf) return bvw_fail(BV_E_INVALID, "no room for the frame");
  uint64_t end = GetTickCount64() + timeout_ms;
  auto left = [&] { uint64_t n = GetTickCount64(); return n >= end ? 0u : (UINT)(end - n); };
  while (!s->pending) {
    if (!s->open) {
      int32_t r = capture_open(s);
      if (r == BV_E_AGAIN) { Sleep(left() < 200 ? left() : 200); if (left()) continue; }
      if (r < 0) return r;
    }
    if (LONG k = InterlockedExchange(&s->new_kbps, 0)) { s->kbps = k < 0 ? own_kbps(s) : (uint32_t)k; s->enc.bitrate(s->kbps); }
    if (LONG f = InterlockedExchange(&s->new_fps, 0)) s->fps = (uint32_t)f;
    // Keep to the frame rate, then take whatever is newest.
    uint64_t gap = 1000000000ull / s->fps, now = bvw_now_ns();
    if (s->last_sent && now < s->last_sent + gap * 9 / 10) Sleep((DWORD)((s->last_sent + gap * 9 / 10 - now) / 1000000));
    HRESULT hr = S_FALSE;
    bool lost = false;
    for (int i = 0; i < s->count && !lost; i++) {
      // Wait on the first screen in short steps, so a key frame request is answered on a still screen.
      UINT step = s->count > 1 ? 8 : 50, w = i || s->dirty || (s->want_key && s->id) ? 0 : left() < step ? left() : step;
      hr = grab(s, i, w);
      if (hr == S_OK) s->dirty = true;
      lost = FAILED(hr);
    }
    if (lost) { // new resolution, the lock screen, a UAC prompt or a driver restart
      capture_close(s);
      if (!left()) return 0;
      continue;
    }
    bool key = s->want_key != 0;
    if (!s->dirty && !(key && s->id)) { if (!left()) return 0; continue; }
    InterlockedExchange(&s->want_key, 0);
    if (!s->captured) s->captured = bvw_now_ns();
    uint64_t t0 = bvw_now_ns();
    s->id++;
    int32_t r = encode(s, key);
    if (r <= 0) {
      s->id--;
      InterlockedExchange(&s->want_key, 1);
      if (r < 0 && s->enc.codec() == BV_CODEC_AV1) s->no_av1 = true; // H.264 on the same GPU next
      else if (r < 0 && s->enc.hardware()) s->no_hardware = true; // carry on with the CPU encoder
      else if (r < 0) return r;
      if (r < 0 && FAILED(encoder_open(s))) return BV_E_FAIL;
      if (!left()) return 0;
      continue;
    }
    s->dirty = false;
    s->pending = s->enc.data();
    s->pending_len = r;
    bv_frame f = {};
    f.id = s->id; f.capture_ns = s->captured; f.encode_ns = bvw_now_ns() - t0;
    f.width = s->w; f.height = s->h; f.codec = s->enc.codec();
    f.flags = s->enc.is_key() ? BV_FRAME_KEY | (s->resized ? BV_FRAME_RESIZED : 0) : 0;
    f.ref_id_lo = s->enc.is_key() ? 0 : (uint32_t)(s->id - 1);
    s->resized = false;
    s->pending_info = f;
    s->captured = 0;
  }
  if ((size_t)s->pending_len > cap) return BV_E_SPACE;
  memcpy(buf, s->pending, (size_t)s->pending_len);
  *info = s->pending_info;
  s->pending = nullptr;
  s->last_sent = bvw_now_ns();
  return s->pending_len;
}

extern "C" int32_t bv_host_stream_recover(uint64_t h, uint64_t) {
  Use u(h);
  if (!u.s) return gone();
  InterlockedExchange(&u.s->want_key, 1);
  return 0;
}

extern "C" int32_t bv_host_stream_tune(uint64_t h, uint32_t kbps, uint32_t fps) {
  Use u(h);
  if (!u.s) return gone();
  if (kbps) InterlockedExchange(&u.s->new_kbps, kbps == UINT32_MAX ? -1 : (LONG)(kbps > 500000 ? 500000 : kbps));
  if (fps) InterlockedExchange(&u.s->new_fps, (LONG)(fps > 500 ? 500 : fps));
  return 0;
}

extern "C" int32_t bv_host_cursor(uint64_t h, uint32_t timeout_ms, uint64_t known, bv_cursor *info, uint8_t *buf, size_t cap) {
  Use u(h);
  Stream *s = u.s;
  if (!s) return gone();
  if (!info) return bvw_fail(BV_E_INVALID, "no cursor");
  for (int pass = 0; pass < 2; pass++) {
    {
      Lock l(s->clock);
      bool image = s->shape && s->serial != known;
      if (image || s->cmoved) {
        size_t need = image ? (size_t)s->sw * s->sh * 4 : 0;
        if (need > cap) return BV_E_SPACE;
        RECT r;
        { Lock k(s->lock); r = s->rect; }
        int w = r.right - r.left, hh = r.bottom - r.top;
        *info = {};
        info->serial = s->serial;
        info->x = w > 1 ? (int32_t)((int64_t)(s->cx - r.left) * 65535 / (w - 1)) : 0;
        info->y = hh > 1 ? (int32_t)((int64_t)(s->cy - r.top) * 65535 / (hh - 1)) : 0;
        info->visible = s->cvisible;
        info->width = s->sw; info->height = s->sh; info->hot_x = s->shot_x; info->hot_y = s->shot_y;
        s->cmoved = false;
        if (image) memcpy(buf, s->shape, need);
        return image ? (int32_t)need : 1;
      }
    }
    if (!pass) WaitForSingleObject(s->cursor_event, timeout_ms);
  }
  return 0;
}

extern "C" int32_t bv_host_input(uint64_t h, const bv_input *e, size_t count) {
  Use u(h);
  if (!u.s) return gone();
  if (!e && count) return bvw_fail(BV_E_INVALID, "no input");
  if (!join_input_desktop()) return bvw_fail(BV_E_AGAIN, "Windows is showing a screen only the service can control");
  RECT r;
  { Lock l(u.s->lock); r = u.s->rect; }
  Lock l(g_ilock);
  for (size_t i = 0; i < count; i++) {
    const bv_input &v = e[i];
    switch (v.type) {
      case BV_IN_MOVE: move_to(r, v.x, v.y); break;
      case BV_IN_BUTTON:
        if (v.code < 1 || v.code > 5 || (v.value != 0) == (bool)(g_buttons >> v.code & 1)) break;
        if (!(v.flags & BV_IN_NO_POS)) move_to(r, v.x, v.y);
        g_buttons ^= 1u << v.code;
        send_button(v.code, v.value);
        break;
      case BV_IN_SCROLL: {
        INPUT in = {};
        in.type = INPUT_MOUSE;
        if (v.y) { in.mi.dwFlags = MOUSEEVENTF_WHEEL; in.mi.mouseData = (DWORD)-v.y; SendInput(1, &in, sizeof in); }
        if (v.x) { in.mi.dwFlags = MOUSEEVENTF_HWHEEL; in.mi.mouseData = (DWORD)v.x; SendInput(1, &in, sizeof in); }
        break;
      }
      case BV_IN_KEY:
        if (v.code < 1 || v.code > 255 || (v.value != 1 && !g_keys[v.code])) break; // a late repeat must not press a released key
        if (v.code == 0x0f && v.value && (g_keys[0xe3] || g_keys[0xe7])) { // Windows ignores a simulated Win+L
          release_everything();
          LockWorkStation();
          break;
        }
        if (v.value && !g_keys[v.code]) lock_pressed(v.code);
        g_keys[v.code] = v.value != 0;
        send_key(v.code, v.value != 0);
        break;
      case BV_IN_TEXT: {
        if (!v.code || v.code > 0x10ffff) break;
        WORD w[2] = {(WORD)v.code, 0};
        int n = 1;
        if (v.code > 0xffff) { w[0] = (WORD)(0xd800 + ((v.code - 0x10000) >> 10)); w[1] = (WORD)(0xdc00 + ((v.code - 0x10000) & 0x3ff)); n = 2; }
        INPUT in[4] = {};
        for (int k = 0; k < n; k++) {
          in[k].type = in[n + k].type = INPUT_KEYBOARD;
          in[k].ki.wScan = in[n + k].ki.wScan = w[k];
          in[k].ki.dwFlags = KEYEVENTF_UNICODE;
          in[n + k].ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
        }
        SendInput((UINT)n * 2, in, sizeof(INPUT));
        break;
      }
      case BV_IN_RELEASE_ALL: release_everything(); break;
      case BV_IN_LOCKS: for (int i = 0; i < 2; i++) if (v.value >> i & 1) lock_set(i, v.code >> i & 1); break;
      case BV_IN_REL_MOVE: {
        g_rel_x += v.x; g_rel_y += v.y; // keep the fraction, or slow movement disappears
        INPUT in = {};
        in.type = INPUT_MOUSE;
        in.mi.dx = (LONG)(g_rel_x / 65536); in.mi.dy = (LONG)(g_rel_y / 65536); in.mi.dwFlags = MOUSEEVENTF_MOVE;
        g_rel_x %= 65536; g_rel_y %= 65536;
        if (in.mi.dx || in.mi.dy) SendInput(1, &in, sizeof in);
        break;
      }
    }
  }
  return 0;
}

extern "C" int32_t bv_host_features(uint64_t h) {
  Use u(h);
  HDESK d = u.s ? OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS) : nullptr;
  if (!d) return 0;
  wchar_t name[64] = L"";
  DWORD n;
  GetUserObjectInformationW(d, UOI_NAME, name, sizeof name, &n);
  CloseDesktop(d);
  return wcscmp(name, L"Default") ? 0 : BV_FEATURE_RELATIVE; // not on the sign-in screen or UAC
}

extern "C" int32_t bv_host_presence(const uint8_t *who, size_t len) {
  if (!g_sign.watch) return bvw_fail(BV_E_INVALID, "the host isn't open");
  wchar_t name[64];
  bvw_wide(who, len < 63 ? len : 63, name, 64);
  { Lock l(g_sign_lock); if (*name) swprintf(g_sign.text, 96, L"%ls is connected", name); else g_sign.text[0] = 0; }
  PostMessageW(g_sign.watch, WM_BV_SIGN, 0, 0);
  return 0;
}
