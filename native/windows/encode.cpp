#include "encode.h"
#include <mferror.h>
#include <codecapi.h>
#include <strmif.h>
#include <wmcodecdsp.h>
#include <stdlib.h>
#include <initializer_list>

static HRESULT set_u32(ICodecAPI *a, const GUID &k, uint32_t v) {
  VARIANT x = {};
  x.vt = VT_UI4; x.ulVal = v;
  return a->SetValue(&k, &x);
}
static HRESULT set_bool(ICodecAPI *a, const GUID &k, bool v) {
  VARIANT x = {};
  x.vt = VT_BOOL; x.boolVal = v ? VARIANT_TRUE : VARIANT_FALSE;
  return a->SetValue(&k, &x);
}

Encoder::~Encoder() { close(); free(buf_); }

void Encoder::close() {
  if (mft_) {
    mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
    mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
    mft_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, 0);
    Com<IMFShutdown> s;
    if (hw_ && SUCCEEDED(mft_.as(s))) s->Shutdown();
  }
  if (api_) { api_->Release(); api_ = nullptr; }
  events_.reset(); mft_.reset(); manager_.reset();
  hw_ = false; need_input_ = have_output_ = 0; header_len_ = 0; av1_ = {};
}

HRESULT Encoder::configure(ID3D11Device *device, uint32_t w, uint32_t h, uint32_t fps, uint32_t kbps) {
  const MfApi *mf = bvw_mf();
  HRESULT hr;
  if (hw_) {
    Com<IMFAttributes> at;
    hr = mft_->GetAttributes(at.out());
    if (FAILED(hr)) return hr;
    at->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
    at->SetUINT32(MF_LOW_LATENCY, TRUE);
    UINT token = 0;
    hr = mf->CreateDXGIDeviceManager(&token, manager_.out());
    if (SUCCEEDED(hr)) hr = manager_->ResetDevice(device, token);
    if (SUCCEEDED(hr)) hr = mft_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, (ULONG_PTR)manager_.p);
    if (SUCCEEDED(hr)) hr = mft_.as(events_);
    if (FAILED(hr)) return hr;
  }
  mft_->QueryInterface(__uuidof(ICodecAPI), (void **)&api_);
  if (api_) { // each is optional: encoders differ in what they accept
    set_u32(api_, CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_CBR);
    set_u32(api_, CODECAPI_AVEncCommonMeanBitRate, kbps * 1000);
    if (FAILED(set_bool(api_, CODECAPI_AVLowLatencyMode, true))) set_u32(api_, CODECAPI_AVLowLatencyMode, 1);
    set_u32(api_, CODECAPI_AVEncMPVDefaultBPictureCount, 0);
    set_u32(api_, CODECAPI_AVEncMPVGOPSize, 0x7fffffff);
    if (!hw_) set_u32(api_, CODECAPI_AVEncCommonQualityVsSpeed, 33);
  }
  Com<IMFMediaType> out, in;
  hr = mf->CreateMediaType(out.out());
  if (FAILED(hr)) return hr;
  auto common = [&](IMFMediaType *t, const GUID &sub) {
    t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    t->SetGUID(MF_MT_SUBTYPE, sub);
    t->SetUINT64(MF_MT_FRAME_SIZE, (uint64_t)w << 32 | h);
    t->SetUINT64(MF_MT_FRAME_RATE, (uint64_t)fps << 32 | 1);
    t->SetUINT64(MF_MT_PIXEL_ASPECT_RATIO, 1ull << 32 | 1);
    t->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    t->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
    t->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
    t->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
    t->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
  };
  bool av1 = codec_ == BV_CODEC_AV1;
  common(out.p, av1 ? MFVideoFormat_AV1 : MFVideoFormat_H264);
  out->SetUINT32(MF_MT_AVG_BITRATE, kbps * 1000);
  out->SetUINT32(MF_MT_MPEG2_PROFILE, av1 ? (UINT32)eAVEncAV1VProfile_Main_420_8 : (UINT32)eAVEncH264VProfile_High);
  hr = mft_->SetOutputType(0, out.p, 0);
  if (FAILED(hr)) return hr;
  hr = mf->CreateMediaType(in.out());
  if (FAILED(hr)) return hr;
  common(in.p, MFVideoFormat_NV12);
  hr = mft_->SetInputType(0, in.p, 0);
  if (FAILED(hr)) return hr;
  MFT_OUTPUT_STREAM_INFO info = {};
  hr = mft_->GetOutputStreamInfo(0, &info);
  if (FAILED(hr)) return hr;
  provides_ = info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES);
  out_size_ = info.cbSize > w * h * 2 ? info.cbSize : w * h * 2;
  Com<IMFMediaType> cur;
  if (SUCCEEDED(mft_->GetOutputCurrentType(0, cur.out()))) cur->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, header_, sizeof header_, &header_len_);
  hr = mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
  if (SUCCEEDED(hr)) hr = mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
  return hr;
}

