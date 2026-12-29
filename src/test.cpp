// Tests. "unit" runs anywhere (Wine too); "host" / "client" run the real thing without installing a service.
#include "client.h"
#include "host.h"
#include <cstdio>
#include <cstdlib>
#include <psapi.h>
extern std::atomic<uint32_t> gTestLoss;
static int fails = 0;
#define CHECK(x) do { bool ok_ = (x); printf("%s %s\n", ok_ ? "ok  " : "FAIL", #x); fflush(stdout); if (!ok_) fails++; } while (0)
static bool waitFor(std::function<bool()> f, uint32_t ms) { uint32_t t = nowMs(); while (nowMs() - t < ms) { if (f()) return true; Sleep(5); } return f(); }

static void crypto() {
  std::string c = newCode(); Key a, b; CHECK(c.size() == 29); CHECK(codeToKey(c, a));
  std::string l = c; for (char& x : l) x = (char)tolower(x); l += "\r\n"; CHECK(codeToKey(l, b) && a == b);
  CHECK(!codeToKey(c.substr(1), b)); CHECK(!codeToKey(c + "A", b)); CHECK(!codeToKey("", b));
  CHECK(newCode() != newCode());
  Ecdh x, y; Key s1, s2; CHECK(x.agree(y.pub.data(), s1) && y.agree(x.pub.data(), s2) && s1 == s2);
  Bytes bad(64, 7); CHECK(!x.agree(bad.data(), s1));
  Gcm g; g.init(a); uint8_t n[12] = {1}; Bytes p(1000), e(1016), d(1000); randomBytes(p.data(), 1000);
  CHECK(g.seal(n, p.data(), 1000, e.data()) && g.open(n, e.data(), 1016, d.data()) && d == p);
  e[5] ^= 1; CHECK(!g.open(n, e.data(), 1016, d.data())); e[5] ^= 1; n[0] = 2; CHECK(!g.open(n, e.data(), 1016, d.data()));
  Bytes r; CHECK(unb64(b64(p), r) && r == p); CHECK(!unb64("a\"b", r));
  Hello h; h.nonce.assign(16, 1); h.pub.assign(64, 2); Session s; h.cands = s.gather(); Hello q; CHECK(q.parse(h.build()) && q.cands == h.cands); CHECK(!q.parse(h.build(), 2));
  bool survived = true; for (int i = 0; i < 20000; i++) { Bytes z = h.build(); z.resize(rand() % (z.size() + 1)); if (!z.empty()) z[rand() % z.size()] ^= (uint8_t)rand(); q.parse(z); } CHECK(survived);
}

static void codec() {
  printf("-- 300 pictures through the encoder and the decoder\n"); mfInit();
  Gpu g; if (!g.init(nullptr)) { CHECK(!"gpu"); return; }
  UINT W = 1280, H = 720; Encoder e; Decoder d; std::mutex m; std::deque<Bytes> q; int out = 0, in = 0; std::atomic<int> encoded{0}; Event ev;
  bool ok = e.open(g, W, H, 6000000, [&](Bytes&& b, bool, uint32_t) { { Lock l(m); q.push_back(std::move(b)); } encoded++; ev.set(); }); CHECK(ok); if (!ok) return;
  CHECK(d.open(g)); ComPtr<ID3D11Texture2D> t[6]; D3D11_TEXTURE2D_DESC td{W, H, 1, 1, DXGI_FORMAT_NV12, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_VIDEO_ENCODER, 0, 0};
  for (auto& x : t) if (FAILED(g.dev->CreateTexture2D(&td, nullptr, &x))) { td.BindFlags = D3D11_BIND_RENDER_TARGET; g.dev->CreateTexture2D(&td, nullptr, &x); }
  CHECK(t[5]); if (!t[5]) return;
  Bytes px(W * H * 3 / 2, 128); double t0 = nowUs(); uint32_t w = 0, h = 0; bool dec = true;
  auto pull = [&] { std::deque<Bytes> k; { Lock l(m); k.swap(q); } for (auto& b : k) dec &= d.decode(b.data(), b.size(), [&](ID3D11Texture2D*, UINT, UINT pw, UINT ph) { out++; w = pw; h = ph; }); };
  for (; in < 300; in++) {
    for (UINT y = 0; y < H; y++) memset(&px[y * W], 16 + (y + in * 3) % 200, W);
    g.ctx->UpdateSubresource(t[in % 6].Get(), 0, nullptr, px.data(), W, 0); if (!e.ready(1000) || !e.encode(t[in % 6].Get(), in == 0, nowMs())) break; pull();
  }
  waitFor([&] { pull(); return out >= in; }, 1500);
  printf("   %s, %d in, %d encoded, %d decoded %ux%u, %.1f ms each\n", e.hw ? "gpu" : "software", in, encoded.load(), out, w, h, (nowUs() - t0) / 1000 / std::max(1, in));
  CHECK(in == 300 && dec); CHECK(out >= 298 && w == W && h == H);
}

