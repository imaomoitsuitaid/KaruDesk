#include "host.h"
#include "audio.h"
#include "media.h"
#include "signal.h"
#include "update.h"
#include "video.h"
#include "handshake.h"

// ---------------------------------------------------------------- input desktop (normal, lock screen, UAC)
// The secure desktop is a different desktop object; each thread that captures or injects has to follow it.
class DesktopFollower {
  HDESK cur_ = nullptr; std::wstring name_; uint32_t last_ = 0;
public:
  ~DesktopFollower() { if (cur_) CloseDesktop(cur_); }
  bool follow(bool force = false) {     // true when it changed
    uint32_t t = nowMs();
    if (!force && t - last_ < 200) return false;
    last_ = t;
    HDESK d = OpenInputDesktop(0, FALSE, GENERIC_ALL);
    if (!d) return false;
    wchar_t n[128] = L""; DWORD l; GetUserObjectInformationW(d, UOI_NAME, n, sizeof n, &l);
    if (name_ == n || !SetThreadDesktop(d)) { CloseDesktop(d); return false; }
    if (cur_) CloseDesktop(cur_);
    bool changed = !name_.empty();
    cur_ = d; name_ = n;
    return changed;
  }
};

struct MonitorRect { std::atomic<int> x{0}, y{0}, w{0}, h{0}; };

class Injector {      // net thread only
  DesktopFollower desk_; std::set<uint32_t> keys_; std::set<int> btn_;
  MonitorRect& m_;
  bool send(INPUT* i, int n) { desk_.follow(); if (SendInput(n, i, sizeof(INPUT)) == (UINT)n) return true; desk_.follow(true); return SendInput(n, i, sizeof(INPUT)) == (UINT)n; }
public:
  explicit Injector(MonitorRect& m) : m_(m) {}
  ~Injector() { release(); }
  static LONG norm(int v, int o, int s) { return s > 1 ? (LONG)(((int64_t)(v - o) * 65535 + (s - 1) / 2) / (s - 1)) : 0; }
  void moveTo(int px, int py, DWORD extra = 0) {
    INPUT i{}; i.type = INPUT_MOUSE;
    i.mi.dx = norm(px, GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_CXVIRTUALSCREEN));
    i.mi.dy = norm(py, GetSystemMetrics(SM_YVIRTUALSCREEN), GetSystemMetrics(SM_CYVIRTUALSCREEN));
    i.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK | extra;
    send(&i, 1);
  }
  void move(uint16_t x, uint16_t y) { if (m_.w) moveTo(m_.x + (int)((int64_t)x * (m_.w - 1) / 65535), m_.y + (int)((int64_t)y * (m_.h - 1) / 65535)); }
  void rel(int dx, int dy) { desk_.follow(); POINT p; if (GetCursorPos(&p)) moveTo(p.x + dx, p.y + dy); }
  void button(int b, bool down) {
    static const DWORD D[] = {MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_RIGHTDOWN, MOUSEEVENTF_MIDDLEDOWN, MOUSEEVENTF_XDOWN, MOUSEEVENTF_XDOWN};
    if (b < 0 || b > 4) return;
    INPUT i{}; i.type = INPUT_MOUSE; i.mi.dwFlags = down ? D[b] : D[b] << 1; i.mi.mouseData = b == 3 ? XBUTTON1 : b == 4 ? XBUTTON2 : 0;
    // the user may have swapped buttons on this PC; the message carries the logical one
    if (b < 2 && GetSystemMetrics(SM_SWAPBUTTON)) i.mi.dwFlags = down ? D[1 - b] : D[1 - b] << 1;
    if (down) btn_.insert(b); else btn_.erase(b);
    send(&i, 1);
  }
  void wheel(int dx, int dy) {
    INPUT i{}; i.type = INPUT_MOUSE;
    if (dy) { i.mi.dwFlags = MOUSEEVENTF_WHEEL; i.mi.mouseData = (DWORD)dy; send(&i, 1); }
    if (dx) { i.mi.dwFlags = MOUSEEVENTF_HWHEEL; i.mi.mouseData = (DWORD)dx; send(&i, 1); }
  }
  void key(uint16_t scan, uint8_t fl) {      // fl: 1 up, 2 extended, 4 scan is a virtual key
    INPUT i{}; i.type = INPUT_KEYBOARD; i.ki.wScan = scan;
    i.ki.dwFlags = KEYEVENTF_SCANCODE | (fl & 1 ? KEYEVENTF_KEYUP : 0) | (fl & 2 ? KEYEVENTF_EXTENDEDKEY : 0);
    if (fl & 4) { i.ki.wVk = scan; i.ki.wScan = 0; i.ki.dwFlags = fl & 1 ? KEYEVENTF_KEYUP : 0; }
    uint32_t k = scan | (uint32_t)(fl & 6) << 16;
    if (fl & 1) keys_.erase(k); else keys_.insert(k);
    send(&i, 1);
  }
  void release() {
    auto k = keys_; for (uint32_t x : k) key((uint16_t)x, 1 | (uint8_t)(x >> 16));
    auto b = btn_; for (int x : b) button(x, false);
  }
};

