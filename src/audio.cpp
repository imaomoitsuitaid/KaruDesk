#include "audio.h"
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <avrt.h>
#include <wrl/client.h>
using Microsoft::WRL::ComPtr;

static const GUID kEnum = {0xbcde0395, 0xe52f, 0x467c, {0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e}}, kIEnum = {0xa95664d2, 0x9614, 0x4f35, {0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6}},
  kClient = {0x1cb9ad4c, 0xdbfa, 0x4c32, {0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2}}, kCap = {0xc8adbd64, 0xe71e, 0x48a0, {0xa4, 0xde, 0x18, 0x5c, 0x39, 0x5c, 0xd3, 0x17}},
  kRen = {0xf294acfc, 0x3146, 0x4483, {0xa7, 0xbf, 0xad, 0xdc, 0xa7, 0xc2, 0x60, 0xe2}}, kFloat = {3, 0, 0x10, {0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71}};

static ComPtr<IMMDevice> output(std::wstring* id) {
  ComPtr<IMMDeviceEnumerator> e; ComPtr<IMMDevice> d;
  if (FAILED(CoCreateInstance(kEnum, nullptr, CLSCTX_ALL, kIEnum, (void**)e.GetAddressOf())) || FAILED(e->GetDefaultAudioEndpoint(eRender, eConsole, &d))) return nullptr;
  wchar_t* s = nullptr; if (id && SUCCEEDED(d->GetId(&s))) { *id = s; CoTaskMemFree(s); }
  return d;
}

// ---------------------------------------------------------------- host
void AudioTx::feed(const int16_t* s, uint32_t frames, uint32_t rate) {
  if (rate != rate_) { rate_ = rate; acc_.clear(); }
  acc_.insert(acc_.end(), s, s + frames * 2);
  size_t at = 0; constexpr size_t N = AFRAMES * 2;
  for (; acc_.size() - at >= N; at += N) {
    bool loud = false; for (size_t i = 0; i < N; i++) loud |= acc_[at + i] != 0;
    quiet_ = loud ? 0 : quiet_ + 1;
    if (quiet_ > 100) continue;                       // half a second of digital silence: stop sending
    Wr w; w.put(++seq_).put(rate).raw(&acc_[at], N * 2);
    { Lock l(m_); sent_[seq_] = w.b; if (sent_.size() > 100) sent_.erase(sent_.begin()); }
    send_(w.b);
  }
  acc_.erase(acc_.begin(), acc_.begin() + at);
}
void AudioTx::onNack(const uint8_t* p, size_t n) {
  Rd r(p, n);
  while (r.n >= 4) { uint32_t q = r.get<uint32_t>(); Bytes b; { Lock l(m_); auto it = sent_.find(q); if (it != sent_.end()) b = it->second; } if (!b.empty()) send_(b); }
}
bool AudioTx::capture() {
  std::wstring id; auto d = output(&id); if (!d) return false;
  ComPtr<IAudioClient> c; ComPtr<IAudioCaptureClient> cc; WAVEFORMATEX* f = nullptr;
  HRESULT h = d->Activate(kClient, CLSCTX_ALL, nullptr, (void**)c.GetAddressOf());
  if (SUCCEEDED(h)) h = c->GetMixFormat(&f);
  if (FAILED(h)) { logf("audio device %08lx", h); return false; }
  uint32_t rate = f->nSamplesPerSec, ch = f->nChannels, bits = f->wBitsPerSample; bool fl = f->wFormatTag == WAVE_FORMAT_IEEE_FLOAT;
  if (f->wFormatTag == WAVE_FORMAT_EXTENSIBLE) fl = !memcmp(&((WAVEFORMATEXTENSIBLE*)f)->SubFormat, &kFloat, sizeof(GUID));
  h = c->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, 1000000, 0, f, nullptr);
  CoTaskMemFree(f);
  if (SUCCEEDED(h)) h = c->GetService(kCap, (void**)cc.GetAddressOf());
  if (SUCCEEDED(h)) h = c->Start();
  if (FAILED(h) || !((fl && bits == 32) || (!fl && bits == 16))) { logf("audio capture %08lx (%u bit)", h, bits); return false; }
  uint32_t div = rate > 48000 ? (rate + 47999) / 48000 : 1;           // 96 and 192 kHz devices: average down
  logf("audio: %u Hz, %u ch", rate, ch);
  std::vector<int16_t> o; double sum[2] = {}; uint32_t k = 0, chk = nowMs();
  while (!stop_) {
    Sleep(4);
    if (nowMs() - chk > 1000) { chk = nowMs(); std::wstring now; if (!output(&now) || now != id) return true; }     // output switched
    UINT32 n; BYTE* p; DWORD fg;
    for (;;) {
      h = cc->GetNextPacketSize(&n); if (FAILED(h)) return true;
      if (!n) break;
      if (FAILED(cc->GetBuffer(&p, &n, &fg, nullptr, nullptr))) return true;
      bool mute = fg & AUDCLNT_BUFFERFLAGS_SILENT; o.clear();
      for (UINT32 i = 0; i < n; i++) {
        auto at = [&](uint32_t c_) -> double { return mute ? 0 : fl ? ((float*)p)[i * ch + c_] : ((int16_t*)p)[i * ch + c_] / 32768.0; };
        double l = at(0), r = ch > 1 ? at(1) : l;
        if (ch >= 6) { double mid = at(2) * 0.707; l += mid + at(4) * 0.5; r += mid + at(5) * 0.5; }       // 5.1: keep centre and surrounds audible
        sum[0] += l; sum[1] += r;
        if (++k == div) { for (double& s : sum) { o.push_back((int16_t)std::clamp(s / div * 32767.0 + (s < 0 ? -0.5 : 0.5), -32768.0, 32767.0)); s = 0; } k = 0; }
      }
      cc->ReleaseBuffer(n);
      feed(o.data(), (uint32_t)o.size() / 2, rate / div);
    }
  }
  c->Stop();
  return true;
}
void AudioTx::loop() {
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  DWORD ix = 0; HANDLE t = AvSetMmThreadCharacteristicsW(L"Audio", &ix);
  while (!stop_) { bool had = capture(); for (int i = 0; i < (had ? 5 : 40) && !stop_; i++) Sleep(50); }
  if (t) AvRevertMmThreadCharacteristics(t);
  CoUninitialize();
}