struct Pair {
  Session h, c; Key kh, kc;
  Pair(const Key& a, const Key& b) : kh(a), kc(b) {}
  void go() { Cands ch = h.gather(), cc = c.gather(); Ecdh eh, ec; Key s1, s2; eh.agree(ec.pub.data(), s1); ec.agree(eh.pub.data(), s2); h.start(kh, s1, ec.pub, eh.pub, cc, true); c.start(kc, s2, ec.pub, eh.pub, ch, false); }
};
static void session(uint32_t loss) {
  printf("-- session, loss %u/1000\n", loss); gTestLoss = loss;
  Key k = hmac("a", 1, "b", 1); Pair p(k, k);
  std::vector<Bytes> sent, got; std::mutex m;
  p.h.onMsg = [&](const Bytes& b) { Lock l(m); got.push_back(b); };
  std::unique_ptr<VideoTx> tx; std::atomic<bool> up{false};
  std::vector<Frame> vs, vr; std::mutex vm; std::atomic<int> keys{0};
  VideoRx rx([&](Pkt t, const void* d, size_t n) { if (t == KEYREQ) keys++; p.c.send(t, d, n); }, [&](Frame&& f) { Lock l(vm); vr.push_back(std::move(f)); });
  p.h.onUp = [&] { tx = std::make_unique<VideoTx>(p.h); up = true; };
  std::atomic<bool> wantKey{false};
  p.h.onPkt = [&](Pkt t, const uint8_t* d, size_t n) { if (t == NACK) tx->onNack(d, n); else if (t == KEYREQ) wantKey = true; else if (t == FEEDBACK) tx->onFeedback(d, n); };
  p.c.onPkt = [&](Pkt t, const uint8_t* d, size_t n) { if (t == VIDEO) rx.onVideo(d, n); };
  uint32_t fb = 0;
  p.c.onTick = [&] { rx.tick(p.c.rtt(), p.c.lastFrame); if (nowMs() - fb >= 100) { fb = nowMs(); uint32_t g, e; p.c.takeRxCounts(g, e); Wr w; w.put(g).put(e).put(rx.queueDelay()); p.c.send(FEEDBACK, w.b.data(), w.b.size()); } };
  p.go();
  CHECK(waitFor([&] { return p.c.connected() && p.h.connected() && up; }, 4000));
  if (!up) return;
  for (int i = 0; i < 300; i++) { Bytes b(1 + rand() % (i % 50 ? 40 : 20000)); randomBytes(b.data(), b.size()); sent.push_back(b); }
  std::thread ts([&] { for (auto& b : sent) { p.c.sendMsg(b); Sleep(2); } });
  uint32_t id = 0; double t0 = nowUs();
  for (int i = 0; i < 300; i++) {
    bool key = i == 0 || wantKey.exchange(false); Frame f; f.id = ++id; f.key = key; f.ts = nowMs(); uint32_t avg = tx->bitrate() / 480; f.d.resize(key ? avg * 8 : avg / 4 + rand() % avg);   // like an encoder that follows the rate
     randomBytes(f.d.data(), f.d.size());
    { Lock l(vm); vs.push_back(f); } tx->push(std::move(f)); while (nowUs() - t0 < (i + 1) * 16667.0) Sleep(1);
  }
  ts.join();
  waitFor([&] { Lock l(vm); return !vr.empty() && vr.back().id == id; }, 2000);
  waitFor([&] { Lock l(m); return got.size() == sent.size(); }, 3000);
  { Lock l(m); CHECK(got == sent); }
  Lock l(vm); bool good = true, order = true; uint32_t last = 0; int jumps = 0;
  for (auto& f : vr) { good &= f.d == vs[f.id - 1].d; order &= f.id == last + 1 || f.key; jumps += f.id != last + 1; last = f.id; }
  CHECK(good); CHECK(order); CHECK(!vr.empty() && last == id);
  printf("   %zu/%u frames shown, %d skips, %d key requests, rtt %u ms, rate %.1f Mbps\n", vr.size(), id, jumps, keys.load(), p.c.rtt(), tx->bitrate() / 1e6);
  CHECK(vr.size() > (loss > 50 ? 260 : 285));
  p.h.lastFrame = 0; gTestLoss = 0;
  p.c.stop(true); CHECK(waitFor([&] { return p.h.dead() && p.h.bye; }, 1000));
  p.h.stop(false);
}
static void strangers() {
  printf("-- wrong key, garbage, replay\n");
  { Pair p(hmac("a", 1, "b", 1), hmac("a", 1, "c", 1)); p.go(); Sleep(2500); CHECK(!p.c.connected() && !p.h.connected()); p.c.stop(false); p.h.stop(false); }
  // a man in the middle of the UDP path that repeats every packet three times and adds noise
  Key k = hmac("a", 1, "b", 1); Session h, c; Cands ch = h.gather(), cc = c.gather();
  sockaddr_in hp{}, cp{}; for (auto& a : ch) if (!a.v6()) hp = *(sockaddr_in*)&a.s; for (auto& a : cc) if (!a.v6()) cp = *(sockaddr_in*)&a.s;   // last v4 = loopback
  SOCKET r = socket(AF_INET, SOCK_DGRAM, 0), r2 = socket(AF_INET, SOCK_DGRAM, 0); sockaddr_in b{}; b.sin_family = AF_INET; b.sin_addr.s_addr = htonl(INADDR_LOOPBACK); bind(r, (sockaddr*)&b, sizeof b); bind(r2, (sockaddr*)&b, sizeof b);
  Addr a1, a2; a1.len = a2.len = sizeof b; getsockname(r, (sockaddr*)&a1.s, &a1.len); getsockname(r2, (sockaddr*)&a2.s, &a2.len);
  std::atomic<bool> stop{false}; std::atomic<int> relayed{0}; DWORD to = 50; int rb = 1 << 20; setsockopt(r, SOL_SOCKET, SO_RCVBUF, (char*)&rb, 4); setsockopt(r2, SOL_SOCKET, SO_RCVBUF, (char*)&rb, 4); setsockopt(r, SOL_SOCKET, SO_RCVTIMEO, (char*)&to, 4); setsockopt(r2, SOL_SOCKET, SO_RCVTIMEO, (char*)&to, 4);
  auto relay = [&](SOCKET in, SOCKET out, sockaddr_in dst) { char x[2048]; while (!stop) { int n = recv(in, x, sizeof x, 0); if (n <= 0) continue; if (in == r && n == 33) relayed++; for (int i = 0; i < 3; i++) sendto(out, x, n, 0, (sockaddr*)&dst, sizeof dst); x[rand() % n] ^= 0x55; sendto(out, x, n, 0, (sockaddr*)&dst, sizeof dst); sendto(out, x, rand() % n, 0, (sockaddr*)&dst, sizeof dst); } };
  std::thread t1(relay, r, r2, hp), t2(relay, r2, r, cp);     // client talks to r, host to r2
  std::atomic<int> n{0}; std::atomic<uint32_t> bad{0}; h.onPkt = [&](Pkt t, const uint8_t* d, size_t l) { if (t == MOVE) n++; else bad++; };
  Ecdh eh, ec; Key s1, s2; eh.agree(ec.pub.data(), s1); ec.agree(eh.pub.data(), s2); h.start(k, s1, ec.pub, eh.pub, {a2}, true); c.start(k, s2, ec.pub, eh.pub, {a1}, false);
  CHECK(waitFor([&] { return h.connected() && c.connected(); }, 4000));
  for (int i = 0; i < 500; i++) { Bytes d(8); c.send(MOVE, d.data(), 8); if (i % 10 == 0) Sleep(1); } Sleep(300);
  printf("   %d of 500 reached the relay, %d delivered\n", relayed.load(), n.load()); CHECK(n > 400 && n <= 500 && n >= relayed - 5 && bad == 0);     // never more than once each
  c.stop(false); h.stop(false); stop = true; t1.join(); t2.join(); closesocket(r); closesocket(r2);
}
static void signalTest(const std::string& url) {
  printf("-- rendezvous %s\n", url.c_str());
  Key k; codeToKey(newCode(), k); std::mutex m; std::vector<Bytes> h, c, x; Key k2; codeToKey(newCode(), k2);
  Signal sh(k, true, [&](const Bytes& b) { Lock l(m); h.push_back(b); }, {url}), sc(k, false, [&](const Bytes& b) { Lock l(m); c.push_back(b); }, {url}), so(k2, true, [&](const Bytes& b) { Lock l(m); x.push_back(b); }, {url});
  CHECK(waitFor([&] { return sh.connected() && sc.connected() && so.connected(); }, 12000));
  Bytes a(400), b(300); randomBytes(a.data(), 400); randomBytes(b.data(), 300); uint32_t t = nowMs(); sc.publish(a);
  CHECK(waitFor([&] { Lock l(m); return h.size() == 1; }, 5000)); printf("   %u ms\n", nowMs() - t); sh.publish(b); CHECK(waitFor([&] { Lock l(m); return c.size() == 1; }, 5000));
  Lock l(m); CHECK(h.size() == 1 && h[0] == a && c.size() == 1 && c[0] == b && x.empty());
}
static double cpuMs() { FILETIME a, b, k, u; GetProcessTimes(GetCurrentProcess(), &a, &b, &k, &u); auto f = [](FILETIME t) { return ((uint64_t)t.dwHighDateTime << 32 | t.dwLowDateTime) / 1e4; }; return f(k) + f(u); }

