#include "media.h"
#ifdef __MINGW32__
__CRT_UUID_DECL(ICodecAPI, 0x901db4c7, 0x31ce, 0x41a2, 0x85, 0xdc, 0x8f, 0xa0, 0xbf, 0x41, 0xb8, 0xda)
#endif

void mfInit() { CoInitializeEx(nullptr, COINIT_MULTITHREADED); static HRESULT h = MFStartup(MF_VERSION, MFSTARTUP_LITE); if (FAILED(h)) logf("MFStartup %08lx", h); }

bool Gpu::init(IDXGIAdapter* a) {
  static const D3D_FEATURE_LEVEL L[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
  UINT fl = D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT;
  HRESULT h = D3D11CreateDevice(a, a ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr, fl, L, 4, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
  if (FAILED(h)) h = D3D11CreateDevice(a, a ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, L, 4, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
  if (FAILED(h)) { logf("D3D11CreateDevice %08lx", h); return false; }
  ComPtr<ID3D11Multithread> mt; if (SUCCEEDED(ctx.As(&mt))) mt->SetMultithreadProtected(TRUE);
  ComPtr<IDXGIDevice1> dd; ComPtr<IDXGIAdapter> ad; DXGI_ADAPTER_DESC d;
  if (SUCCEEDED(dev.As(&dd))) { dd->SetMaximumFrameLatency(1); if (SUCCEEDED(dd->GetAdapter(&ad)) && SUCCEEDED(ad->GetDesc(&d))) { luid = d.AdapterLuid; logf("gpu: %s", narrow(d.Description).c_str()); } }
  dev.As(&vdev); ctx.As(&vctx);
  return true;
}

bool Blitter::blit(Gpu& g, ID3D11Texture2D* in, UINT slice, UINT iw, UINT ih, ID3D11Texture2D* out, UINT ow, UINT oh, const RECT& dst, bool toYuv, D3D11_VIDEO_PROCESSOR_ROTATION rot) {
  if (!g.vdev || !g.vctx) return false;
  if (!vp_ || iw != iw_ || ih != ih_ || ow != ow_ || oh != oh_) {
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC c{D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE, {60, 1}, iw, ih, {60, 1}, ow, oh, D3D11_VIDEO_USAGE_OPTIMAL_SPEED};
    vp_.Reset(); en_.Reset();
    HRESULT h = g.vdev->CreateVideoProcessorEnumerator(&c, &en_);
    if (SUCCEEDED(h)) h = g.vdev->CreateVideoProcessor(en_.Get(), 0, &vp_);
    if (FAILED(h)) { logf("video processor %08lx", h); return false; }
    iw_ = iw; ih_ = ih; ow_ = ow; oh_ = oh;
  }
  D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC id{}; id.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D; id.Texture2D.ArraySlice = slice;
  D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC od{}; od.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
  ComPtr<ID3D11VideoProcessorInputView> iv; ComPtr<ID3D11VideoProcessorOutputView> ov;
  HRESULT h = g.vdev->CreateVideoProcessorInputView(in, en_.Get(), &id, &iv);
  if (SUCCEEDED(h)) h = g.vdev->CreateVideoProcessorOutputView(out, en_.Get(), &od, &ov);
  if (FAILED(h)) { logf("video view %08lx", h); return false; }
  auto v = g.vctx.Get(); auto p = vp_.Get();
  // full-range RGB on both ends, BT.709 limited range in between
  D3D11_VIDEO_PROCESSOR_COLOR_SPACE rgb{}, yuv{};
  yuv.YCbCr_Matrix = 1; yuv.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235; rgb.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
  v->VideoProcessorSetStreamColorSpace(p, 0, toYuv ? &rgb : &yuv);
  v->VideoProcessorSetOutputColorSpace(p, toYuv ? &yuv : &rgb);
  v->VideoProcessorSetStreamAutoProcessingMode(p, 0, FALSE);
  v->VideoProcessorSetStreamFrameFormat(p, 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
  v->VideoProcessorSetStreamRotation(p, 0, rot != D3D11_VIDEO_PROCESSOR_ROTATION_IDENTITY, rot);
  RECT src{0, 0, (LONG)iw, (LONG)ih}, full{0, 0, (LONG)ow, (LONG)oh};
  v->VideoProcessorSetStreamSourceRect(p, 0, TRUE, &src);
  v->VideoProcessorSetStreamDestRect(p, 0, TRUE, &dst);
  v->VideoProcessorSetOutputTargetRect(p, TRUE, &full);
  D3D11_VIDEO_PROCESSOR_STREAM s{}; s.Enable = TRUE; s.pInputSurface = iv.Get();
  h = v->VideoProcessorBlt(p, ov.Get(), 0, 1, &s);
  if (FAILED(h)) { logf("video blt %08lx", h); return false; }
  return true;
}

// ---------------------------------------------------------------- encoder
static void setU32(ICodecAPI* a, const GUID& id, uint32_t v) { if (!a) return; VARIANT x; VariantInit(&x); x.vt = VT_UI4; x.ulVal = v; a->SetValue(&id, &x); }
static void setBool(ICodecAPI* a, const GUID& id, bool v) { if (!a) return; VARIANT x; VariantInit(&x); x.vt = VT_BOOL; x.boolVal = v ? VARIANT_TRUE : VARIANT_FALSE; a->SetValue(&id, &x); }

bool Encoder::tryOpen(IMFActivate* act, IMFTransform* sw, bool async) {
  t_.Reset(); api_.Reset(); eg_.Reset(); mgr_.Reset(); d3dIn_ = false;
  HRESULT h = S_OK;
  if (sw) t_ = sw; else if (FAILED(h = act->ActivateObject(IID_PPV_ARGS(&t_)))) { logf("encoder activate %08lx", h); return false; }
  ComPtr<IMFAttributes> at;
  if (SUCCEEDED(t_->GetAttributes(&at)) && at) {
    if (async) at->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
    at->SetUINT32(MF_LOW_LATENCY, TRUE);
    UINT32 aware = 0; at->GetUINT32(MF_SA_D3D11_AWARE, &aware);
    if (async && aware) {
      UINT tok;
      if (SUCCEEDED(MFCreateDXGIDeviceManager(&tok, &mgr_)) && SUCCEEDED(mgr_->ResetDevice(g_->dev.Get(), tok)) &&
          SUCCEEDED(h = t_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, (ULONG_PTR)mgr_.Get()))) d3dIn_ = true;
      else logf("encoder d3d manager %08lx", h);
    }
  }
  if (async && !d3dIn_) return false;
  t_.As(&api_);
  setU32(api_.Get(), CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_CBR);
  setU32(api_.Get(), CODECAPI_AVEncCommonMeanBitRate, rate_);
  setBool(api_.Get(), CODECAPI_AVEncCommonLowLatency, true);
  setBool(api_.Get(), CODECAPI_AVLowLatencyMode, true);
  setU32(api_.Get(), CODECAPI_AVEncMPVDefaultBPictureCount, 0);
  setU32(api_.Get(), CODECAPI_AVEncMPVGOPSize, 36000);          // key frames only when asked for
  setU32(api_.Get(), CODECAPI_AVEncCommonQualityVsSpeed, hw ? 50 : 0);

  auto type = [&](const GUID& sub, UINT32 profile) {
    ComPtr<IMFMediaType> m; MFCreateMediaType(&m);
    m->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video); m->SetGUID(MF_MT_SUBTYPE, sub);
    MFSetAttributeSize(m.Get(), MF_MT_FRAME_SIZE, w_, h_); MFSetAttributeRatio(m.Get(), MF_MT_FRAME_RATE, 60, 1);
    MFSetAttributeRatio(m.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    m->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    m->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709); m->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    if (profile) { m->SetUINT32(MF_MT_AVG_BITRATE, rate_); m->SetUINT32(MF_MT_MPEG2_PROFILE, profile); }
    return m;
  };
  h = t_->SetOutputType(0, type(MFVideoFormat_H264, eAVEncH264VProfile_High).Get(), 0);
  if (FAILED(h)) h = t_->SetOutputType(0, type(MFVideoFormat_H264, eAVEncH264VProfile_Main).Get(), 0);
  if (SUCCEEDED(h)) h = t_->SetInputType(0, type(MFVideoFormat_NV12, 0).Get(), 0);
  if (FAILED(h)) { logf("encoder types %08lx", h); return false; }
  hdr_.clear();
  ComPtr<IMFMediaType> cur; UINT32 n = 0;
  if (SUCCEEDED(t_->GetOutputCurrentType(0, &cur)) && SUCCEEDED(cur->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &n)) && n) { hdr_.resize(n); cur->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, hdr_.data(), n, &n); }
  t_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
  h = t_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
  if (async) {
    if (FAILED(t_.As(&eg_))) return false;
    th_ = std::thread([this] { SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST); events(); });
    if (!ready(2000)) { logf("encoder never asked for input"); close(); return false; }
  }
  return true;
}