int32_t Encoder::open(ID3D11Device *device, uint32_t w, uint32_t h, uint32_t fps, uint32_t kbps, bool allow_hardware, bool av1) {
  close();
  const MfApi *mf = bvw_mf();
  if (!mf) return bvw_fail(BV_E_UNSUPPORTED, "Media Foundation is not installed on this Windows");
  w_ = w; h_ = h; fps_ = fps;
  HRESULT hr = E_FAIL;
  for (uint32_t c : {BV_CODEC_AV1, BV_CODEC_H264}) {
    if (!allow_hardware || (c == BV_CODEC_AV1 && !av1)) continue;
    codec_ = c;
    MFT_REGISTER_TYPE_INFO out = {MFMediaType_Video, c == BV_CODEC_AV1 ? MFVideoFormat_AV1 : MFVideoFormat_H264};
    IMFActivate **list = nullptr;
    UINT32 n = 0;
    mf->TEnumEx(MFT_CATEGORY_VIDEO_ENCODER, MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER, nullptr, &out, &list, &n);
    bool ok = false;
    for (UINT32 i = 0; i < n; i++) {
      if (!ok && SUCCEEDED(list[i]->ActivateObject(__uuidof(IMFTransform), (void **)mft_.out()))) {
        hw_ = true;
        ok = SUCCEEDED(configure(device, w, h, fps, kbps)); // fails for an encoder on another GPU
        if (!ok) close();
      }
      list[i]->Release();
    }
    if (list) CoTaskMemFree(list);
    if (ok) return 0;
  }
  codec_ = BV_CODEC_H264;
  hr = CoCreateInstance(CLSID_CMSH264EncoderMFT, nullptr, CLSCTX_INPROC_SERVER, __uuidof(IMFTransform), (void **)mft_.out());
  if (SUCCEEDED(hr)) hr = configure(device, w, h, fps, kbps);
  if (FAILED(hr)) { close(); return bvw_fail(BV_E_UNSUPPORTED, "no working H.264 encoder", hr); }
  return 0;
}

void Encoder::bitrate(uint32_t kbps) { if (api_) set_u32(api_, CODECAPI_AVEncCommonMeanBitRate, kbps * 1000); }

// Hardware encoders announce what they want through events. Bounded, so a stuck driver can't hang us.
HRESULT Encoder::wait_event(DWORD type) {
  int &count = type == METransformNeedInput ? need_input_ : have_output_;
  static thread_local HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
  uint64_t end = bvw_now_ns() + 500000000ull;
  while (!count) {
    Com<IMFMediaEvent> e;
    HRESULT hr = events_->GetEvent(MF_EVENT_FLAG_NO_WAIT, e.out());
    if (hr == MF_E_NO_EVENTS_AVAILABLE) {
      if (bvw_now_ns() > end) return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
      LARGE_INTEGER due;
      due.QuadPart = -3000; // 0.3 ms
      if (timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer, 5);
      else Sleep(1);
      continue;
    }
    if (FAILED(hr)) return hr;
    MediaEventType t = MEUnknown;
    e->GetType(&t);
    if (t == METransformNeedInput) need_input_++;
    else if (t == METransformHaveOutput) have_output_++;
    else if (t == MEError) return E_FAIL;
  }
  count--;
  return S_OK;
}