// ---------------------------------------------------------------- jitter buffer
void Jitter::reset() { q_.clear(); asked_.clear(); play_ = any_ = false; pos_ = AFRAMES; next_ = top_ = 0; target_ = 8; fade_ = 0; }
void Jitter::put(uint32_t s, const int16_t* d) {
  if (any_ && s < next_) { if (play_ && next_ - s < 100) target_ = std::min(target_ + 1, 40u); return; }        // came too late: hold back a little more
  if (any_ && s > top_ + 1000) reset();
  if (!any_) { any_ = true; next_ = s; }
  top_ = std::max(top_, s); auto& p = q_[s]; memcpy(p.data(), d, sizeof(P)); asked_.erase(s);
  while (q_.size() > 100) { q_.erase(q_.begin()); next_ = q_.begin()->first; }
}
std::vector<uint32_t> Jitter::missing(uint32_t) {
  std::vector<uint32_t> r;
  if (any_) for (uint32_t s = next_; s < top_ && r.size() < 40; s++) if (!q_.count(s) && asked_.insert(s).second) r.push_back(s);
  while (asked_.size() > 200) asked_.erase(asked_.begin());
  return r;
}
bool Jitter::pull() {
  if (!play_) { if (!any_ || top_ + 1 - next_ < target_ || q_.empty()) return false; play_ = true; next_ = q_.begin()->first; fade_ = 1; }
  if (q_.empty()) { play_ = false; dry++; next_ = top_ + 1; if (calm_ > 400) calm_ = 0; else target_ = std::min(target_ + 2, 40u); return false; }
  if (++calm_ > 6000) { calm_ = 0; if (target_ > 8) target_--; }       // half a minute without trouble
  uint32_t have = top_ + 1 - next_;
  bool skip = have > target_ + 10 && q_.count(next_) && q_.count(next_ + 1);        // the two sound clocks drift apart: drop 5 ms, blended
  P a; bool ok = q_.count(next_);
  if (ok) a = q_[next_]; else { a = last_; for (size_t i = 0; i < a.size(); i++) a[i] = (int16_t)(a[a.size() - 1 - (i ^ 1)] * (1.0 - (double)i / a.size())); hidden++; }
  q_.erase(next_++);
  if (skip) { P& b = q_[next_]; for (size_t i = 0; i < a.size(); i++) { double w = (double)(i / 2) / AFRAMES; a[i] = (int16_t)(a[i] * (1 - w) + b[i] * w); } q_.erase(next_++); }
  if (fade_) { for (size_t i = 0; i < a.size(); i++) a[i] = (int16_t)(a[i] * ((double)(i / 2) / AFRAMES)); fade_ = 0; }
  last_ = cur_ = a; return true;
}
void Jitter::read(int16_t* o, uint32_t n) {
  while (n) {
    if (pos_ >= AFRAMES) { if (!pull()) { memset(o, 0, n * 4); return; } pos_ = 0; }
    uint32_t k = std::min(n, AFRAMES - pos_); memcpy(o, &cur_[pos_ * 2], k * 4); o += k * 2; n -= k; pos_ += k;
  }
}

