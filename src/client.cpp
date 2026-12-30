#include "client.h"

void Client::start() {
  dec_ = std::thread([this] { decodeLoop(); });
  th_ = std::thread([this] { run(); });
}
void Client::stop() {
  if (stop_.exchange(true)) return;
  stopEv_.set(); q_.set();
  if (th_.joinable()) th_.join();
  if (dec_.joinable()) dec_.join();
}
Stats Client::takeStats() { Lock l(stM_); Stats s = st_; st_ = {}; Lock k(sM_); if (s_) s.rtt = s_->rtt(); return s; }

void Client::run() {
  std::wstring shown; auto state = [&](const wchar_t* s) { if (onState && shown != s) onState(shown = s); };
  bool again = false;
  while (!stop_) {
    state(again ? L"つなぎ直しています…" : L"相手のPCを探しています…");
    auto s = std::make_shared<Session>(); auto rx = std::make_unique<VideoRx>(
      [p = s.get()](Pkt t, const void* d, size_t n) { p->send(t, d, n); },
      [this](Frame&& f) { { Lock l(qM_); if (f.key) fq_.clear(); fq_.push_back(std::move(f)); } q_.set(); });
    auto au = std::make_shared<AudioRx>([p = s.get()](const Bytes& b) { p->send(ANACK, b.data(), b.size()); }, playAudio, [&](AudioRx& a) { a.tap = onSound; a.silent = !!onHeard; a.heard = onHeard; }); AudioRx* ap = au.get();
    VideoRx* rp = rx.get(); Session* sp = s.get();
    auto fbT = std::make_shared<uint32_t>(0); auto gov = std::make_shared<Governor>();
    s->onUp = [this] { up_ = true; };
    s->onPkt = [this, rp, ap, gov](Pkt t, const uint8_t* p, size_t n) { if (t == AUDIO) { if (audioOn_) ap->onPacket(p, n); } else if (t == VIDEO) { rp->onVideo(p, n); gov->bytes += (uint32_t)n; Lock l(stM_); st_.bytes += (uint32_t)n; } };
    s->onMsg = [this](const Bytes& m) { if (onMsg) onMsg(m); };
    s->onTick = [this, rp, sp, ap, fbT, gov] {
      ap->tick();
      if (needKey_.exchange(false)) rp->needKey();
      rp->tick(sp->rtt(), sp->lastFrame);
      uint32_t t = nowMs();
      if (t - *fbT >= 100) {
        *fbT = t; uint32_t g, e; sp->takeRxCounts(g, e);
        uint32_t qd = rp->queueDelay(); Wr w; w.put(g).put(e).put(gov->report(cap_, t, qd)); sp->send(FEEDBACK, w.b.data(), w.b.size());
        Lock l(stM_); st_.sway = std::max(st_.sway, qd); st_.lost += rp->lost.exchange(0);
      }
      if (onTick) onTick();
    };
    Hello h; h.nonce.resize(16); randomBytes(h.nonce.data(), 16);
    Ecdh ec; h.pub = ec.pub;
    struct Rv { std::mutex m; Bytes nonce; Answer ans; bool got = false; Event ev; std::unique_ptr<Signal> sig; };
    auto rv = std::make_shared<Rv>(); rv->nonce = h.nonce; Rv* q = rv.get();
    q->sig = std::make_unique<Signal>(psk_, false, [q](const Bytes& b) { Answer a; if (a.parse(b) && a.nonce == q->nonce) { { Lock l(q->m); if (q->got) return; q->ans = a; q->got = true; } q->ev.set(); } }, brokers_);
    h.cands = s->gather();
    uint32_t t0 = nowMs(), last = 0; int chans = 0;
    while (!stop_) {
      int c = q->sig->connected(); if (c) relay = true;
      if (c && (c > chans || nowMs() - last > 2500)) { q->sig->publish(h.build()); last = nowMs(); chans = c; }
      if (q->ev.wait(50)) break;
      uint32_t el = nowMs() - t0;
      if (el > 12000) state(c ? L"相手のPCが見つかりません。\n電源が入っていて、スリープしていないか確かめてください。\n（探し続けています）" : L"インターネットにつながっていません。\n（探し続けています）");
      if (el > 60000) break;                       // addresses may have changed meanwhile; start afresh
    }
    bool got; Answer ans; { Lock l(q->m); got = q->got; ans = q->ans; }
    std::thread([rv] { rv->sig.reset(); }).detach();      // hanging up can take a moment; the session need not wait for it
    if (stop_) break;
    if (!got) { again = false; continue; }
    Key sh; if (!ec.agree(ans.pub.data(), sh)) continue;
    state(L"つないでいます…");
    { Lock l(qM_); fq_.clear(); } flush_ = true;
    { Lock l(sM_); s_ = s; rx_ = std::move(rx); }
    s->start(psk_, sh, h.pub, ans.pub, ans.cands, false);
    while (!stop_ && !s->connected() && !s->dead()) stopEv_.wait(10);
    bool was = s->connected();
    if (was) {
      { Wr w; w.put<uint8_t>(M_VERSION).raw(KARU_VER, strlen(KARU_VER)); sendMsg(w.b); }
      sendView(); sendMsg({M_AUDIO, (uint8_t)audioOn_.load(), 1}); state(L""); again = true;
      while (!stop_ && !s->dead()) { stopEv_.wait(100); if (stop_) break; }
    }
    up_ = false;
    bool bye = s->bye;
    s->stop(true);
    std::unique_ptr<VideoRx> old; { Lock l(sM_); s_.reset(); old = std::move(rx_); }
    if (bye) { state(L"別のPCがつないだので、ここは切断されました。"); if (onEnded) onEnded(); retry_.wait(0); while (!stop_ && !retry_.wait(100)) {} again = false; continue; }
    if (!was && !stop_) {
      state(L"相手は見つかりましたが、直接つなぐ道が通りません。\nどちらかのネットワークが塞いでいる可能性があります。\n（試し続けています）");
      stopEv_.wait(4000);
    }
  }
}

void Client::decodeLoop() {
  mfInit();
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
  Gpu g; Decoder d; bool ok = g.init(nullptr) && (!onGpu || onGpu(g)) && d.open(g);
  if (!ok) { if (onState) onState(L"このPCでは映像を表示できません（GPUの準備に失敗）。"); }
  ComPtr<ID3D11Texture2D> tex; UINT sl = 0, w = 0, h = 0; uint32_t cap = 0;
  while (!stop_) {
    q_.wait(INFINITE);
    if (stop_) break;
    std::deque<Frame> in; { Lock l(qM_); in.swap(fq_); }
    if (!ok) continue;
    if (flush_.exchange(false)) { tex.Reset(); d.open(g); }
    bool pic = false;
    for (auto& f : in) {
      if (f.d.size() <= 4) continue;
      double t = nowUs();
      bool r = d.decode(f.d.data() + 4, f.d.size() - 4, [&](ID3D11Texture2D* x, UINT s, UINT pw, UINT ph) { tex = x; sl = s; w = pw; h = ph; pic = true; });
      memcpy(&cap, f.d.data(), 4);
      if (!r) { d.open(g); needKey_ = true; }
      Lock l(stM_); st_.frames++; st_.decodeMs += (nowUs() - t) / 1000;
    }
    if (onPicture && (pic || tex)) onPicture(g, tex.Get(), sl, w, h, pic ? cap : 0);
  }
}