// ---------------------------------------------------------------- one connected viewer
static HANDLE gAskUpdate;      // tells the service that a newer viewer exists
static std::mutex gClipM; static std::wstring gClip; static HWND gHostWnd;       // clipboard text shared with the UI thread
enum { WM_APP_SETCLIP = WM_APP + 1, WM_APP_BAR };

class HostSession {
public:
  Session net;
  bool replaced = false;
  Bytes nonce, answer;
  ~HostSession() { stop_ = true; if (cap_.joinable()) cap_.join(); { Lock l(auM_); audio_.reset(); } net.stop(true, replaced ? 1 : 0); tx_.reset(); inj_.reset(); }
  void setup() {
    net.onUp = [this] {
      logf("connected from %s", net.peerStr().c_str());
      inj_ = std::make_unique<Injector>(mon_); tx_ = std::make_unique<VideoTx>(net); live = true;
      cap_ = std::thread([this] { capture(); });
    };
    net.onPkt = [this](Pkt t, const uint8_t* p, size_t n) {
      Rd r(p, n);
      if (t == NACK) tx_->onNack(p, n);
      else if (t == KEYREQ) wantKey_ = true;
      else if (t == ANACK) { Lock l(auM_); if (audio_) audio_->onNack(p, n); }
      else if (t == FEEDBACK) tx_->onFeedback(p, n);
      else if (t == MOVE) {
        uint32_t s = r.get<uint32_t>(); uint16_t x = r.get<uint16_t>(), y = r.get<uint16_t>();
        if (r.ok && s > moveSeq_) { moveSeq_ = s; inj_->move(x, y); }
      }
    };
    net.onMsg = [this](const Bytes& m) {
      Rd r(m); uint8_t t = r.get<uint8_t>();
      if (t == M_KEY) { uint16_t s = r.get<uint16_t>(); uint8_t f = r.get<uint8_t>(); if (r.ok) inj_->key(s, f); }
      else if (t == M_BUTTON) {
        uint8_t b = r.get<uint8_t>(), d = r.get<uint8_t>(), at = r.get<uint8_t>(); uint32_t s = r.get<uint32_t>(); uint16_t x = r.get<uint16_t>(), y = r.get<uint16_t>();
        if (!r.ok) return;
        if (at) { moveSeq_ = std::max(moveSeq_, s); inj_->move(x, y); }
        inj_->button(b, d);
      }
      else if (t == M_WHEEL) { int dx = r.get<int16_t>(), dy = r.get<int16_t>(); if (r.ok) inj_->wheel(dx, dy); }
      else if (t == M_MREL) { int dx = r.get<int16_t>(), dy = r.get<int16_t>(); if (r.ok) inj_->rel(dx, dy); }
      else if (t == M_MONITOR) monReq_ = r.get<uint8_t>();
      else if (t == M_VIEW) { UINT w = r.get<uint16_t>(), h = r.get<uint16_t>(); if (r.ok && w >= 320 && h >= 200) view_ = w << 16 | h; }
      else if (t == M_AUDIO) {
        bool on = r.get<uint8_t>(), two = r.n && r.get<uint8_t>() == 1; Lock l(auM_);
        if (!on) audio_.reset(); else if (!audio_) audio_ = std::make_unique<AudioTx>([this](const Bytes& b) { net.send(AUDIO, b.data(), b.size()); });
        if (audio_) audio_->twice = two;
      }
      else if (t == M_VERSION) { if (gAskUpdate && newer(std::string((const char*)r.p, r.n), KARU_VER)) SetEvent(gAskUpdate); }
      else if (t == M_RELEASE) inj_->release();
      else if (t == M_CLIP && r.n % 2 == 0) {
        { Lock l(gClipM); gClip.assign((const wchar_t*)r.p, r.n / 2); }
        if (gHostWnd) PostMessageW(gHostWnd, WM_APP_SETCLIP, 0, 0);
      }
    };
  }
  std::atomic<bool> live{false};
private:
  void status(uint8_t c) { if (c != status_) { status_ = c; net.sendMsg({M_STATUS, c}); } }
  void capture();
  void cursor();
  std::mutex auM_; std::unique_ptr<AudioTx> audio_;
  std::unique_ptr<VideoTx> tx_; std::unique_ptr<Injector> inj_;
  MonitorRect mon_; std::thread cap_; std::atomic<bool> stop_{false}, wantKey_{true};
  std::atomic<int> monReq_{-1}; std::atomic<uint32_t> view_{0};
  uint32_t moveSeq_ = 0; uint8_t status_ = 0;
  HCURSOR lastCur_ = (HCURSOR)-1; bool lastVis_ = true;
};