bool Encoder::open(Gpu& g, UINT w, UINT h, uint32_t rate, Out out) {
  close();
  g_ = &g; w_ = w; h_ = h; rate_ = rate; out_ = std::move(out);
#ifdef KARU_TEST
  if (!getenv("KARU_SOFT"))
#endif
  if (g.vdev) {
    MFT_REGISTER_TYPE_INFO in{MFMediaType_Video, MFVideoFormat_NV12}, ot{MFMediaType_Video, MFVideoFormat_H264};
    using Enum2 = HRESULT(WINAPI*)(GUID, UINT32, const MFT_REGISTER_TYPE_INFO*, const MFT_REGISTER_TYPE_INFO*, IMFAttributes*, IMFActivate***, UINT32*);
    auto e2 = (Enum2)(void*)GetProcAddress(GetModuleHandleW(L"mfplat.dll"), "MFTEnum2");
    ComPtr<IMFAttributes> at; MFCreateAttributes(&at, 1);
    static const GUID LUID_KEY = {0x1d39518c, 0xe220, 0x4da8, {0xa0, 0x7f, 0xba, 0x17, 0x25, 0x52, 0xd6, 0xb1}};   // MFT_ENUM_ADAPTER_LUID
    at->SetBlob(LUID_KEY, (UINT8*)&g.luid, sizeof g.luid);
    IMFActivate** a = nullptr; UINT32 n = 0;
    UINT32 fl = MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER;
    HRESULT r = e2 ? e2(MFT_CATEGORY_VIDEO_ENCODER, fl, &in, &ot, at.Get(), &a, &n) : MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, fl, &in, &ot, &a, &n);
    if (FAILED(r)) { n = 0; logf("encoder list %08lx", r); }
    bool ok = false;
    for (UINT32 i = 0; i < n; i++) {
      if (!ok) {
        wchar_t* s = nullptr; UINT32 l; name = SUCCEEDED(a[i]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &s, &l)) ? s : L"?"; CoTaskMemFree(s);
        hw = true; ok = tryOpen(a[i], nullptr, true);
        logf("encoder %s: %s", narrow(name).c_str(), ok ? "ok" : "not usable");
        if (!ok) close();
      }
      a[i]->Release();
    }
    CoTaskMemFree(a);
    if (ok) return true;
  }
  return software();
}
bool Encoder::openCpu(UINT w, UINT h, uint32_t rate, Out out) { close(); g_ = nullptr; w_ = w; h_ = h; rate_ = rate; out_ = std::move(out); return software(); }
bool Encoder::software() {
  hw = false; name = L"software";
  ComPtr<IMFTransform> s;
  static const GUID CLSID_H264Enc = {0x6ca50344, 0x051a, 0x4ded, {0x97, 0x79, 0xa4, 0x33, 0x05, 0x16, 0x5e, 0x35}};
  HRESULT r = CoCreateInstance(CLSID_H264Enc, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&s));
  if (FAILED(r)) { logf("software encoder %08lx", r); return false; }
  bool ok = tryOpen(nullptr, s.Get(), false);
  logf("encoder software: %s", ok ? "ok" : "not usable");
  return ok;
}
void Encoder::close() {
  closing_ = true;
  if (t_) { t_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0); t_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0); }
  ComPtr<IMFShutdown> sd; if (eg_ && SUCCEEDED(t_.As(&sd))) sd->Shutdown();     // unblocks GetEvent
  if (th_.joinable()) th_.join();
  t_.Reset(); api_.Reset(); eg_.Reset(); mgr_.Reset(); stage_.Reset();
  need_ = 0; broken_ = false; closing_ = false; n_ = 0; Lock l(tsM_); ts_.clear();
}
void Encoder::setBitrate(uint32_t b) {
  if (!api_ || b == rate_ || (b > rate_ * 0.95 && b < rate_ * 1.05)) return;
  rate_ = b; setU32(api_.Get(), CODECAPI_AVEncCommonMeanBitRate, b);
}
bool Encoder::ready(DWORD ms) {
  if (!eg_) return true;
  uint32_t t = nowMs();
  while (need_ <= 0 && !broken_) { uint32_t e = nowMs() - t; if (e >= ms) return false; needEv_.wait(ms - e); }
  return need_ > 0;
}
void Encoder::events() {
  while (!closing_) {
    ComPtr<IMFMediaEvent> e; MediaEventType ty = MEUnknown;
    HRESULT h = eg_->GetEvent(0, &e);
    if (FAILED(h)) { if (!closing_) { logf("encoder event %08lx", h); broken_ = true; } break; }
    e->GetType(&ty);
    if (ty == METransformNeedInput) { need_++; needEv_.set(); }
    else if (ty == METransformHaveOutput) { if (!drain() && !closing_) { broken_ = true; needEv_.set(); break; } }
    else if (ty == MEError) { broken_ = true; needEv_.set(); break; }
  }
}
bool Encoder::drain() {      // one ProcessOutput; for the sync encoder "needs more input" is not an error
  MFT_OUTPUT_STREAM_INFO si{}; t_->GetOutputStreamInfo(0, &si);
  MFT_OUTPUT_DATA_BUFFER o{}; ComPtr<IMFSample> own;
  if (!(si.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES))) {
    ComPtr<IMFMediaBuffer> b; MFCreateSample(&own); MFCreateMemoryBuffer(std::max<DWORD>(si.cbSize, w_ * h_ * 3 / 2), &b); own->AddBuffer(b.Get()); o.pSample = own.Get();
  }
  DWORD st = 0; HRESULT h = t_->ProcessOutput(0, 1, &o, &st);
  if (o.pEvents) o.pEvents->Release();
  if (h == MF_E_TRANSFORM_STREAM_CHANGE) {
    ComPtr<IMFMediaType> m; if (SUCCEEDED(t_->GetOutputAvailableType(0, 0, &m))) t_->SetOutputType(0, m.Get(), 0);
    return true;
  }
  if (FAILED(h)) { if (h != MF_E_TRANSFORM_NEED_MORE_INPUT) logf("encoder output %08lx", h); return false; }
  ComPtr<IMFSample> s; if (own) s = own; else *s.GetAddressOf() = o.pSample;      // take over the reference (MinGW's Attach adds one, which leaks)
  UINT32 key = 0; s->GetUINT32(MFSampleExtension_CleanPoint, &key);
  LONGLONG tm = 0; s->GetSampleTime(&tm);
  uint32_t ts = nowMs();
  { Lock l(tsM_); auto it = ts_.find(tm / 1000); if (it != ts_.end()) ts = it->second; ts_.erase(ts_.begin(), ts_.upper_bound(tm / 1000)); }
  ComPtr<IMFMediaBuffer> b; BYTE* p; DWORD n;
  if (FAILED(s->ConvertToContiguousBuffer(&b)) || FAILED(b->Lock(&p, nullptr, &n))) return false;
  Bytes d;
  if (key && !hdr_.empty()) {          // some encoders keep SPS/PPS out of the stream
    bool has = false; for (DWORD i = 0; i + 4 < n && i < 256; i++) has |= !p[i] && !p[i + 1] && p[i + 2] == 1 && (p[i + 3] & 31) == 7;
    if (!has) d = hdr_;
  }
  d.insert(d.end(), p, p + n); b->Unlock();
  out_(std::move(d), key, ts);
  return true;
}
bool Encoder::encode(ID3D11Texture2D* tex, bool key, uint32_t ts) {
  if (broken_ || !t_) return false;
  ComPtr<IMFMediaBuffer> b; HRESULT h;
  if (d3dIn_) {
    h = MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), tex, 0, FALSE, &b);
    if (FAILED(h)) return false;
    DWORD len = 0; ComPtr<IMF2DBuffer> b2; if (SUCCEEDED(b.As(&b2))) b2->GetContiguousLength(&len);
    b->SetCurrentLength(len);
  } else {
    D3D11_TEXTURE2D_DESC d; tex->GetDesc(&d);
    if (!stage_) { d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0; if (FAILED(g_->dev->CreateTexture2D(&d, nullptr, &stage_))) return false; }
    g_->ctx->CopyResource(stage_.Get(), tex);
    D3D11_MAPPED_SUBRESOURCE m; if (FAILED(g_->ctx->Map(stage_.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
    BYTE* q; MFCreateMemoryBuffer(w_ * h_ * 3 / 2, &b); b->Lock(&q, nullptr, nullptr);
    for (UINT y = 0; y < h_ * 3 / 2; y++) memcpy(q + y * w_, (BYTE*)m.pData + y * m.RowPitch, w_);
    b->Unlock(); b->SetCurrentLength(w_ * h_ * 3 / 2); g_->ctx->Unmap(stage_.Get(), 0);
  }
  return feed(b.Get(), key, ts);
}
bool Encoder::encodeCpu(const uint8_t* p, bool key, uint32_t ts) {
  if (broken_ || !t_) return false;
  ComPtr<IMFMediaBuffer> b; BYTE* q; DWORD n = w_ * h_ * 3 / 2;
  if (FAILED(MFCreateMemoryBuffer(n, &b)) || FAILED(b->Lock(&q, nullptr, nullptr))) return false;
  memcpy(q, p, n); b->Unlock(); b->SetCurrentLength(n); return feed(b.Get(), key, ts);
}
bool Encoder::feed(IMFMediaBuffer* b, bool key, uint32_t ts) {
  ComPtr<IMFSample> s; HRESULT h;
  MFCreateSample(&s); s->AddBuffer(b);
  LONGLONG tm = n_++ * 166667; s->SetSampleTime(tm); s->SetSampleDuration(166667);
  { Lock l(tsM_); ts_[tm / 1000] = ts; if (ts_.size() > 100) ts_.erase(ts_.begin()); }
  if (key) setU32(api_.Get(), CODECAPI_AVEncVideoForceKeyFrame, 1);
  need_--;
  h = t_->ProcessInput(0, s.Get(), 0);
  if (FAILED(h)) { logf("encoder input %08lx", h); return false; }
  if (!eg_) while (drain()) {}
  return true;
}

// ---------------------------------------------------------------- decoder
bool Decoder::open(Gpu& g) {
  g_ = &g; t_.Reset(); mgr_.Reset(); w_ = h_ = 0; n_ = 0; hw = false;
  static const GUID CLSID_H264Dec = {0x62ce7e72, 0x4c71, 0x4d20, {0xb1, 0x5d, 0x45, 0x28, 0x31, 0xa8, 0x7d, 0x9d}};
  HRESULT h = CoCreateInstance(CLSID_H264Dec, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&t_));
  if (FAILED(h)) { logf("decoder %08lx", h); return false; }
  ComPtr<IMFAttributes> at; UINT32 aware = 0;
  if (SUCCEEDED(t_->GetAttributes(&at))) { at->SetUINT32(CODECAPI_AVLowLatencyMode, TRUE); at->SetUINT32(MF_LOW_LATENCY, TRUE); at->GetUINT32(MF_SA_D3D11_AWARE, &aware); }
  ComPtr<ICodecAPI> api; if (SUCCEEDED(t_.As(&api))) setBool(api.Get(), CODECAPI_AVLowLatencyMode, true);
  if (aware && g.vdev) {
    UINT tok; if (SUCCEEDED(MFCreateDXGIDeviceManager(&tok, &mgr_)) && SUCCEEDED(mgr_->ResetDevice(g.dev.Get(), tok)))
      hw = SUCCEEDED(t_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, (ULONG_PTR)mgr_.Get()));
  }
  ComPtr<IMFMediaType> m; MFCreateMediaType(&m);
  m->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video); m->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
  m->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
  h = t_->SetInputType(0, m.Get(), 0);
  if (FAILED(h)) { logf("decoder input type %08lx", h); return false; }
  setOut();
  t_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0); t_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
  logf("decoder: %s", hw ? "gpu" : "software");
  return true;
}
bool Decoder::setOut() {
  for (DWORD i = 0;; i++) {
    ComPtr<IMFMediaType> m; if (FAILED(t_->GetOutputAvailableType(0, i, &m))) return false;
    GUID s; m->GetGUID(MF_MT_SUBTYPE, &s);
    if (s != MFVideoFormat_NV12) continue;
    if (FAILED(t_->SetOutputType(0, m.Get(), 0))) return false;
    UINT32 w = 0, h = 0; MFGetAttributeSize(m.Get(), MF_MT_FRAME_SIZE, &w, &h);
    ch_ = h; UINT32 st = 0; stride_ = SUCCEEDED(m->GetUINT32(MF_MT_DEFAULT_STRIDE, &st)) && (INT32)st > 0 ? st : w;
    MFVideoArea a; if (SUCCEEDED(m->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, (UINT8*)&a, sizeof a, nullptr)) && a.Area.cx > 0 && a.Area.cy > 0) { w = a.Area.cx; h = a.Area.cy; }
    w_ = w; h_ = h;
    return true;
  }
}
bool Decoder::decode(const uint8_t* p, size_t n, const std::function<void(ID3D11Texture2D*, UINT, UINT, UINT)>& out) {
  if (!t_) return false;
  ComPtr<IMFMediaBuffer> b; ComPtr<IMFSample> s; BYTE* q;
  MFCreateMemoryBuffer((DWORD)n, &b); b->Lock(&q, nullptr, nullptr); memcpy(q, p, n); b->Unlock(); b->SetCurrentLength((DWORD)n);
  MFCreateSample(&s); s->AddBuffer(b.Get()); s->SetSampleTime(n_++ * 166667); s->SetSampleDuration(166667);
  bool fed = false;
  for (int guard = 0; guard < 64; guard++) {
    if (!fed) {
      HRESULT h = t_->ProcessInput(0, s.Get(), 0);
      if (SUCCEEDED(h)) fed = true; else if (h != MF_E_NOTACCEPTING) { logf("decoder input %08lx", h); return false; }
    }
    MFT_OUTPUT_STREAM_INFO si{}; t_->GetOutputStreamInfo(0, &si);
    MFT_OUTPUT_DATA_BUFFER o{}; ComPtr<IMFSample> own;
    if (!(si.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES))) {
      ComPtr<IMFMediaBuffer> ob; MFCreateSample(&own); MFCreateMemoryBuffer(std::max<DWORD>(si.cbSize, 4096), &ob); own->AddBuffer(ob.Get()); o.pSample = own.Get();
    }
    DWORD st = 0; HRESULT h = t_->ProcessOutput(0, 1, &o, &st);
    if (o.pEvents) o.pEvents->Release();
    if (h == MF_E_TRANSFORM_NEED_MORE_INPUT) { if (fed) return true; continue; }
    if (h == MF_E_TRANSFORM_STREAM_CHANGE) { if (!setOut()) return false; continue; }
    if (FAILED(h)) { logf("decoder output %08lx", h); return false; }
    ComPtr<IMFSample> r; if (own) r = own; else *r.GetAddressOf() = o.pSample;      // see above; a leaked sample stalls the decoder's pool
    ComPtr<IMFMediaBuffer> ob; if (!r || FAILED(r->GetBufferByIndex(0, &ob))) continue;
    ComPtr<IMFDXGIBuffer> db; ComPtr<ID3D11Texture2D> tex; UINT sl = 0;
    if (SUCCEEDED(ob.As(&db)) && SUCCEEDED(db->GetResource(IID_PPV_ARGS(&tex)))) { db->GetSubresourceIndex(&sl); out(tex.Get(), sl, w_, h_); continue; }
    UINT tw = (w_ + 1) & ~1u, th = (h_ + 1) & ~1u;
    if (!up_ || upW_ != tw || upH_ != th) {
      D3D11_TEXTURE2D_DESC d{tw, th, 1, 1, DXGI_FORMAT_NV12, {1, 0}, D3D11_USAGE_DYNAMIC, D3D11_BIND_SHADER_RESOURCE, D3D11_CPU_ACCESS_WRITE, 0};
      up_.Reset(); h = g_->dev->CreateTexture2D(&d, nullptr, &up_);
      if (FAILED(h)) { logf("upload texture %08lx", h); return false; }
      upW_ = tw; upH_ = th;
    }
    BYTE* y; DWORD len; D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ob->Lock(&y, nullptr, &len))) continue;
    if (len >= stride_ * ch_ * 3 / 2 && SUCCEEDED(g_->ctx->Map(up_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
      for (UINT i = 0; i < th; i++) memcpy((BYTE*)m.pData + i * m.RowPitch, y + i * stride_, tw);
      for (UINT i = 0; i < th / 2; i++) memcpy((BYTE*)m.pData + (th + i) * m.RowPitch, y + (ch_ + i) * stride_, tw);
      g_->ctx->Unmap(up_.Get(), 0);
      ob->Unlock(); out(up_.Get(), 0, w_, h_);
    } else ob->Unlock();
  }
  return true;
}
