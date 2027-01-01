#include "decode.h"
#include "hevc_size.h"
#include "../common/av1_probe.h"
#include <mferror.h>
#include <codecapi.h>
#include <strmif.h>
#include <initializer_list>
#include <wmcodecdsp.h>

static MfApi g_mf;
static const MfApi *g_mf_ok;
static INIT_ONCE g_mf_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK mf_load(PINIT_ONCE, PVOID, PVOID *) {
  HMODULE m = LoadLibraryExW(L"mfplat.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (!m) return TRUE;
#define BIND(field, name) \
  if (!(*(FARPROC *)&g_mf.field = GetProcAddress(m, name))) return TRUE
  BIND(Startup, "MFStartup");
  BIND(CreateSample, "MFCreateSample");
  BIND(CreateMemoryBuffer, "MFCreateMemoryBuffer");
  BIND(CreateMediaType, "MFCreateMediaType");
  BIND(CreateDXGIDeviceManager, "MFCreateDXGIDeviceManager");
  BIND(TEnumEx, "MFTEnumEx");
#undef BIND
  // Every thread that never initialised COM joins the multithreaded apartment.
  CO_MTA_USAGE_COOKIE cookie;
  CoIncrementMTAUsage(&cookie);
  if (SUCCEEDED(g_mf.Startup(MF_VERSION, MFSTARTUP_LITE))) g_mf_ok = &g_mf;
  return TRUE;
}

const MfApi *bvw_mf() {
  InitOnceExecuteOnce(&g_mf_once, mf_load, nullptr, nullptr);
  return g_mf_ok;
}

static GUID subtype(uint32_t codec) {
  return codec == BV_CODEC_HEVC ? MFVideoFormat_HEVC : codec == BV_CODEC_AV1 ? MFVideoFormat_AV1 : MFVideoFormat_H264;
}

static HRESULT find_decoder(uint32_t codec, IMFTransform **out) {
  const MfApi *mf = bvw_mf();
  if (!mf) return E_NOTIMPL;
  if (codec == BV_CODEC_H264)
    return CoCreateInstance(CLSID_CMSH264DecoderMFT, nullptr, CLSCTX_INPROC_SERVER, __uuidof(IMFTransform), (void **)out);
  MFT_REGISTER_TYPE_INFO in = {MFMediaType_Video, subtype(codec)};
  IMFActivate **list = nullptr;
  UINT32 n = 0;
  HRESULT hr = mf->TEnumEx(MFT_CATEGORY_VIDEO_DECODER, MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER, &in, nullptr, &list, &n);
  if (FAILED(hr)) return hr;
  hr = n ? list[0]->ActivateObject(__uuidof(IMFTransform), (void **)out) : MF_E_TOPO_CODEC_NOT_FOUND;
  for (UINT32 i = 0; i < n; i++) list[i]->Release();
  CoTaskMemFree(list);
  return hr;
}

// Microsoft's AV1 decoder is an optional Store extension, and it falls back to the CPU without saying so.
static volatile LONG g_av1 = -1, g_av1_allowed;
extern "C" void bv_view_allow_av1(int32_t on) { InterlockedExchange(&g_av1_allowed, on == 1); }
static bool av1_works() {
  Com<ID3D11Device> dev;
  if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0,
                               D3D11_SDK_VERSION, dev.out(), nullptr, nullptr))) return false;
  Com<ID3D11VideoDevice> video;
  BOOL can = FALSE;
  static const GUID main0 = {0xb8be4ccb, 0xcf53, 0x46ba, {0x8d, 0x59, 0xd6, 0xb8, 0xa6, 0xda, 0x5d, 0x2a}}; // D3D11_DECODER_PROFILE_AV1_VLD_PROFILE0
  if (FAILED(dev.as(video)) || FAILED(video->CheckVideoDecoderFormat(&main0, DXGI_FORMAT_NV12, &can)) || !can) return false;
  Com<ID3D11Multithread> mt;
  if (SUCCEEDED(dev.as(mt))) mt->SetMultithreadProtected(TRUE);
  Decoder d;
  Picture p;
  bool ok = d.open(BV_CODEC_AV1, BV_AV1_PROBE_W, BV_AV1_PROBE_H, dev.p, true) == 0 && d.decode(bv_av1_probe, sizeof bv_av1_probe, 1, &p) == 1 && p.texture;
  d.close();
  return ok;
}
void bvw_av1_failed() { InterlockedExchange(&g_av1, 0); }