void HostSession::cursor() {
  CURSORINFO ci{sizeof ci};
  if (!GetCursorInfo(&ci)) return;
  bool vis = (ci.flags & CURSOR_SHOWING) && ci.hCursor;
  if (vis == lastVis_ && (ci.hCursor == lastCur_ || !vis)) return;
  if (!vis) { lastVis_ = false; net.sendMsg({M_CURSOR, 0}); return; }
  ICONINFO ii;
  if (!GetIconInfo(ci.hCursor, &ii)) return;        // being replaced; try again next round
  lastVis_ = true; lastCur_ = ci.hCursor;
  BITMAP bm{}; GetObjectW(ii.hbmMask, sizeof bm, &bm);
  int w = bm.bmWidth, h = ii.hbmColor ? bm.bmHeight : bm.bmHeight / 2;
  if (w > 0 && h > 0 && w <= 256 && h <= 256) {
    HDC dc = GetDC(nullptr);
    BITMAPINFO bi{}; bi.bmiHeader = {sizeof(BITMAPINFOHEADER), w, -(LONG)bm.bmHeight, 1, 32, BI_RGB, 0, 0, 0, 0, 0};
    std::vector<uint32_t> mask(w * bm.bmHeight), col(w * h);
    GetDIBits(dc, ii.hbmMask, 0, bm.bmHeight, mask.data(), &bi, DIB_RGB_COLORS);
    if (ii.hbmColor) { bi.bmiHeader.biHeight = -h; GetDIBits(dc, ii.hbmColor, 0, h, col.data(), &bi, DIB_RGB_COLORS); }
    else for (int i = 0; i < w * h; i++) col[i] = mask[w * h + i] & 0xFFFFFF;
    ReleaseDC(nullptr, dc);
    Wr o; o.put<uint8_t>(M_CURSOR).put<uint8_t>(1).put((uint16_t)w).put((uint16_t)h).put((uint16_t)ii.xHotspot).put((uint16_t)ii.yHotspot).put((uint8_t)(ii.hbmColor ? 1 : 0));
    Bytes bits((w * h + 7) / 8); for (int i = 0; i < w * h; i++) if (mask[i] & 0xFFFFFF) bits[i / 8] |= 1 << (i % 8);
    o.raw(bits.data(), bits.size());
    if (ii.hbmColor) o.raw(col.data(), col.size() * 4);
    else { Bytes x((w * h + 7) / 8); for (int i = 0; i < w * h; i++) if (col[i]) x[i / 8] |= 1 << (i % 8); o.raw(x.data(), x.size()); }
    net.sendMsg(o.b);
  }
  DeleteObject(ii.hbmMask); if (ii.hbmColor) DeleteObject(ii.hbmColor);
}

