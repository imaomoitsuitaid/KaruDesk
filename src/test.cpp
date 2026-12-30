// Tests. "unit" runs anywhere (Wine too); "host" / "client" run the real thing without installing a service.
#include "client.h"
#include "pair.h"
#include "pake.h"
#include "update.h"
#include <cmath>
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

static Key hk(const char* s) { Key k; for (int i = 0; i < 32; i++) { char b[3] = {s[i * 2], s[i * 2 + 1], 0}; k[i] = (uint8_t)strtoul(b, nullptr, 16); } return k; }
static std::string hx(const void* p, size_t n) { std::string s; for (size_t i = 0; i < n; i++) { char b[3]; snprintf(b, 3, "%02x", ((const uint8_t*)p)[i]); s += b; } return s; }
static void update() {
  printf("-- update rules\n");
  CHECK(newer("1.1.0", "1.0.9") && newer("1.10.0", "1.9.9") && newer("2.0.0", "1.99.99") && !newer("1.1.0", "1.1.0") && !newer("1.0.9", "1.1.0") && !newer("1.2", "1.1.0") && !newer("1.2.0-x", "1.1.0") && !newer("", "1.0.0"));
  std::string d(64, 'a'), j = "{\"tag_name\":\"v1.2.3\",\"name\":\"KaruDesk.exe\",\"assets\":[{\"name\":\"other\",\"digest\":\"sha256:" + std::string(64, 'b') + "\"},{\"name\": \"KaruDesk.exe\",\"size\":1,\"digest\": \"sha256:" + d + "\"}]}"; Release r;
  CHECK(parseRelease(j, r) && r.version == "1.2.3" && r.sha256 == d);
  CHECK(!parseRelease("{\"message\":\"Not Found\"}", r) && !parseRelease("", r) && !parseRelease(j.substr(0, j.size() - 12), r)); std::string k = j; k.replace(k.find("v1.2.3"), 6, "v1/../"); CHECK(!parseRelease(k, r)); k = j; k.replace(k.rfind("sha256"), 6, "md5___"); CHECK(!parseRelease(k, r));
}
static void pake() {
  printf("-- short-number pairing: RFC 9382 vector\n");
  Key w = hk("2ee57912099d31560b3a44b1184b9b4866e904c49d12ac5042c97dca461b1a5f");
  Spake2 a(true, "server", "client", w, hk("43dd0fd7215bdcb482879fca3220c6a968e66d70b1356cac18bb26c84a78d729")), b(false, "server", "client", w, hk("dcb60106f276b02606d8ef0a328c02e4b629f84f89786af5befb0bc75b6e66be"));
  CHECK(hx(a.msg.data(), 65) == "04a56fa807caaa53a4d28dbb9853b9815c61a411118a6fe516a8798434751470f9010153ac33d0d5f2047ffdb1a3e42c9b4e6be662766e1eeb4116988ede5f912c");
  CHECK(hx(b.msg.data(), 65) == "0406557e482bd03097ad0cbaa5df82115460d951e3451962f1eaf4367a420676d09857ccbc522686c83d1852abfa8ed6e4a1155cf8f1543ceca528afb591a1e0b7");
  CHECK(a.finish(b.msg) && b.finish(a.msg));
  CHECK(hx(a.confirmMine.data(), 32) == "58ad4aa88e0b60d5061eb6b5dd93e80d9c4f00d127c65b3b35b1b5281fee38f0" && hx(b.confirmMine.data(), 32) == "d3e2e547f1ae04f2dbdbf0fc4b79f8ecff2dff314b5d32fe9fcef2fb26dc459b");
  CHECK(a.secret == b.secret && sameKey(a.confirmPeer, b.confirmMine));
  double t = nowUs(); Spake2 c(true, "12345678"), d(false, "12345678"), e(false, "12345679"); CHECK(c.finish(d.msg) && d.finish(c.msg) && c.secret == d.secret && sameKey(c.confirmPeer, d.confirmMine)); printf("   %.0f ms\n", (nowUs() - t) / 1000);
  CHECK(e.finish(c.msg) && !sameKey(e.confirmPeer, c.confirmMine) && e.secret != c.secret);
  Bytes bad = d.msg; bad[40] ^= 1; CHECK(!c.finish(bad)); bad.assign(65, 0); CHECK(!c.finish(bad)); bad.resize(3); CHECK(!c.finish(bad));
}
static void pairing(const std::string& url) {
  printf("-- pairing through %s\n", url.c_str());
  std::mutex m; std::string shown; std::vector<std::string> all; std::atomic<int> paired{0}; std::string code = newCode(), got; std::atomic<bool> no{false};
  PairHost h(code, [&](const std::string& d, bool ok) { Lock l(m); if (ok) paired++; else { shown = d; all.push_back(d); } }, {url});
  waitFor([&] { Lock l(m); return !shown.empty(); }, 5000); Sleep(800); std::string d; { Lock l(m); d = shown; }
  std::string wrong = d; wrong[7] = wrong[7] == '9' ? '0' : wrong[7] + 1;
  CHECK(pairClient(wrong, got, no, {url}, 12000) == PairResult::wrong && got.empty());
  CHECK(pairClient(d, got, no, {url}, 12000) == PairResult::ok && got == code && paired == 1);
  CHECK(pairClient(d, got, no, {url}, 4000) == PairResult::notFound);                 // used up
  CHECK(waitFor([&] { Lock l(m); return all.size() == 2; }, 12000)); Sleep(800); { Lock l(m); d = shown; } wrong = d; wrong[7] = wrong[7] == '9' ? '0' : wrong[7] + 1; got.clear();
  int w = 0; for (int i = 0; i < 3; i++) w += pairClient(wrong, got, no, {url}, 8000) == PairResult::wrong;
  CHECK(w == 3); CHECK(pairClient(d, got, no, {url}, 3000) == PairResult::notFound && got.empty());      // three wrong guesses kill the number
  CHECK(waitFor([&] { Lock l(m); return all.size() == 3; }, 12000));
}
static void jitter() {
  printf("-- sound: jitter buffer\n");
  // a ramp-free sine sent as 5 ms packets that arrive late, shuffled, or not at all; read in 10 ms bites
  for (int loss : {0, 5}) for (int drift : {0, 300, -300}) for (int wob : {4, 25}) {
    Jitter j; j.setBlock(10); std::multimap<double, uint32_t> net; auto sample = [](uint64_t i) { return (int16_t)(8000 * sin(i * 0.0576)); }; int lost = 0;
    for (uint32_t s = 1; s <= 6000; s++) { double t = s * 5.0 * (1 - drift * 1e-6) + 20 + (s & 1) * 5 + rand() % (wob + 1); auto go = [&](double at) { if (rand() % 100 < loss) return false; net.emplace(at, s); return true; }; bool a = go(t), b = go(t + 10 + rand() % 3); if (!a) lost++; (void)b; }      // two copies, in pairs as the capture delivers them
    std::vector<int16_t> o(960); double held = 0, acc = 0; int cnt = 0; int jumps = 0, zero = 0, total = 0; int prev = 0; bool started = false;
    for (double t = 0; t < 30000; t += 10) {
      while (!net.empty() && net.begin()->first <= t) { uint32_t s = net.begin()->second; int16_t d[480]; for (int i = 0; i < 240; i++) d[i * 2] = d[i * 2 + 1] = sample((uint64_t)s * 240 + i); j.put(s, d, net.begin()->first); net.erase(net.begin()); }
      acc += 480 * (1 + j.trim()); int n = (int)acc; acc -= n; j.read(o.data(), n, t); if (t > 10000) { held += j.delay(); cnt++; }
      for (int i = 0; i < n; i++) { int x = o[i * 2]; started |= x != 0; if (started) { total++; zero += x == 0 && prev == 0; jumps += abs(x - prev) > 1500; } prev = x; }
    }
    printf("   loss %d%%, drift %d ppm, wobble %d ms: %d lost, %u hidden, ran dry %u, %d clicks, %.2f%% gaps, delay %.0f ms\n", loss, drift, wob, lost, j.hidden, j.dry, jumps, 100.0 * zero / total, held / cnt);
    CHECK(held / cnt < wob + 32);
    CHECK(total > 29 * 48000 && zero < total / 200 && j.dry < 4 && jumps <= (int)(j.hidden * 2 + j.dry * 2));
  }
}
// Sound, ten seconds of silence, sound again: the first moments have to come out at the right pitch and in one piece
static void onset() {
  printf("-- sound: first moments after silence\n");
  struct C { const char* what; int open, burst; };       // ms until the player runs; the first packets arrive together after so long
  for (C c : {C{"player running", 0, 0}, C{"first packets bunched", 0, 80}, C{"player opens late", 250, 0}}) {
    Jitter j; j.setBlock(10); uint32_t s = 0; double t = 0, acc = 0; std::multimap<double, uint32_t> net;
    for (int i = 0; i < 1000; i++) net.emplace(i * 5.0 + 20 + (i & 1) * 5 + rand() % 5, ++s);
    double again = 15000; for (int i = 0; i < 400; i++) net.emplace(std::max(again + i * 5.0 + 20 + (i & 1) * 5 + rand() % 5, again + 20 + c.burst), ++s);
    std::vector<int16_t> o(1100), all; double t0 = 0; uint32_t c0 = 0;
    for (; t < 17500; t += 10) {
      while (!net.empty() && net.begin()->first <= t) { uint32_t q = net.begin()->second; int16_t d[480]; for (int i = 0; i < 240; i++) d[i * 2] = d[i * 2 + 1] = (int16_t)(8000 * sin((q * 240.0 + i) * 0.0576)); j.put(q, d, net.begin()->first); net.erase(net.begin()); }
      if (t > 10000 && t < again + 20 + c.open) continue;       // the player is shut
      acc += 480 * (1 + j.trim()); int n = (int)acc; acc -= n; j.read(o.data(), n, t); if (t >= again) for (int i = 0; i < n; i++) { if (!t0 && o[i * 2]) { t0 = t + i / 48.0; c0 = j.cuts; } all.push_back(o[i * 2]); }
    }
    size_t b = 0; while (b < all.size() && !all[b]) b++;
    int bad = 0, zero = 0; double lead = t0 - again - 20; uint32_t cuts = j.cuts - c0; for (size_t i = b + 200; i < b + 48000 && i + 2 < all.size(); i++) { double e = all[i + 1] * 2 * cos(0.0576) - all[i] - all[i + 2]; bad += std::fabs(e) > 60; zero += !all[i] && !all[i + 1]; }      // a clean sine obeys this
    printf("   %s: starts after %.0f ms, cut %u times, %.1f ms damaged, %d empty\n", c.what, lead, cuts, bad / 48.0, zero); CHECK(cuts < 2 && bad < 48 * 6 && zero < 10);
  }
}
static void tone(int secs) {          // almost inaudible (-66 dB): exercises playback
  AudioRx rx([](const Bytes&) {}); uint32_t s = 0; double t0 = nowUs();
  while (nowUs() - t0 < secs * 1e6) { while (s * 5000.0 < nowUs() - t0) { Wr w; w.put(++s).put<uint32_t>(48000); for (uint32_t i = 0; i < AFRAMES; i++) { int16_t x = (int16_t)(16 * sin((s * 240.0 + i) * 6.2831853 * 1000 / 48000)); w.put(x).put(x); } rx.onPacket(w.b.data(), w.b.size()); } Sleep(2); }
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
  p.c.stop(true, 1); CHECK(waitFor([&] { return p.h.dead() && p.h.bye; }, 1000));
  p.h.stop(false);
}
static void waits() {                 // how long short waits really take, without and with FastTimers
  auto run = [](double* o) { std::vector<double> x; for (int i = 0; i < 100; i++) { double t = nowUs(); Sleep(1); x.push_back((nowUs() - t) / 1000); } std::sort(x.begin(), x.end()); o[0] = x[50]; o[1] = x[95]; };
  // the host's frame gate: a picture every 16.7 ms, taken only when at least 15 ms have passed since the last one
  auto gate = [](double* o) { double t0 = nowUs(), last = 0; int64_t seen = -1; std::vector<double> g; while (nowUs() - t0 < 3e6) { double t = nowUs(); if (t - last < 15000) { Sleep(1); continue; } int64_t f = (int64_t)((t - t0) / 16667); if (f == seen) { double nx = t0 + (f + 1) * 16667.0; while (nowUs() < nx) YieldProcessor(); f++; } if (last) g.push_back((nowUs() - last) / 1000); seen = f; last = nowUs(); } std::sort(g.begin(), g.end()); o[0] = g.size() / 3.0; o[1] = g[g.size() * 95 / 100]; };
  double a[4], b[4]; run(a); gate(a + 2); { FastTimers f; run(b); gate(b + 2); }
  printf("-- short waits\n   Sleep(1): %.1f ms (p95 %.1f), with FastTimers %.1f (p95 %.1f)\n   pictures taken: %.0f a second, longest gap (p95) %.1f ms; with FastTimers %.0f, %.1f ms\n", a[0], a[1], b[0], b[1], a[2], a[3], b[2], b[3]);
  CHECK(b[0] < 4 && b[2] > 50);
}
static void governor() {              // the host's own rate control, steered from this side, for each limit
  printf("-- picture limit\n");
  for (uint32_t cap : {0u, 5000000u, 2500000u}) {
    Key k = hmac("a", 1, "b", 1); Pair p(k, k); std::unique_ptr<VideoTx> tx; std::atomic<bool> up{false}; std::atomic<uint32_t> bytes{0}; Governor g;
    p.h.onUp = [&] { tx = std::make_unique<VideoTx>(p.h); up = true; }; p.h.onPkt = [&](Pkt t, const uint8_t* d, size_t n) { if (t == FEEDBACK) tx->onFeedback(d, n); };
    p.c.onPkt = [&](Pkt t, const uint8_t*, size_t n) { if (t == VIDEO) { g.bytes += (uint32_t)n; bytes += (uint32_t)n; } }; uint32_t fb = 0;
    p.c.onTick = [&] { if (nowMs() - fb >= 100) { fb = nowMs(); uint32_t a, e; p.c.takeRxCounts(a, e); Wr w; w.put(a).put(e).put(g.report(cap, fb, 0)); p.c.send(FEEDBACK, w.b.data(), w.b.size()); } };
    p.go(); CHECK(waitFor([&] { return p.c.connected() && p.h.connected() && up; }, 4000)); if (!up) return;
    double t0 = nowUs(), mark = 0; uint32_t b0 = 0; for (int i = 0; i < 480; i++) { if (i == 180) { b0 = bytes; mark = nowUs(); } Frame f; f.id = i + 1; f.key = !i; f.ts = nowMs(); f.d.resize(tx->bitrate() / 480); tx->push(std::move(f)); while (nowUs() - t0 < (i + 1) * 16667.0) Sleep(1); }
    double mbps = (bytes - b0) * 8.0 / (nowUs() - mark); printf("   limit %.1f: %.2f Mbps\n", cap / 1e6, mbps); if (cap) CHECK(mbps < cap / 1e6 * 1.1 && mbps > cap / 1e6 * 0.4); else CHECK(mbps > 9);
    p.c.stop(true, 1); p.h.stop(false);
  }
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
    if (all || p == "crypto") { crypto(); pake(); update(); }
    for (int l : {0, 30, 80}) if (all || p == std::to_string(l)) session(l);
    if (all || p == "waits") waits();
    if (all || p == "governor") governor();
    if (all || p == "strangers") strangers();
    if (all || p == "jitter") { jitter(); onset(); } }
  else if (cmd == "view") { Key k; if (!codeToKey(arg(2), k)) return 2; for (int i = 3; i < n; i++) br.push_back(arg(i)); return runViewer(GetModuleHandleW(nullptr), k, br); }
  else if (cmd == "onset") {         // the first sound after eight seconds of silence, five times
    Key k = hmac("lag", 3, newCode().data(), 25); HANDLE stop = CreateEventW(nullptr, TRUE, FALSE, nullptr); std::thread h([&] { runHost(k, stop, br, false); });
    std::mutex m; std::vector<double> in; double hush = 0; Client c(k, br); c.setView(640, 360);
    c.onHeard = [&](const float* d, uint32_t n, uint32_t rate, double q) { double t = nowUs() / 1000 + q; Lock l(m); for (uint32_t i = 0; i < n; i++) if (std::fabs(d[i * 2]) > 0.0008f) { double x = t + i * 1000.0 / rate; if (x - hush > 200) in.push_back(x); hush = x; } };
    c.start(); for (int i = 0; i < 300 && !c.up(); i++) Sleep(100); CHECK(c.up()); Sleep(1000);
    for (int r = 0; r < 6; r++) { std::vector<double> out; { Lock l(m); in.clear(); } blips(3, [&](double t) { Lock l(m); out.push_back(t); }, 60); Sleep(600);
      { Lock l(m); printf("%s", r ? "after silence:" : "very first:   "); for (double a : out) { double g = -1; for (double b : in) if (b > a - 5 && b - a < 900) { g = b - a; break; } printf(" %.0f", g); } printf(" ms\n"); } fflush(stdout); Sleep(8000); }
    c.stop(); SetEvent(stop); h.join();
  }
  else if (cmd == "lag") {           // sound delay inside one PC: from one program's speaker output to ours
    Key k = hmac("lag", 3, newCode().data(), 25); HANDLE stop = CreateEventW(nullptr, TRUE, FALSE, nullptr); std::thread h([&] { runHost(k, stop, br, false); });
    std::mutex m; std::vector<double> out, in; double hush = 0; Client c(k, br); c.setView(640, 360);
    c.onHeard = [&](const float* d, uint32_t n, uint32_t rate, double q) { double t = nowUs() / 1000 + q; Lock l(m); for (uint32_t i = 0; i < n; i++) if (std::fabs(d[i * 2]) > 0.0008f) { double x = t + i * 1000.0 / rate; if (x - hush > 200) in.push_back(x); hush = x; } };
    c.start(); for (int i = 0; i < 300 && !c.up(); i++) Sleep(100); CHECK(c.up()); Sleep(1000);
    blips(atoi(arg(2).c_str()), [&](double t) { Lock l(m); out.push_back(t); }); Sleep(500); c.stop(); SetEvent(stop); h.join();
    std::vector<double> lag; for (double a : out) for (double b : in) if (b > a && b - a < 400) { lag.push_back(b - a); break; }
    std::sort(lag.begin(), lag.end()); CHECK(lag.size() > 3); if (lag.size() > 3) printf("sound lag: %zu blips, median %.0f ms, %.0f to %.0f\n", lag.size(), lag[lag.size() / 2], lag[lag.size() / 10], lag[lag.size() * 9 / 10]);
  }
  else if (cmd == "latest") { Release r; CHECK(latestRelease(r)); wchar_t t[MAX_PATH]; GetTempPathW(MAX_PATH, t); std::wstring f = std::wstring(t) + L"karu-latest.exe"; CHECK(downloadRelease(r, f)); printf("   v%s\n", r.version.c_str()); r.sha256[0] = r.sha256[0] == '0' ? '1' : '0'; CHECK(!downloadRelease(r, f)); DeleteFileW(f.c_str()); }
  else if (cmd == "pair") pairing(arg(2));
  else if (cmd == "codec") codec();
  else if (cmd == "tone") tone(atoi(arg(2).c_str()));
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
      c.onPicture = [&](Gpu&, ID3D11Texture2D*, UINT, UINT w, UINT h, uint32_t cap) { static bool f = false; if (!f) { f = true; logf("first picture %ux%u", w, h); } static UINT pw = w; if (w != pw) { pw = w; logf("picture is now %ux%u", w, h); } if (cap) { Lock l(m); lat.push_back(nowMs() - cap); } };
      std::atomic<uint32_t> snd{0}, peak{0}, cross{0}; c.playAudio = false;      // playing it here would be captured again
      c.onSound = [&](const int16_t* d, uint32_t n) { static int16_t pv = 0; snd++; for (uint32_t i = 0; i < n; i++) { int16_t x = d[i * 2]; peak = std::max<uint32_t>(peak, (uint32_t)abs(x)); cross += pv < 0 && x >= 0; pv = x; } };
      c.setView(1920, 1080); c.start();
      for (int i = 0; i < secs; i++) {
        if (i == 7 && secs < 20) { logf("asking for a smaller picture"); c.setCap(2500000); c.setView(640, 360); }
        double p = cpuMs(); Sleep(1000); Stats s = c.takeStats(); Lock l(m); std::sort(lat.begin(), lat.end());
        logf("%u fps, %.2f Mbps, rtt %u ms, lost %u, decode %.1f ms, capture-to-decoded median %d / p95 %d ms, cpu %.1f%%", s.frames, s.bytes * 8 / 1e6, s.rtt, s.lost, s.frames ? s.decodeMs / s.frames : 0, lat.empty() ? -1 : (int)lat[lat.size() / 2], lat.empty() ? -1 : (int)lat[lat.size() * 95 / 100], (cpuMs() - p) / 10); lat.clear();
        if (snd) logf("  sound: %u packets, peak %u, about %u Hz", snd.exchange(0), peak.exchange(0), cross.exchange(0));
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
