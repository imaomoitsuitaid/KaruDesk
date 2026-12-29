#include "audio.h"
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <avrt.h>
#include <wrl/client.h>
#include <cmath>
using Microsoft::WRL::ComPtr;

static const GUID kEnum = {0xbcde0395, 0xe52f, 0x467c, {0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e}}, kIEnum = {0xa95664d2, 0x9614, 0x4f35, {0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6}},
  kClient = {0x1cb9ad4c, 0xdbfa, 0x4c32, {0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2}}, kCap = {0xc8adbd64, 0xe71e, 0x48a0, {0xa4, 0xde, 0x18, 0x5c, 0x39, 0x5c, 0xd3, 0x17}},
  kClient3 = {0x7ed4ee07, 0x8e67, 0x4cd4, {0x8c, 0x1a, 0x2b, 0x7a, 0x59, 0x87, 0xad, 0x42}},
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
    if (twice && seq_ > 2) { Bytes b; { Lock l(m_); auto it = sent_.find(seq_ - 2); if (it != sent_.end()) b = it->second; } if (!b.empty()) send_(b); }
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
  Event ev; bool evs = true;
  h = c->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 1000000, 0, f, nullptr);
  if (SUCCEEDED(h)) h = c->SetEventHandle(ev.h);
  if (FAILED(h)) {                                  // before Windows 10 1703: look every few milliseconds instead
    evs = false; c.Reset(); if (SUCCEEDED(h = d->Activate(kClient, CLSCTX_ALL, nullptr, (void**)c.GetAddressOf()))) h = c->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, 1000000, 0, f, nullptr);
  }
  CoTaskMemFree(f);
  if (SUCCEEDED(h)) h = c->GetService(kCap, (void**)cc.GetAddressOf());
  if (SUCCEEDED(h)) h = c->Start();
  if (FAILED(h) || !((fl && bits == 32) || (!fl && bits == 16))) { logf("audio capture %08lx (%u bit)", h, bits); return false; }
  uint32_t div = rate > 48000 ? (rate + 47999) / 48000 : 1;           // 96 and 192 kHz devices: average down
  logf("audio: %u Hz, %u ch", rate, ch);
  std::vector<int16_t> o; double sum[2] = {}; uint32_t k = 0, chk = nowMs();
  while (!stop_) {
    if (evs) ev.wait(20); else Sleep(4);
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
void Jitter::reset() { q_.clear(); asked_.clear(); lost_.clear(); late_.clear(); play_ = any_ = false; pos_ = AFRAMES; next_ = top_ = 0; fade_ = 0; trim_ = 0; gap_ = 0; }
void Jitter::put(uint32_t s, const int16_t* d, double t) {
  if (any_ && (s > top_ + 1000 || s + 2000 < top_)) reset();
  if (any_ && t - lastPut_ > 150) { late_.clear(); if (q_.empty()) { any_ = play_ = false; lost_.clear(); asked_.clear(); } }      // it was silent: the clock starts anew
  if (!any_) { any_ = true; next_ = top_ = s; late_.clear(); }
  if (q_.count(s)) return;                            // second copy
  bool played = s < next_; if (played && !lost_.erase(s)) return;
  lastPut_ = t; late_.push_back({t, t - s * ms_});
  if (played) { measure(t); return; }                 // too late, but it teaches how long to wait
  for (uint32_t m = top_ + 1; m < s; m++) lost_.insert(m);
  lost_.erase(s); asked_.erase(s); top_ = std::max(top_, s); memcpy(q_[s].data(), d, sizeof(P));
  while (lost_.size() > 300) lost_.erase(lost_.begin());
  while (q_.size() > 100) { q_.erase(q_.begin()); next_ = q_.begin()->first; }
  if (t - lastM_ > 50 || late_.size() < 40 || t - s * ms_ - base_ > hold_ - block_) measure(t);
}
void Jitter::measure(double t) {
  lastM_ = t; while (late_.size() > 1 && t - late_.front().first > 10000) late_.pop_front();
  if (late_.empty()) return;
  std::vector<double> v; v.reserve(late_.size()); for (auto& x : late_) v.push_back(x.second);
  std::sort(v.begin(), v.end()); base_ = v.front(); size_t n = v.size();
  double worst = v[n - 1 - std::min<size_t>(n / 900, 2)] - base_;       // all but a rare straggler
  double want = std::clamp(std::max(worst, n < 200 ? 10.0 : 0.0) + block_ + 2 + floor_, 10.0, 220.0);
  hold_ = want > hold_ ? want : n < 400 ? hold_ : std::max(want, hold_ - 0.1);      // up at once, down slowly, and not from a few packets after silence
}
std::vector<uint32_t> Jitter::missing(double t) {
  std::vector<uint32_t> r;
  if (any_) for (uint32_t s : lost_) { if (r.size() >= 40) break; if (s >= next_ && s + 3 < top_ && !asked_.count(s)) { asked_.insert(s); r.push_back(s); } }      // the second copy had its chance
  while (asked_.size() > 200) asked_.erase(asked_.begin());
  return r;
}
bool Jitter::pull(double t) {
  if (!play_) {
    if (!any_ || q_.empty()) return false;
    next_ = q_.begin()->first; if (t - base_ - next_ * ms_ < hold_) return false;
    play_ = true; fade_ = 1; gap_ = 0; trim_ = 0;
  }
  if (next_ > top_ && ++gap_ > 2) {                   // nothing more came: the sound ended, or the line stopped
    play_ = false; if (t - lastPut_ < 400) dry++; trim_ = 0; return false;
  }
  P a; auto it = q_.find(next_);
  if (it != q_.end()) { a = it->second; q_.erase(it); gap_ = 0; }
  else { a = last_; for (size_t i = 0; i < a.size(); i++) a[i] = (int16_t)(a[a.size() - 1 - (i ^ 1)] * (1.0 - (double)i / a.size())); hidden++; if (next_ > top_) lost_.insert(next_); fade_ = 1; last_ = cur_ = a; next_++; return true; }
  next_++;
  double over = t - base_ - next_ * ms_ - hold_;
  if (over > 12) {                                    // far behind: catch up in one step, blended
    uint32_t to = std::min(next_ + (uint32_t)(over / ms_) - 1, top_); while (to > next_ && !q_.count(to)) to--;
    if (q_.count(to)) { cuts++; P& b = q_[to]; for (size_t i = 0; i < a.size(); i++) { double w = (double)(i / 2) / AFRAMES; a[i] = (int16_t)(a[i] * (1 - w) + b[i] * w); } q_.erase(q_.begin(), q_.upper_bound(to)); next_ = to + 1; }
  }
  if (fade_) { for (size_t i = 0; i < 128 && i < a.size(); i++) a[i] = (int16_t)(a[i] * ((double)(i / 2) / 64)); fade_ = 0; }
  last_ = cur_ = a; return true;
}
void Jitter::read(int16_t* o, uint32_t n, double t) {
  if (play_) { delay_ = t - base_ - (next_ - (double)(AFRAMES - pos_) / AFRAMES) * ms_; double e = delay_ - hold_; trim_ = std::fabs(e) < 1 ? 0 : e < -6 ? -0.01 : std::clamp(e * 0.0004, -0.002, 0.002); }      // at most 3 cents, except for a second or two when the line gets worse
  while (n) {
    if (pos_ >= AFRAMES) { if (!pull(t)) { memset(o, 0, n * 4); return; } pos_ = 0; }
    uint32_t k = std::min(n, AFRAMES - pos_); memcpy(o, &cur_[pos_ * 2], k * 4); o += k * 2; n -= k; pos_ += k; t += k * ms_ / AFRAMES;
  }
}

// Changes the sample rate, continuously adjustable: 24-tap windowed sinc
class Resampler {
  static constexpr int TAPS = 24, PH = 256; std::vector<float> f_; std::vector<float> in_ = std::vector<float>(TAPS * 2); double at_ = 0;
public:
  explicit Resampler(double cut) : f_((PH + 1) * TAPS) {
    for (int p = 0; p <= PH; p++) { double sum = 0; for (int i = 0; i < TAPS; i++) { double x = i - TAPS / 2 + 1 - (double)p / PH, w = 0.5 + 0.5 * cos(3.14159265358979 * x / (TAPS / 2)), y = x == 0 ? cut : sin(3.14159265358979 * x * cut) / (3.14159265358979 * x); sum += f_[p * TAPS + i] = (float)(std::fabs(x) >= TAPS / 2 ? 0 : y * w); } for (int i = 0; i < TAPS; i++) f_[p * TAPS + i] /= (float)sum; }
  }
  template <class F> void run(float* o, uint32_t n, double step, F&& more) {      // step: input frames per output frame
    size_t need = (size_t)(at_ + step * n) + TAPS + 1, have = in_.size() / 2;
    if (need > have) { std::vector<int16_t> s((need - have) * 2); more(s.data(), (uint32_t)(need - have)); for (int16_t x : s) in_.push_back(x / 32768.f); }
    for (uint32_t k = 0; k < n; k++, at_ += step) {
      size_t i = (size_t)at_; double ph = (at_ - i) * PH; int p = (int)ph; float u = (float)(ph - p); const float *a = &f_[p * TAPS], *b = a + TAPS, *x = &in_[i * 2]; float l = 0, r = 0;
      for (int j = 0; j < TAPS; j++) { float c = a[j] + (b[j] - a[j]) * u; l += c * x[j * 2]; r += c * x[j * 2 + 1]; }
      *o++ = l; *o++ = r;
    }
    size_t used = (size_t)at_; in_.erase(in_.begin(), in_.begin() + used * 2); at_ -= used;
  }
};

// ---------------------------------------------------------------- client
AudioRx::AudioRx(std::function<void(const Bytes&)> nack, bool play, std::function<void(AudioRx&)> prepare) : nack_(std::move(nack)) { if (prepare) prepare(*this); if (play) th_ = std::thread([this] { loop(); }); }
AudioRx::~AudioRx() { stop_ = true; ev_.set(); if (th_.joinable()) th_.join(); }
void AudioRx::onPacket(const uint8_t* p, size_t n) {
  Rd r(p, n); uint32_t s = r.get<uint32_t>(), rate = r.get<uint32_t>();
  if (!r.ok || r.n != AFRAMES * 4 || rate < 8000 || rate > 48000) return;
  std::array<int16_t, AFRAMES * 2> d; memcpy(d.data(), r.p, r.n);
  { Lock l(m_); if (rate != rate_) { j_.reset(); j_.setRate(rate); } j_.put(s, d.data(), nowUs() / 1000); }
  rate_ = rate; lastRx_ = nowMs(); packets++; if (tap) tap(d.data(), AFRAMES);
}
void AudioRx::tick() {
  std::vector<uint32_t> v; { Lock l(m_); v = j_.missing(nowUs() / 1000); }
  if (v.empty()) return;
  Wr w; for (uint32_t s : v) w.put(s); nack_(w.b);
}
bool AudioRx::render() {
  std::wstring id; auto d = output(&id); if (!d) return false;
  uint32_t rate = 0; ComPtr<IAudioClient> c; ComPtr<IAudioRenderClient> rc; UINT32 size = 0, period = 0; WAVEFORMATEX* f = nullptr;
  HRESULT h = d->Activate(kClient3, CLSCTX_ALL, nullptr, (void**)c.GetAddressOf()); bool three = SUCCEEDED(h);      // Windows 10: the shortest period the driver allows
  if (!three) h = d->Activate(kClient, CLSCTX_ALL, nullptr, (void**)c.GetAddressOf());
  if (SUCCEEDED(h)) h = c->GetMixFormat(&f);
  if (FAILED(h)) { logf("audio output %08lx", h); return false; }
  uint32_t dr = f->nSamplesPerSec, ch = f->nChannels; bool fl = f->wBitsPerSample == 32 && (f->wFormatTag == WAVE_FORMAT_IEEE_FLOAT || (f->wFormatTag == WAVE_FORMAT_EXTENSIBLE && !memcmp(&((WAVEFORMATEXTENSIBLE*)f)->SubFormat, &kFloat, sizeof(GUID))));
  if (three && fl) {
    auto c3 = (IAudioClient3*)c.Get(); UINT32 def, unit, mn, mx;
    if (SUCCEEDED(h = c3->GetSharedModeEnginePeriod(f, &def, &unit, &mn, &mx))) { period = std::max(mn, unit ? (dr * 25 / 10000 + unit - 1) / unit * unit : mn); period = std::min(period, mx); h = c3->InitializeSharedAudioStream(AUDCLNT_STREAMFLAGS_EVENTCALLBACK, period, f, nullptr); }
    if (FAILED(h)) { period = 0; c.Reset(); h = d->Activate(kClient, CLSCTX_ALL, nullptr, (void**)c.GetAddressOf()); }
  }
  if (SUCCEEDED(h) && !period) {
    if (!fl) { CoTaskMemFree(f); f = (WAVEFORMATEX*)CoTaskMemAlloc(sizeof(WAVEFORMATEX)); *f = {WAVE_FORMAT_IEEE_FLOAT, 2, dr, dr * 8, 8, 32, 0}; ch = 2; }
    h = c->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK | (fl ? 0 : 0x80000000 | 0x08000000 /*AUTOCONVERTPCM, SRC_DEFAULT_QUALITY*/), 200000, 0, f, nullptr);
    REFERENCE_TIME a = 100000, b; if (SUCCEEDED(h)) c->GetDevicePeriod(&a, &b); period = (UINT32)(a * dr / 10000000);
  }
  CoTaskMemFree(f);
  if (SUCCEEDED(h)) h = c->SetEventHandle(ev_.h);
  if (SUCCEEDED(h)) h = c->GetBufferSize(&size);
  if (SUCCEEDED(h)) h = c->GetService(kRen, (void**)rc.GetAddressOf());
  if (SUCCEEDED(h)) h = c->Start();
  if (FAILED(h)) { logf("audio output %08lx", h); return false; }
  uint32_t spare = dr * 2 / 1000, chk = nowMs(), empty = 0; bool first = true; std::vector<float> buf; std::unique_ptr<Resampler> rs;
  logf("audio output: %u Hz, %.1f ms at a time", dr, period * 1000.0 / dr); { Lock l(m_); j_.setBlock(period * 1000.0 / dr); }
  // Stays open through silence: opening it takes a quarter of a second, which would delay and garble the next sound
  while (!stop_) {
    ev_.wait(100);
    uint32_t t = nowMs();
    if (rate_ != rate) { rate = rate_; rs = std::make_unique<Resampler>(std::min(1.0, (double)dr / rate) * 0.97); }
    if (t - chk > 1000) { chk = t; std::wstring now; if (!output(&now) || now != id) return true; }
    UINT32 pad; if (FAILED(c->GetCurrentPadding(&pad))) return true;
    if (!pad && !first && ++empty % 3 == 0) spare = std::min(spare + dr / 1000, dr / 50);       // this PC was late: queue a little more
    first = false;
    UINT32 want = std::min(size, period + spare), n = want > pad ? want - pad : 0; BYTE* p;
    if (!n) continue;
    if (FAILED(rc->GetBuffer(n, &p))) return true;
    buf.resize(n * 2); double tr; { Lock l(m_); tr = j_.trim(); }
    if (!rs) std::fill(buf.begin(), buf.end(), 0.f);
    else rs->run(buf.data(), n, (double)rate / dr * (1 + tr), [&](int16_t* o, uint32_t k) { Lock l(m_); j_.read(o, k, nowUs() / 1000); });
    if (heard) heard(buf.data(), n, dr, pad * 1000.0 / dr);
    auto o = (float*)p; memset(o, 0, (size_t)n * ch * 4);
    if (!silent) for (UINT32 i = 0; i < n; i++) { if (ch == 1) o[i] = (buf[i * 2] + buf[i * 2 + 1]) / 2; else { o[i * ch] = buf[i * 2]; o[i * ch + 1] = buf[i * 2 + 1]; } }
    rc->ReleaseBuffer(n, 0);
  }
  c->Stop();
  return true;
}
void AudioRx::loop() {
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  DWORD ix = 0; HANDLE t = AvSetMmThreadCharacteristicsW(L"Pro Audio", &ix);
  while (!stop_) {
    if (!render()) for (int i = 0; i < 20 && !stop_; i++) Sleep(50);
  }
  if (t) AvRevertMmThreadCharacteristics(t);
  CoUninitialize();
}