// Plain GDI + CPU, for when the graphics driver gives no picture (driver gone or broken, no monitor attached)
struct GdiGrab {
  std::vector<RECT> mons; RECT r{}; int w = 0, h = 0; HDC dc = nullptr; HBITMAP bm = nullptr; uint8_t* px = nullptr; Bytes yuv, last;
  ~GdiGrab() { close(); }
  void close() { if (dc) DeleteDC(dc); if (bm) DeleteObject(bm); dc = nullptr; bm = nullptr; px = nullptr; last.clear(); }
  bool open(int mon, uint32_t view) {
    close(); mons.clear();
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR, HDC, LPRECT q, LPARAM l) -> BOOL { ((std::vector<RECT>*)l)->push_back(*q); return TRUE; }, (LPARAM)&mons);
    if (mons.empty()) mons.push_back({GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN), GetSystemMetrics(SM_XVIRTUALSCREEN) + GetSystemMetrics(SM_CXVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN) + GetSystemMetrics(SM_CYVIRTUALSCREEN)});
    r = mons[mon >= 0 && mon < (int)mons.size() ? mon : 0]; int rw = r.right - r.left, rh = r.bottom - r.top; if (rw < 16 || rh < 16) return false;
    double s = std::min(1.0, 1920.0 / rw); if (view) s = std::min({s, (double)(view >> 16) / rw, (double)(view & 0xFFFF) / rh});
    w = std::max(128, (int)(rw * s + 0.5) & ~1); h = std::max(128, (int)(rh * s + 0.5) & ~1);
    BITMAPINFO bi{}; bi.bmiHeader = {sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB, 0, 0, 0, 0, 0};
    dc = CreateCompatibleDC(nullptr); bm = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, (void**)&px, nullptr, 0); if (!dc || !bm) { close(); return false; }
    SelectObject(dc, bm); SetStretchBltMode(dc, HALFTONE); SetBrushOrgEx(dc, 0, 0, nullptr); yuv.assign(w * h * 3 / 2, 0); return true;
  }
  bool grab(bool& fresh) {
    HDC s = GetDC(nullptr); if (!s) return false; int rw = r.right - r.left, rh = r.bottom - r.top;
    bool ok = rw == w && rh == h ? BitBlt(dc, 0, 0, w, h, s, r.left, r.top, SRCCOPY | CAPTUREBLT) : StretchBlt(dc, 0, 0, w, h, s, r.left, r.top, rw, rh, SRCCOPY | CAPTUREBLT);
    ReleaseDC(nullptr, s); if (!ok) return false;
    GdiFlush(); uint8_t *y = yuv.data(), *c = y + w * h;          // BT.709, limited range
    for (int j = 0; j < h; j++) { const uint8_t* p = px + (size_t)j * w * 4; for (int i = 0; i < w; i++, p += 4) *y++ = (uint8_t)(16 + ((47 * p[2] + 157 * p[1] + 16 * p[0] + 128) >> 8)); }
    for (int j = 0; j < h; j += 2) { const uint8_t *p = px + (size_t)j * w * 4, *q = p + w * 4;
      for (int i = 0; i < w; i += 2, p += 8, q += 8) { int B = p[0] + p[4] + q[0] + q[4], G = p[1] + p[5] + q[1] + q[5], R = p[2] + p[6] + q[2] + q[6];
        *c++ = (uint8_t)(128 + ((-26 * R - 86 * G + 112 * B + 512) >> 10)); *c++ = (uint8_t)(128 + ((112 * R - 102 * G - 10 * B + 512) >> 10)); } }
    fresh = yuv != last; if (fresh) last = yuv; return true;
  }
};