// ---------------------------------------------------------------- client
AudioRx::AudioRx(std::function<void(const Bytes&)> nack, bool play) : nack_(std::move(nack)) { if (play) th_ = std::thread([this] { loop(); }); }
AudioRx::~AudioRx() { stop_ = true; ev_.set(); if (th_.joinable()) th_.join(); }
void AudioRx::onPacket(const uint8_t* p, size_t n) {
  Rd r(p, n); uint32_t s = r.get<uint32_t>(), rate = r.get<uint32_t>();
  if (!r.ok || r.n != AFRAMES * 4 || rate < 8000 || rate > 48000) return;
  std::array<int16_t, AFRAMES * 2> d; memcpy(d.data(), r.p, r.n);
  { Lock l(m_); if (rate != rate_) j_.reset(); j_.put(s, d.data()); }
  rate_ = rate; lastRx_ = nowMs(); packets++; if (tap) tap(d.data(), AFRAMES);
}
void AudioRx::tick() {
  std::vector<uint32_t> v; { Lock l(m_); v = j_.missing(nowMs()); }
  if (v.empty()) return;
  Wr w; for (uint32_t s : v) w.put(s); nack_(w.b);
}
bool AudioRx::render() {
  std::wstring id; auto d = output(&id); if (!d) return false;
  uint32_t rate = rate_; ComPtr<IAudioClient> c; ComPtr<IAudioRenderClient> rc; UINT32 size = 0;
  WAVEFORMATEX f{WAVE_FORMAT_PCM, 2, rate, rate * 4, 4, 16, 0};
  HRESULT h = d->Activate(kClient, CLSCTX_ALL, nullptr, (void**)c.GetAddressOf());
  if (SUCCEEDED(h)) h = c->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK | 0x80000000 /*AUTOCONVERTPCM*/ | 0x08000000 /*SRC_DEFAULT_QUALITY*/, 200000, 0, &f, nullptr);
  if (SUCCEEDED(h)) h = c->SetEventHandle(ev_.h);
  if (SUCCEEDED(h)) h = c->GetBufferSize(&size);
  if (SUCCEEDED(h)) h = c->GetService(kRen, (void**)rc.GetAddressOf());
  if (SUCCEEDED(h)) h = c->Start();
  if (FAILED(h)) { logf("audio output %08lx", h); return false; }
  uint32_t chk = nowMs();
  while (!stop_ && rate_ == rate) {
    ev_.wait(100);
    uint32_t t = nowMs();
    if (t - lastRx_ > 5000) break;                    // nothing is playing over there: let the device sleep
    if (t - chk > 1000) { chk = t; std::wstring now; if (!output(&now) || now != id) return true; }
    UINT32 pad; if (FAILED(c->GetCurrentPadding(&pad))) return true;
    UINT32 want = std::min(size, std::max(rate / 50, 1u)), n = want > pad ? want - pad : 0; BYTE* p;     // keep about 20 ms queued
    if (!n) continue;
    if (FAILED(rc->GetBuffer(n, &p))) return true;
    { Lock l(m_); j_.read((int16_t*)p, n); }
    rc->ReleaseBuffer(n, 0);
  }
  c->Stop();
  return true;
}
void AudioRx::loop() {
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  DWORD ix = 0; HANDLE t = AvSetMmThreadCharacteristicsW(L"Pro Audio", &ix);
  while (!stop_) {
    if (!rate_ || nowMs() - lastRx_ > 1000) { Sleep(10); continue; }
    if (!render()) for (int i = 0; i < 20 && !stop_; i++) Sleep(50);
  }
  if (t) AvRevertMmThreadCharacteristics(t);
  CoUninitialize();
}
