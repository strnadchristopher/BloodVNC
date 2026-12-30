// Media Foundation decoder: one access unit in, one NV12 picture out.
#pragma once
#include "common.h"
#include "../common/av1_size.h"
#include <d3d11_4.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>

// Media Foundation is absent on Windows N editions, so it is loaded at run time.
struct MfApi {
  HRESULT(STDAPICALLTYPE *Startup)(ULONG, DWORD);
  HRESULT(STDAPICALLTYPE *CreateSample)(IMFSample **);
  HRESULT(STDAPICALLTYPE *CreateMemoryBuffer)(DWORD, IMFMediaBuffer **);
  HRESULT(STDAPICALLTYPE *CreateMediaType)(IMFMediaType **);
  HRESULT(STDAPICALLTYPE *CreateDXGIDeviceManager)(UINT *, IMFDXGIDeviceManager **);
  HRESULT(STDAPICALLTYPE *TEnumEx)(GUID, UINT32, const MFT_REGISTER_TYPE_INFO *, const MFT_REGISTER_TYPE_INFO *, IMFActivate ***, UINT32 *);
};
const MfApi *bvw_mf(); // null when unavailable

struct Picture {
  Com<IMFSample> sample;
  Com<ID3D11Texture2D> texture; // set when decoded on the GPU
  UINT slice = 0;
  Com<IMFMediaBuffer> memory;   // set when decoded in software
  uint32_t coded_w = 0, coded_h = 0, stride = 0;
};

class Decoder {
 public:
  // w, h: the size announced for this stream. Video of any other size is refused.
  // hardware: use the GPU's decoder through `device`; otherwise decode on the CPU.
  int32_t open(uint32_t codec, uint32_t w, uint32_t h, ID3D11Device *device, bool hardware);
  // 1 a picture came out, 0 none yet, < 0 failed and must be reopened.
  int32_t decode(const uint8_t *data, size_t len, uint64_t id, Picture *out);
  void close();
  bool ready() const { return (bool)mft_; }
  bool hardware() const { return hw_; }

 private:
  HRESULT pick_output();
  Com<IMFTransform> mft_;
  Com<IMFDXGIDeviceManager> manager_;
  bool hw_ = false;
  bool provides_ = false;
  bv_av1 av1_ = {};
  DWORD out_size_ = 0;
  uint32_t codec_ = 0, w_ = 0, h_ = 0; // announced
  uint32_t cw_ = 0, ch_ = 0, stride_ = 0;
};
// Mask of codecs that can be shown here. AV1 only where the GPU decoded a test picture at once.
int32_t bvw_decoder_codecs();
void bvw_av1_failed(); // from now on, AV1 isn't offered