void HostSession::capture() {
  FastTimers fast; mfInit();
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
  DesktopFollower desk; desk.follow(true);
  Gpu gpu; Encoder enc; Blitter blit;
  ComPtr<IDXGIOutputDuplication> dup; ComPtr<ID3D11Texture2D> cur; std::vector<ComPtr<ID3D11Texture2D>> nv; size_t nvI = 0;
  UINT w = 0, h = 0, ew = 0, eh = 0; int monitor = 0; uint32_t usedView = 0, frameId = 0; auto rot = D3D11_VIDEO_PROCESSOR_ROTATION_IDENTITY;
  bool have = false, held = false; int refine = 0, encFails = 0; double lastEnc = 0; uint32_t capTs = 0, lastWake = 0;

  GdiGrab gdi; Encoder genc; bool gdiOn = false; uint32_t gdiView = 0, failSince = 0, lastDx = 0, dxRetry = 10000; int gdiMon = 0;
  auto send = [this, &frameId](Bytes&& d, bool key, uint32_t ts) {
    Frame f; f.id = ++frameId; f.key = key; f.ts = ts; f.d.resize(4 + d.size());
    memcpy(f.d.data(), &ts, 4); memcpy(f.d.data() + 4, d.data(), d.size());
    tx_->push(std::move(f)); };
  auto gdiOpen = [&]() -> bool {
    gdiView = view_; gdiMon = monitor; refine = 0;
    if (!gdi.open(monitor, gdiView) || !genc.openCpu(gdi.w, gdi.h, std::min<uint32_t>(tx_->bitrate(), 8000000), send)) { gdi.close(); genc.close(); return false; }
    mon_.x = gdi.r.left; mon_.y = gdi.r.top; mon_.w = gdi.r.right - gdi.r.left; mon_.h = gdi.r.bottom - gdi.r.top;
    logf("plain capture: %dx%d", gdi.w, gdi.h);
    Wr v; v.put<uint8_t>(M_VIDEOINFO).put((uint16_t)gdi.w).put((uint16_t)gdi.h).put((uint8_t)gdi.mons.size()).put((uint8_t)monitor).put<uint8_t>(0); net.sendMsg(v.b);
    wantKey_ = true; status(0); return true;
  };
  auto drop = [&] { if (held) { dup->ReleaseFrame(); held = false; } dup.Reset(); };
  auto open = [&]() -> bool {
    drop(); have = false;
    ComPtr<IDXGIFactory1> f; if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f)))) return false;
    std::vector<std::pair<ComPtr<IDXGIAdapter1>, ComPtr<IDXGIOutput>>> outs;
    ComPtr<IDXGIAdapter1> a;
    for (UINT i = 0; f->EnumAdapters1(i, &a) == S_OK; i++) {
      ComPtr<IDXGIOutput> o;
      for (UINT j = 0; a->EnumOutputs(j, &o) == S_OK; j++) { DXGI_OUTPUT_DESC d; if (SUCCEEDED(o->GetDesc(&d)) && d.AttachedToDesktop) outs.push_back({a, o}); }
    }
    if (outs.empty()) { if (!gdiOn) status(1); return false; }
    if (monitor < 0 || monitor >= (int)outs.size()) monitor = 0;
    auto& [ad, op] = outs[monitor];
    DXGI_ADAPTER_DESC1 ad1; ad->GetDesc1(&ad1);
    if (!gpu.dev || memcmp(&gpu.luid, &ad1.AdapterLuid, sizeof(LUID)) || gpu.dev->GetDeviceRemovedReason() != S_OK) {
      enc.close(); nv.clear(); cur.Reset(); blit = Blitter(); gpu = Gpu(); ew = 0;
      if (!gpu.init(ad.Get())) return false;
    }
    ComPtr<IDXGIOutput1> o1; HRESULT r = op.As(&o1);
    if (SUCCEEDED(r)) r = o1->DuplicateOutput(gpu.dev.Get(), &dup);
    if (FAILED(r)) { static uint32_t lg = 0; if (nowMs() - lg > 5000) { lg = nowMs(); logf("duplicate output %08lx", r); } dup.Reset(); return false; }
    DXGI_OUTPUT_DESC od; op->GetDesc(&od);
    DXGI_OUTDUPL_DESC dd; dup->GetDesc(&dd);
    rot = dd.Rotation == DXGI_MODE_ROTATION_ROTATE90 ? D3D11_VIDEO_PROCESSOR_ROTATION_90 : dd.Rotation == DXGI_MODE_ROTATION_ROTATE180 ? D3D11_VIDEO_PROCESSOR_ROTATION_180
        : dd.Rotation == DXGI_MODE_ROTATION_ROTATE270 ? D3D11_VIDEO_PROCESSOR_ROTATION_270 : D3D11_VIDEO_PROCESSOR_ROTATION_IDENTITY;
    w = dd.ModeDesc.Width; h = dd.ModeDesc.Height;
    int lw = od.DesktopCoordinates.right - od.DesktopCoordinates.left, lh = od.DesktopCoordinates.bottom - od.DesktopCoordinates.top;
    mon_.x = od.DesktopCoordinates.left; mon_.y = od.DesktopCoordinates.top; mon_.w = lw; mon_.h = lh;
    // never send more pixels than the viewer's screen can show
    usedView = view_; UINT vw = usedView >> 16, vh = usedView & 0xFFFF; double s = 1;
    if (vw && vh) s = std::min({1.0, (double)vw / lw, (double)vh / lh});
    s = std::min({s, 4096.0 / lw, 4096.0 / lh});
    UINT nw = std::max(128u, (UINT)(lw * s + 0.5) & ~1u), nh = std::max(128u, (UINT)(lh * s + 0.5) & ~1u);
    if (nw != ew || nh != eh || nv.empty()) {
      ew = nw; eh = nh; nv.assign(6, nullptr); enc.close();
      D3D11_TEXTURE2D_DESC d{ew, eh, 1, 1, DXGI_FORMAT_NV12, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_VIDEO_ENCODER, 0, 0};
      for (auto& t : nv) if (FAILED(gpu.dev->CreateTexture2D(&d, nullptr, &t))) { d.BindFlags = D3D11_BIND_RENDER_TARGET; if (FAILED(r = gpu.dev->CreateTexture2D(&d, nullptr, &t))) { logf("nv12 texture %08lx", r); nv.clear(); return false; } }
      if (!enc.open(gpu, ew, eh, tx_->bitrate(), send)) { if (!gdiOn) status(2); nv.clear(); return false; }
      logf("capture monitor %d: %ux%u -> %ux%u, %s", monitor, w, h, ew, eh, narrow(enc.name).c_str());
    }
    D3D11_TEXTURE2D_DESC cd{}; if (cur) cur->GetDesc(&cd);
    if (cd.Width != w || cd.Height != h) {
      cur.Reset(); D3D11_TEXTURE2D_DESC d{w, h, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
      if (FAILED(gpu.dev->CreateTexture2D(&d, nullptr, &cur))) return false;
    }
    Wr v; v.put<uint8_t>(M_VIDEOINFO).put((uint16_t)ew).put((uint16_t)eh).put((uint8_t)outs.size()).put((uint8_t)monitor).put((uint8_t)enc.hw);
    net.sendMsg(v.b);
    wantKey_ = true; status(0);
    return true;
  };

  while (!stop_ && !net.dead()) {
    int mr = monReq_.exchange(-1); if (mr >= 0) { monitor = mr; drop(); }
    if (desk.follow()) { logf("desktop switched"); drop(); lastCur_ = (HCURSOR)-1; }
    if (view_ != usedView) drop();
    if (!dup) {
      if (!gdiOn && nowMs() - lastWake > 3000) {    // a sleeping screen gives no picture
        lastWake = nowMs(); SetThreadExecutionState(ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED);
        INPUT i[2]{}; i[0].type = i[1].type = INPUT_MOUSE; i[0].mi.dx = 1; i[1].mi.dx = -1; i[0].mi.dwFlags = i[1].mi.dwFlags = MOUSEEVENTF_MOVE; SendInput(2, i, sizeof(INPUT));
      }
      if (!gdiOn || nowMs() - lastDx > dxRetry) {
        lastDx = nowMs();
        if (!open()) { drop(); if (!failSince) failSince = nowMs() | 1; if (!gdiOn && (int32_t)(nowMs() - failSince) > 2500) { gdiOn = gdiOpen(); if (!gdiOn) failSince = nowMs() | 1; } }
        else { if (gdiOn) { gdiOn = false; genc.close(); gdi.close(); failSince = 0; } if (!failSince) failSince = nowMs() | 1; }      // cleared by the first picture
      }
      if (!dup) {
        if (!gdiOn) { Sleep(150); continue; }
        if (gdiView != view_ || gdiMon != monitor) { gdiOn = gdiOpen(); continue; }
        cursor(); bool fresh = false; double t = nowUs();
        if (t - lastEnc < 66000 || tx_->backlog() > std::max<size_t>(tx_->bitrate() / 8 / 10, 20000)) { Sleep(5); continue; }
        lastEnc = t; if (!gdi.grab(fresh)) { gdiOn = gdiOpen(); if (!gdiOn) Sleep(150); continue; }
        if (fresh) refine = 6; else if (!wantKey_ && refine <= 0) continue;
        if (!fresh) refine--;
        genc.setBitrate(std::min<uint32_t>(tx_->bitrate(), 8000000)); bool key = wantKey_.exchange(false);
        if (!genc.encodeCpu(gdi.yuv.data(), key, nowMs())) gdiOn = gdiOpen();
        continue;
      }
    }
    if (failSince && (int32_t)(nowMs() - failSince) > 2500) {      // it opened, but no picture comes out of it
      drop(); lastDx = nowMs(); dxRetry = 600000; gdiOn = gdiOpen(); failSince = nowMs() | 1; if (!gdiOn) { dxRetry = 10000; Sleep(150); } continue;
    }
    cursor();
    double t = nowUs();
    // Frame gate: 60 fps, and never pile up behind the network. The duplication merges what we skip.
    bool gate = t - lastEnc >= 15000 && tx_->backlog() < std::max<size_t>(tx_->bitrate() / 8 / 30, 12000);
    if (!gate) { if (failSince) failSince = nowMs() | 1; Sleep(1); continue; }
    DXGI_OUTDUPL_FRAME_INFO fi{}; ComPtr<IDXGIResource> res;
    bool idle = !(have && (refine > 0 || wantKey_));
    HRESULT r = dup->AcquireNextFrame(idle ? 16 : 1, &fi, &res);
    bool fresh = false;
    if (SUCCEEDED(r)) {
      held = true;
      if (fi.LastPresentTime.QuadPart || !have) {
        ComPtr<ID3D11Texture2D> tx; if (SUCCEEDED(res.As(&tx))) { gpu.ctx->CopyResource(cur.Get(), tx.Get()); have = fresh = true; capTs = nowMs(); }
      }
      dup->ReleaseFrame(); held = false;
    } else if (r != DXGI_ERROR_WAIT_TIMEOUT) { drop(); continue; }
    if (!have) continue;
    if (fresh) refine = 12;                          // once the picture stops, a few more passes sharpen it, then silence
    else if (!(wantKey_ || (refine > 0 && t - lastEnc > 40000))) continue;
    if (!enc.ready(100)) { if (++encFails > 20) { encFails = 0; ew = 0; drop(); } continue; }
    auto& dst = nv[nvI++ % nv.size()];
    if (!blit.blit(gpu, cur.Get(), 0, w, h, dst.Get(), ew, eh, RECT{0, 0, (LONG)ew, (LONG)eh}, true, rot)) { drop(); Sleep(200); continue; }
    enc.setBitrate(tx_->bitrate());
    bool key = wantKey_.exchange(false);
    if (!fresh) { refine--; capTs = nowMs(); }
    if (!enc.encode(dst.Get(), key, capTs)) { logf("encoder restart"); ew = 0; drop(); Sleep(100); continue; }
    lastEnc = t; encFails = 0; failSince = 0; dxRetry = 10000;
  }
  enc.close(); genc.close();
  drop();
  logf("capture ended, %u frames", frameId);
}

