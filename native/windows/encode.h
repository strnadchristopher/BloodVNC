// Media Foundation encoder for H.264, or AV1 on a GPU that has it: one NV12 picture in, one access unit out.
#pragma once
#include "decode.h"

struct ICodecAPI;

class Encoder {
 public:
  // Tries the GPU's encoders on `device` first, AV1 before H.264 when `av1` is set, then Windows' own CPU encoder.
  // Encoding AV1 is UNTESTED: it has never run on a GPU that can.
  int32_t open(ID3D11Device *device, uint32_t w, uint32_t h, uint32_t fps, uint32_t kbps, bool allow_hardware, bool av1);
  // Hardware takes `texture` (NV12). Software takes the two planes in memory.
  // Returns the access unit's length, held until the next call, or < 0.
  int32_t encode(ID3D11Texture2D *texture, const uint8_t *y, uint32_t y_pitch, const uint8_t *uv, uint32_t uv_pitch, uint64_t id, bool key);
  void bitrate(uint32_t kbps);
  void close();
  ~Encoder();
  bool ready() const { return (bool)mft_; }
  bool hardware() const { return hw_; }
  uint32_t codec() const { return codec_; }
  const uint8_t *data() const { return buf_; }
  bool is_key() const { return key_; }

 private:
  HRESULT configure(ID3D11Device *device, uint32_t w, uint32_t h, uint32_t fps, uint32_t kbps);
  HRESULT wait_event(DWORD type);
  int32_t take_output();
  Com<IMFTransform> mft_;
  Com<IMFMediaEventGenerator> events_;
  Com<IMFDXGIDeviceManager> manager_;
  ICodecAPI *api_ = nullptr;
  bool hw_ = false, key_ = false, provides_ = false;
  int need_input_ = 0, have_output_ = 0;
  uint32_t w_ = 0, h_ = 0, fps_ = 60, codec_ = BV_CODEC_H264;
  bv_av1 av1_ = {};
  DWORD out_size_ = 0;
  uint8_t *buf_ = nullptr;
  size_t cap_ = 0;
  uint8_t header_[512];
  uint32_t header_len_ = 0;
};