int32_t Encoder::take_output() {
  const MfApi *mf = bvw_mf();
  for (int guard = 0; guard < 4; guard++) {
    MFT_OUTPUT_DATA_BUFFER o = {};
    Com<IMFSample> s;
    HRESULT hr = S_OK;
    if (!provides_) {
      Com<IMFMediaBuffer> m;
      hr = mf->CreateMemoryBuffer(out_size_, m.out());
      if (SUCCEEDED(hr)) hr = mf->CreateSample(s.out());
      if (SUCCEEDED(hr)) hr = s->AddBuffer(m.p);
      if (FAILED(hr)) return bvw_fail(BV_E_FAIL, "out of memory for video", hr);
      o.pSample = s.p;
    }
    DWORD status = 0;
    hr = mft_->ProcessOutput(0, 1, &o, &status);
    if (o.pEvents) o.pEvents->Release();
    if (provides_) s.p = o.pSample;
    if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return 0;
    if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
      Com<IMFMediaType> t;
      hr = mft_->GetOutputAvailableType(0, 0, t.out());
      if (SUCCEEDED(hr)) hr = mft_->SetOutputType(0, t.p, 0);
      if (SUCCEEDED(hr) && hw_) hr = wait_event(METransformHaveOutput);
      if (FAILED(hr)) return bvw_fail(BV_E_FAIL, "encoder changed format", hr);
      continue;
    }
    if (FAILED(hr) || !s) return bvw_fail(BV_E_FAIL, "encode failed", hr);
    Com<IMFMediaBuffer> m;
    BYTE *p = nullptr;
    DWORD len = 0;
    hr = s->ConvertToContiguousBuffer(m.out());
    if (SUCCEEDED(hr)) hr = m->Lock(&p, nullptr, &len);
    if (FAILED(hr)) return bvw_fail(BV_E_FAIL, "encoded picture has no data", hr);
    if (codec_ == BV_CODEC_AV1) { // what viewers would refuse isn't sent; the host then goes on with H.264
      bool good = bv_av1_check(&av1_, p, len, w_, h_) == BV_AV1_OK;
      key_ = false;
      const uint8_t *q;
      size_t n, at = 0;
      while (good && at < len) if (bv_av1_unit(p, len, &at, &q, &n) == 1) key_ = true;
      if (good && len > cap_) { free(buf_); cap_ = (size_t)len * 2; buf_ = (uint8_t *)malloc(cap_); if (!buf_) cap_ = 0; }
      if (good && buf_) memcpy(buf_, p, len);
      m->Unlock();
      return good && buf_ ? (int32_t)len : bvw_fail(BV_E_FAIL, "the GPU's AV1 isn't usable for live video");
    }
    UINT32 clean = 0;
    s->GetUINT32(MFSampleExtension_CleanPoint, &clean);
    bool sps = false;
    for (DWORD i = 0; i + 4 < len && i < 256; i++) if (!p[i] && !p[i + 1] && p[i + 2] == 1 && (p[i + 3] & 31) == 7) { sps = true; break; }
    key_ = clean || sps;
    if (key_ && !sps && !header_len_) { // some encoders only publish it after the first picture
      Com<IMFMediaType> cur;
      if (SUCCEEDED(mft_->GetOutputCurrentType(0, cur.out()))) cur->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, header_, sizeof header_, &header_len_);
    }
    size_t head = key_ && !sps ? header_len_ : 0, need = head + len;
    if (need > cap_) { free(buf_); cap_ = need * 2; buf_ = (uint8_t *)malloc(cap_); if (!buf_) cap_ = 0; }
    if (buf_) { memcpy(buf_, header_, head); memcpy(buf_ + head, p, len); }
    m->Unlock();
    return buf_ ? (int32_t)need : bvw_fail(BV_E_FAIL, "out of memory for video");
  }
  return bvw_fail(BV_E_FAIL, "encoder kept changing format");
}

int32_t Encoder::encode(ID3D11Texture2D *texture, const uint8_t *y, uint32_t y_pitch, const uint8_t *uv, uint32_t uv_pitch, uint64_t id, bool key) {
  const MfApi *mf = bvw_mf();
  if (!mft_) return bvw_fail(BV_E_INVALID, "encoder is closed");
  Com<IMFSample> s;
  Com<IMFMediaBuffer> b;
  HRESULT hr = mf->CreateSample(s.out());
  if (FAILED(hr)) return bvw_fail(BV_E_FAIL, "out of memory for video", hr);
  if (hw_) {
    static HRESULT(STDAPICALLTYPE * surface)(REFIID, IUnknown *, UINT, BOOL, IMFMediaBuffer **);
    if (!surface) *(FARPROC *)&surface = GetProcAddress(GetModuleHandleW(L"mfplat.dll"), "MFCreateDXGISurfaceBuffer");
    if (!surface) return bvw_fail(BV_E_UNSUPPORTED, "this Windows can't share GPU pictures");
    hr = surface(__uuidof(ID3D11Texture2D), texture, 0, FALSE, b.out());
    if (SUCCEEDED(hr)) hr = b->SetCurrentLength(w_ * h_ * 3 / 2);
  } else {
    BYTE *d = nullptr;
    hr = mf->CreateMemoryBuffer(w_ * h_ * 3 / 2, b.out());
    if (SUCCEEDED(hr)) hr = b->Lock(&d, nullptr, nullptr);
    if (SUCCEEDED(hr)) {
      for (uint32_t i = 0; i < h_; i++) memcpy(d + (size_t)i * w_, y + (size_t)i * y_pitch, w_);
      d += (size_t)w_ * h_;
      for (uint32_t i = 0; i < h_ / 2; i++) memcpy(d + (size_t)i * w_, uv + (size_t)i * uv_pitch, w_);
      b->Unlock();
      hr = b->SetCurrentLength(w_ * h_ * 3 / 2);
    }
  }
  if (SUCCEEDED(hr)) hr = s->AddBuffer(b.p);
  if (FAILED(hr)) return bvw_fail(BV_E_FAIL, "could not hand the picture to the encoder", hr);
  LONGLONG step = 10000000ll / fps_;
  s->SetSampleTime((LONGLONG)id * step);
  s->SetSampleDuration(step);
  if (key && api_) set_u32(api_, CODECAPI_AVEncVideoForceKeyFrame, 1);
  if (hw_ && FAILED(hr = wait_event(METransformNeedInput))) return bvw_fail(BV_E_FAIL, "GPU encoder stopped responding", hr);
  hr = mft_->ProcessInput(0, s.p, 0);
  if (FAILED(hr)) return bvw_fail(BV_E_FAIL, "encoder rejected the picture", hr);
  if (hw_ && FAILED(hr = wait_event(METransformHaveOutput))) return bvw_fail(BV_E_FAIL, "GPU encoder stopped responding", hr);
  return take_output();
}