// ---------------------------------------------------------------- UI thread: "being controlled" bar and clipboard
static std::mutex gCurM; static std::shared_ptr<HostSession> gCur;     // the viewer in control
static std::wstring gClipSeen;

bool clipGet(HWND h, std::wstring& s) {
  if (!IsClipboardFormatAvailable(CF_UNICODETEXT)) return false;
  for (int i = 0; i < 5; i++) { if (OpenClipboard(h)) break; if (i == 4) return false; Sleep(10); }
  bool ok = false;
  if (HANDLE d = GetClipboardData(CF_UNICODETEXT)) if (auto p = (const wchar_t*)GlobalLock(d)) { size_t n = GlobalSize(d) / 2; s.assign(p, wcsnlen(p, n)); GlobalUnlock(d); ok = s.size() < 500000; }
  CloseClipboard();
  return ok;
}
void clipSet(HWND h, const std::wstring& s) {
  for (int i = 0; i < 5; i++) { if (OpenClipboard(h)) break; if (i == 4) return; Sleep(10); }
  EmptyClipboard();
  if (HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, (s.size() + 1) * 2)) { memcpy(GlobalLock(g), s.c_str(), (s.size() + 1) * 2); GlobalUnlock(g); if (!SetClipboardData(CF_UNICODETEXT, g)) GlobalFree(g); }
  CloseClipboard();
}
Bytes clipMsg(const std::wstring& s) { Wr w; w.put<uint8_t>(M_CLIP).raw(s.data(), s.size() * 2); return w.b; }