// The viewer asks on every pass of its loop. Windows is asked about H.264 and HEVC until it finds H.264, then never
// again: it's slow, and a lookup that fails for a moment must not change the format in the middle of a session.
static volatile LONG g_others = -1;
int32_t bvw_decoder_codecs() {
  LONG others = g_others;
  if (others < 0) {
    LONG found = 0;
    for (uint32_t c : {BV_CODEC_H264, BV_CODEC_HEVC}) {
      Com<IMFTransform> t;
      if (SUCCEEDED(find_decoder(c, t.out()))) found |= (LONG)c;
    }
    if (found & BV_CODEC_H264) InterlockedCompareExchange(&g_others, found, -1); // every host needs it, so ask again without it
    others = found;
  }
  int32_t mask = others;
  if (!g_av1_allowed) return mask;
  if (g_av1 < 0) { LONG ok = av1_works(); InterlockedCompareExchange(&g_av1, ok, -1); }
  if (g_av1 > 0) mask |= BV_CODEC_AV1;
  return mask;
}

int32_t Decoder::open(uint32_t codec, uint32_t w, uint32_t h, ID3D11Device *device, bool hardware) {
  close();
  codec_ = codec; w_ = w; h_ = h; av1_ = {};
  // Only what bv_view_codecs offers: another computer can't pick a decoder whose size isn't checked.
  if (codec != BV_CODEC_H264 && codec != BV_CODEC_HEVC && codec != BV_CODEC_AV1) return bvw_fail(BV_E_UNSUPPORTED, "no decoder for this video format");
  const MfApi *mf = bvw_mf();
  if (!mf) return bvw_fail(BV_E_UNSUPPORTED, "Media Foundation is not installed on this Windows");
  HRESULT hr = find_decoder(codec, mft_.out());
  if (FAILED(hr)) return bvw_fail(BV_E_UNSUPPORTED, "no decoder for this video format", hr);

  Com<IMFAttributes> attrs;
  UINT32 aware = 0;
  if (SUCCEEDED(mft_->GetAttributes(attrs.out()))) {
    attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
    attrs->GetUINT32(MF_SA_D3D11_AWARE, &aware);
  }
  Com<ICodecAPI> api;
  if (SUCCEEDED(mft_.as(api))) {
    VARIANT v = {};
    v.vt = VT_BOOL; v.boolVal = VARIANT_TRUE;
    if (FAILED(api->SetValue(&CODECAPI_AVLowLatencyMode, &v))) { v.vt = VT_UI4; v.ulVal = 1; api->SetValue(&CODECAPI_AVLowLatencyMode, &v); }
  }
  hw_ = false;
  if (hardware && device && aware) {
    UINT token = 0;
    hr = mf->CreateDXGIDeviceManager(&token, manager_.out());
    if (SUCCEEDED(hr)) hr = manager_->ResetDevice(device, token);
    if (SUCCEEDED(hr)) hr = mft_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, (ULONG_PTR)manager_.p);
    if (FAILED(hr)) { close(); return bvw_fail(BV_E_UNSUPPORTED, "GPU decoder refused the device", hr); }
    hw_ = true;
  } else if (hardware) {
    close();
    return bvw_fail(BV_E_UNSUPPORTED, "decoder has no GPU support");
  }

  Com<IMFMediaType> in;
  hr = mf->CreateMediaType(in.out());
  if (SUCCEEDED(hr)) hr = in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
  if (SUCCEEDED(hr)) hr = in->SetGUID(MF_MT_SUBTYPE, subtype(codec));
  if (SUCCEEDED(hr)) hr = in->SetUINT64(MF_MT_FRAME_SIZE, (uint64_t)w << 32 | h);
  if (SUCCEEDED(hr)) hr = in->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
  if (SUCCEEDED(hr)) hr = mft_->SetInputType(0, in.p, 0);
  if (SUCCEEDED(hr)) hr = pick_output();
  if (SUCCEEDED(hr)) hr = mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
  if (SUCCEEDED(hr)) hr = mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
  if (FAILED(hr)) { close(); return bvw_fail(BV_E_FAIL, "decoder setup failed", hr); }
  return 0;
}

HRESULT Decoder::pick_output() {
  for (DWORD i = 0;; i++) {
    Com<IMFMediaType> t;
    HRESULT hr = mft_->GetOutputAvailableType(0, i, t.out());
    if (FAILED(hr)) return hr;
    GUID sub = {};
    t->GetGUID(MF_MT_SUBTYPE, &sub);
    if (sub != MFVideoFormat_NV12) continue;
    UINT64 size = 0;
    t->GetUINT64(MF_MT_FRAME_SIZE, &size);
    cw_ = (uint32_t)(size >> 32); ch_ = (uint32_t)size;
    // The video comes from another computer, so it doesn't get to choose how much memory it takes.
    if (!bvw_size_fits(cw_, w_) || !bvw_size_fits(ch_, h_)) return MF_E_INVALIDMEDIATYPE;
    hr = mft_->SetOutputType(0, t.p, 0);
    if (FAILED(hr)) return hr;
    UINT32 stride = 0;
    stride_ = SUCCEEDED(t->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride)) && (int32_t)stride > 0 ? stride : cw_;
    MFT_OUTPUT_STREAM_INFO info = {};
    hr = mft_->GetOutputStreamInfo(0, &info);
    if (FAILED(hr)) return hr;
    provides_ = info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES);
    out_size_ = info.cbSize;
    return S_OK;
  }
}