int wmain(int n, wchar_t** a) {
  WSADATA w; WSAStartup(MAKEWORD(2, 2), &w); SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2); srand(GetTickCount());
  std::string cmd = n > 1 ? narrow(a[1]) : ""; std::vector<std::string> br; auto arg = [&](int i) { return i < n ? narrow(a[i]) : std::string(); };
  if (cmd == "unit") {   // unit [crypto|0|30|80|strangers]: parts can run side by side
    std::string p = arg(2); bool all = p.empty();
    if (all || p == "crypto") crypto();
    for (int l : {0, 30, 80}) if (all || p == std::to_string(l)) session(l);
    if (all || p == "strangers") strangers(); }
  else if (cmd == "codec") codec();
  else if (cmd == "signal") for (int i = 2; i < n; i++) signalTest(arg(i));
  else if (cmd == "host" || cmd == "client") {            // host|client CODE SECONDS [broker...]
    Key k; if (!codeToKey(arg(2), k)) return 2; int secs = atoi(arg(3).c_str()); for (int i = 4; i < n; i++) br.push_back(arg(i));
    if (cmd == "host") {
      HANDLE stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
      std::thread t([&] { double c = cpuMs(); for (int i = 0; i < secs; i++) { Sleep(1000); if (i % 5 == 4) { double x = cpuMs(); PROCESS_MEMORY_COUNTERS m; GetProcessMemoryInfo(GetCurrentProcess(), &m, sizeof m); logf("host cpu %.1f%% of one core, %.1f MB", (x - c) / 50, m.WorkingSetSize / 1048576.0); c = x; } } SetEvent(stop); });
      runHost(k, stop, br, true); t.join();
    } else {
      Client c(k, br); std::mutex m; std::vector<uint32_t> lat; std::atomic<int> msgs{0};
      c.onState = [](const std::wstring& s) { logf("state: %s", s.empty() ? "connected" : narrow(s).c_str()); };
      c.onMsg = [&](const Bytes& b) { msgs++; if (b[0] == M_VIDEOINFO || b[0] == M_STATUS) logf("msg %d (%zu bytes)", b[0], b.size()); };
      c.onPicture = [&](Gpu&, ID3D11Texture2D*, UINT, UINT w, UINT h, uint32_t cap) { static bool f = false; if (!f) { f = true; logf("first picture %ux%u", w, h); } if (cap) { Lock l(m); lat.push_back(nowMs() - cap); } };
      c.setView(1920, 1080); c.start();
      for (int i = 0; i < secs; i++) {
        double p = cpuMs(); Sleep(1000); Stats s = c.takeStats(); Lock l(m); std::sort(lat.begin(), lat.end());
        logf("%u fps, %.2f Mbps, rtt %u ms, lost %u, decode %.1f ms, capture-to-decoded median %d / p95 %d ms, cpu %.1f%%", s.frames, s.bytes * 8 / 1e6, s.rtt, s.lost, s.frames ? s.decodeMs / s.frames : 0, lat.empty() ? -1 : (int)lat[lat.size() / 2], lat.empty() ? -1 : (int)lat[lat.size() * 95 / 100], (cpuMs() - p) / 10); lat.clear();
      }
      c.stop();
    }
  } else if (cmd == "motion") {          // something that moves, for measuring: scrolling text
    WNDCLASSW k{}; k.lpfnWndProc = DefWindowProcW; k.hInstance = GetModuleHandleW(nullptr); k.lpszClassName = L"KaruMotion"; RegisterClassW(&k);
    HWND h = CreateWindowExW(WS_EX_TOPMOST | WS_EX_NOACTIVATE, k.lpszClassName, L"", WS_POPUP | WS_VISIBLE, 100, 100, 1000, 700, nullptr, nullptr, k.hInstance, nullptr);
    ShowWindow(h, SW_SHOWNOACTIVATE); HDC dc = GetDC(h); HDC m = CreateCompatibleDC(dc); SelectObject(m, CreateCompatibleBitmap(dc, 1000, 700)); int secs = atoi(arg(2).c_str());
    for (uint32_t t = nowMs(), f = 0; nowMs() - t < (uint32_t)secs * 1000; f++) {
      MSG g; while (PeekMessageW(&g, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&g);
      RECT r{0, 0, 1000, 700}; FillRect(m, &r, (HBRUSH)GetStockObject(WHITE_BRUSH));
      for (int i = 0; i < 36; i++) { char b[128]; int l = snprintf(b, 128, "line %u  the quick brown fox jumps over the lazy dog 0123456789 %08x", f / 5 + i, (f / 5 + i) * 2654435761u); TextOutA(m, 10, i * 20 - (int)(f % 5) * 4, b, l); }
      BitBlt(dc, 0, 0, 1000, 700, m, 0, 0, SRCCOPY); GdiFlush(); Sleep(15);
    }
  } else { printf("unit | signal URL... | host CODE SECS [URL...] | client CODE SECS [URL...] | code\n"); if (cmd == "code") printf("%s\n", newCode().c_str()); }
  printf(fails ? "FAILED %d\n" : "PASSED\n", fails); return fails ? 1 : 0;
}