static LRESULT CALLBACK barProc(HWND h, UINT m, WPARAM w, LPARAM l) {
  if (m == WM_PAINT) {
    PAINTSTRUCT p; HDC dc = BeginPaint(h, &p); RECT r; GetClientRect(h, &r);
    HBRUSH b = CreateSolidBrush(RGB(32, 32, 36)); FillRect(dc, &r, b); DeleteObject(b);
    static HFONT f = CreateFontW(-14, 0, 0, 0, 500, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Yu Gothic UI");
    SelectObject(dc, f); SetBkMode(dc, TRANSPARENT); SetTextColor(dc, RGB(255, 255, 255));
    DrawTextW(dc, L"遠隔操作中", -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    EndPaint(h, &p); return 0;
  }
  if (m == WM_CLIPBOARDUPDATE) {
    std::shared_ptr<HostSession> c; { Lock k(gCurM); c = gCur; }
    std::wstring s; if (c && c->live && clipGet(h, s) && s != gClipSeen) { gClipSeen = s; c->net.sendMsg(clipMsg(s)); }
    return 0;
  }
  if (m == WM_APP_SETCLIP) { std::wstring s; { Lock k(gClipM); s = gClip; } gClipSeen = s; clipSet(h, s); return 0; }
  if (m == WM_APP_BAR) {
    if (w) { int x = GetSystemMetrics(SM_CXSCREEN); SetWindowPos(h, HWND_TOPMOST, x - 290, 0, 120, 26, SWP_NOACTIVATE | SWP_SHOWWINDOW); }
    else ShowWindow(h, SW_HIDE);
    return 0;
  }
  if (m == WM_CLOSE) { DestroyWindow(h); return 0; }
  if (m == WM_DESTROY) { PostQuitMessage(0); return 0; }
  return DefWindowProcW(h, m, w, l);
}
static void uiThread(Event* ready) {
  WNDCLASSW c{}; c.lpfnWndProc = barProc; c.hInstance = GetModuleHandleW(nullptr); c.lpszClassName = L"KaruDeskBar"; c.hCursor = LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW);
  RegisterClassW(&c);
  gHostWnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT /* clicks fall through: the viewer cannot see this bar */, c.lpszClassName, L"KaruDesk", WS_POPUP, 0, 0, 120, 26, nullptr, nullptr, c.hInstance, nullptr);
  if (gHostWnd) { SetLayeredWindowAttributes(gHostWnd, 0, 210, LWA_ALPHA); SetWindowDisplayAffinity(gHostWnd, 0x11 /*WDA_EXCLUDEFROMCAPTURE*/); AddClipboardFormatListener(gHostWnd); }
  ready->set();
  MSG m; while (GetMessageW(&m, nullptr, 0, 0) > 0) DispatchMessageW(&m);
  gHostWnd = nullptr;
}