int32_t Decoder::decode(const uint8_t *data, size_t len, uint64_t id, Picture *out) {
  const MfApi *mf = bvw_mf();
  if (!mf || !mft_) return bvw_fail(BV_E_INVALID, "decoder is closed");
  if (!len || len > 64u << 20) return bvw_fail(BV_E_INVALID, "bad frame size");
  if (codec_ == BV_CODEC_HEVC && !bvw_hevc_size_ok(data, len, w_, h_)) return bvw_fail(BV_E_FAIL, "the video isn't the size its frame announced");
  if (codec_ == BV_CODEC_AV1 && bv_av1_check(&av1_, data, len, w_, h_) != BV_AV1_OK) return bvw_fail(BV_E_FAIL, "the video isn't the size its frame announced");
  Com<IMFMediaBuffer> buf;
  Com<IMFSample> in;
  BYTE *dst = nullptr;
  HRESULT hr = mf->CreateMemoryBuffer((DWORD)len, buf.out());
  if (SUCCEEDED(hr)) hr = buf->Lock(&dst, nullptr, nullptr);
  if (SUCCEEDED(hr)) { memcpy(dst, data, len); buf->Unlock(); hr = buf->SetCurrentLength((DWORD)len); }
  if (SUCCEEDED(hr)) hr = mf->CreateSample(in.out());
  if (SUCCEEDED(hr)) hr = in->AddBuffer(buf.p);
  if (SUCCEEDED(hr)) { in->SetSampleTime((LONGLONG)id * 10000); in->SetSampleDuration(10000); hr = mft_->ProcessInput(0, in.p, 0); }
  if (FAILED(hr)) return bvw_fail(BV_E_FAIL, "decoder rejected the frame", hr);

  // Drain, keeping only the newest picture.
  int32_t got = 0;
  for (int guard = 0; guard < 32; guard++) {
    MFT_OUTPUT_DATA_BUFFER o = {};
    Com<IMFSample> own;
    if (!provides_) {
      Com<IMFMediaBuffer> mem;
      hr = mf->CreateMemoryBuffer(out_size_, mem.out());
      if (SUCCEEDED(hr)) hr = mf->CreateSample(own.out());
      if (SUCCEEDED(hr)) hr = own->AddBuffer(mem.p);
      if (FAILED(hr)) return bvw_fail(BV_E_FAIL, "out of memory for video", hr);
      o.pSample = own.p;
    }
    DWORD status = 0;
    hr = mft_->ProcessOutput(0, 1, &o, &status);
    if (o.pEvents) o.pEvents->Release();
    if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return got;
    if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
      hr = pick_output();
      if (hr == MF_E_INVALIDMEDIATYPE) return bvw_fail(BV_E_FAIL, "the video isn't the size its frame announced", hr);
      if (FAILED(hr)) return bvw_fail(BV_E_FAIL, "decoder changed to an unusable format", hr);
      continue;
    }
    if (FAILED(hr)) return bvw_fail(BV_E_FAIL, "decode failed", hr);
    if (!o.pSample) continue;
    if (provides_) *out->sample.out() = o.pSample; // takes the reference
    else { out->sample.reset(); out->sample.p = own.p; own.p = nullptr; }
    out->texture.reset();
    out->memory.reset();
    hr = out->sample->GetBufferByIndex(0, out->memory.out());
    if (FAILED(hr)) return bvw_fail(BV_E_FAIL, "decoded picture has no data", hr);
    Com<IMFDXGIBuffer> dx;
    if (SUCCEEDED(out->memory.as(dx)) && SUCCEEDED(dx->GetResource(__uuidof(ID3D11Texture2D), (void **)out->texture.out())))
      dx->GetSubresourceIndex(&out->slice);
    out->coded_w = cw_; out->coded_h = ch_; out->stride = stride_;
    got = 1;
  }
  return got;
}

void Decoder::close() {
  if (mft_) {
    mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
    mft_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, 0);
  }
  mft_.reset();
  manager_.reset();
  hw_ = false;
}
