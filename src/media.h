#pragma once
#include "common.h"
#include <d3d11_1.h>
#include <d3d11_4.h>
#include <dxgi1_5.h>
#include <wrl/client.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mferror.h>
#include <mftransform.h>
#include <strmif.h>
#include <codecapi.h>
using Microsoft::WRL::ComPtr;

struct Gpu {
  ComPtr<ID3D11Device> dev; ComPtr<ID3D11DeviceContext> ctx;
  ComPtr<ID3D11VideoDevice> vdev; ComPtr<ID3D11VideoContext> vctx;
  LUID luid{};
  bool init(IDXGIAdapter* a);                 // null: default adapter
};

// GPU scaler / colour converter (BGRA → NV12 and back)
class Blitter {
  ComPtr<ID3D11VideoProcessorEnumerator> en_; ComPtr<ID3D11VideoProcessor> vp_;
  UINT iw_ = 0, ih_ = 0, ow_ = 0, oh_ = 0;
public:
  bool blit(Gpu& g, ID3D11Texture2D* in, UINT slice, UINT iw, UINT ih, ID3D11Texture2D* out, UINT ow, UINT oh, const RECT& dst,
            bool toYuv, D3D11_VIDEO_PROCESSOR_ROTATION rot = D3D11_VIDEO_PROCESSOR_ROTATION_IDENTITY);
};

// H.264 through Media Foundation: the GPU's encoder when there is one, Microsoft's software one otherwise
class Encoder {
public:
  using Out = std::function<void(Bytes&&, bool key, uint32_t ts)>;
  ~Encoder() { close(); }
  bool open(Gpu& g, UINT w, UINT h, uint32_t bitrate, Out out);
  bool openCpu(UINT w, UINT h, uint32_t bitrate, Out out);     // no GPU involved at all
  bool encodeCpu(const uint8_t* nv12, bool key, uint32_t ts);
  void close();
  bool encode(ID3D11Texture2D* nv12, bool key, uint32_t ts);   // false: encoder broke, reopen
  bool ready(DWORD ms);                                        // may take another frame
  void setBitrate(uint32_t b);
  std::wstring name; bool hw = false;
private:
  bool tryOpen(IMFActivate* act, IMFTransform* sw, bool async);
  bool drain();
  bool software();
  bool feed(IMFMediaBuffer* b, bool key, uint32_t ts);
  void events();
  Gpu* g_ = nullptr; UINT w_ = 0, h_ = 0; uint32_t rate_ = 0; Out out_;
  ComPtr<IMFTransform> t_; ComPtr<ICodecAPI> api_; ComPtr<IMFMediaEventGenerator> eg_; ComPtr<IMFDXGIDeviceManager> mgr_;
  ComPtr<ID3D11Texture2D> stage_; bool d3dIn_ = false;
  std::atomic<int> need_{0}; Event needEv_; std::atomic<bool> broken_{false}, closing_{false}; std::thread th_;
  int64_t n_ = 0; Bytes hdr_;
  std::mutex tsM_; std::map<int64_t, uint32_t> ts_;
};

class Decoder {
public:
  bool open(Gpu& g);
  // Calls out for each decoded picture. visible size w×h; tex may be an array (slice).
  bool decode(const uint8_t* p, size_t n, const std::function<void(ID3D11Texture2D*, UINT slice, UINT w, UINT h)>& out);
  bool hw = false;
private:
  bool setOut();
  Gpu* g_ = nullptr; ComPtr<IMFTransform> t_; ComPtr<IMFDXGIDeviceManager> mgr_;
  UINT w_ = 0, h_ = 0, stride_ = 0, ch_ = 0; int64_t n_ = 0;
  ComPtr<ID3D11Texture2D> up_; UINT upW_ = 0, upH_ = 0;
};
void mfInit();