#ifdef KARU_TEST
// One very quiet 4 ms blip a second through the normal Windows mixer; tells when each would leave the speaker
void blips(int secs, std::function<void(double)> at, uint32_t firstMs) {
  CoInitializeEx(nullptr, COINIT_MULTITHREADED); auto d = output(nullptr); if (!d) return; ComPtr<IAudioClient> c; ComPtr<IAudioRenderClient> rc; Event ev; UINT32 size, pad; WAVEFORMATEX* f = nullptr;
  if (FAILED(d->Activate(kClient, CLSCTX_ALL, nullptr, (void**)c.GetAddressOf())) || FAILED(c->GetMixFormat(&f)) || f->wBitsPerSample != 32) return;
  uint32_t dr = f->nSamplesPerSec, ch = f->nChannels; if (FAILED(c->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 200000, 0, f, nullptr)) || FAILED(c->SetEventHandle(ev.h)) || FAILED(c->GetBufferSize(&size)) || FAILED(c->GetService(kRen, (void**)rc.GetAddressOf())) || FAILED(c->Start())) return;
  uint32_t f0 = dr * firstMs / 1000; uint64_t n = 0; while (n < (uint64_t)dr * secs) {
    ev.wait(100); if (FAILED(c->GetCurrentPadding(&pad))) return; UINT32 k = std::min(size, dr / 50); k = k > pad ? k - pad : 0; BYTE* p; if (!k || FAILED(rc->GetBuffer(k, &p))) continue; auto o = (float*)p; double t = nowUs() / 1000 + pad * 1000.0 / dr;
    for (UINT32 i = 0; i < k; i++, n++) { uint32_t w = n % dr; float x = w > f0 && w <= f0 + dr / 250 ? (float)(0.002 * sin(w * 6.2831853 * 1000 / dr)) : 0; if (w == f0 + 1) at(t + i * 1000.0 / dr); for (uint32_t q = 0; q < ch; q++) *o++ = x; }
    rc->ReleaseBuffer(k, 0);
  }
  c->Stop();
}
#endif