// ---------------------------------------------------------------- accepting viewers
void runHost(const Key& psk, HANDLE stopEv, std::vector<std::string> brokers, bool ui, HANDLE busyEv, HANDLE askUpdate, HANDLE beat) {
  gAskUpdate = askUpdate;
  std::thread uit; if (ui) { Event e; uit = std::thread(uiThread, &e); e.wait(5000); }
  std::mutex m; std::vector<std::shared_ptr<HostSession>> pend; std::deque<std::pair<Bytes, Bytes>> done;
  uint32_t lastHello = 0; int building = 0; std::set<Bytes> inWork;
  std::unique_ptr<Signal> sig;
  Event wake;
  std::atomic<uint32_t> echo{nowMs()}; uint32_t buildSince = 0, upLast = nowMs(), asked = nowMs(); int missed = 0;
  auto hello = [&](const Bytes& b) {
    if (b.size() == 5 && !memcmp(b.data(), "probe", 5)) { echo = nowMs(); return; }
    auto h = std::make_shared<Hello>();
    if (!h->parse(b)) return;
    { Lock l(m);
      for (auto& d : done) if (d.first == h->nonce) { if (!d.second.empty()) sig->publish(d.second); return; }      // a repeat: same answer
      if (inWork.count(h->nonce) || building >= 3 || pend.size() >= 4 || (lastHello && nowMs() - lastHello < 200)) return;
      lastHello = nowMs(); if (!building++) buildSince = nowMs(); inWork.insert(h->nonce); }
    std::thread([&, h] {
      auto s = std::make_shared<HostSession>(); s->nonce = h->nonce; s->setup();
      Cands mine = s->net.gather();
      Ecdh ec; Key sh; bool ok = ec.agree(h->pub.data(), sh);
      Bytes ans;
      if (ok) { Answer a; a.nonce = h->nonce; a.pub = ec.pub; a.cands = mine; ans = a.build(); s->net.start(psk, sh, h->pub, ec.pub, h->cands, true); }
      Lock l(m);
      building--; inWork.erase(h->nonce);
      if (!ok) return;
      done.push_back({h->nonce, ans}); if (done.size() > 32) done.pop_front();
      pend.push_back(s); sig->publish(ans);
      wake.set();
    }).detach();
  };
  { Lock l(m); sig = std::make_unique<Signal>(psk, true, hello, brokers); }
  logf("host ready");
  bool bar = false;
  for (;;) {
    HANDLE hs[2] = {stopEv, wake.h};
    bool busy; { Lock l(m); busy = !pend.empty(); } { Lock l(gCurM); busy |= !!gCur; }
    if (WaitForMultipleObjects(2, hs, FALSE, busy ? 50 : 5000) == WAIT_OBJECT_0) break;
    // Is this PC still reachable? If something is stuck, end here: the service starts a fresh copy at once.
    if (beat) {
      SetEvent(beat); uint32_t t = nowMs(); const char* why = nullptr;
      { Lock l(m); if (building && t - buildSince > 90000) why = "a call got stuck"; }
      if (sig->connected()) upLast = t; else if (t - upLast > 600000) why = "no relay for ten minutes";
      if (t - asked > 900000) { if (missed && (int32_t)(echo - (asked - 1000)) > 0) missed = 0; asked = t; if (sig->probe()) missed++; if (missed > 3) why = "own notes do not come back"; }
      if (why && !busy) { logf("starting afresh: %s", why); break; }
    }
    std::vector<std::shared_ptr<HostSession>> trash;
    { Lock l(m);
      for (size_t i = 0; i < pend.size();) {
        if (pend[i]->net.dead()) { trash.push_back(pend[i]); pend.erase(pend.begin() + i); logf("a viewer called but no direct path was found"); }
        else if (pend[i]->live) { Lock k(gCurM); if (gCur) { gCur->replaced = true; trash.push_back(gCur); } gCur = pend[i]; pend.erase(pend.begin() + i); }
        else i++;
      } }
    bool on;
    { Lock k(gCurM); if (gCur && gCur->net.dead()) { trash.push_back(gCur); gCur.reset(); logf("viewer left"); } on = !!gCur; }
    if (on != bar) {
      bar = on; if (busyEv) { if (on) SetEvent(busyEv); else ResetEvent(busyEv); }
      if (gHostWnd) PostMessageW(gHostWnd, WM_APP_BAR, on, 0);
      SetThreadExecutionState(ES_CONTINUOUS | (on ? ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED : 0));
    }
    trash.clear();
  }
  sig.reset();
  while (true) { { Lock l(m); if (!building) break; } Sleep(20); }
  pend.clear(); { std::shared_ptr<HostSession> c; { Lock k(gCurM); c.swap(gCur); } }
  if (gHostWnd) PostMessageW(gHostWnd, WM_CLOSE, 0, 0);
  if (uit.joinable()) uit.join();
}
