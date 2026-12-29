#include "pair.h"
#include "pake.h"
#include "signal.h"

enum : uint8_t { P_A = 3, P_B, P_OK, P_CODE };
static Key room(const std::string& d) { std::string r = d.substr(0, 3); static const char l[] = "KaruDesk pairing room"; return hmac(l, sizeof l - 1, r.data(), r.size()); }    // finding each other is not secret
static std::string digits8() { std::string s; while (s.size() < 8) { uint8_t b; randomBytes(&b, 1); if (b < 250) s += (char)('0' + b % 10); } return s; }
bool pairDigits(const std::string& s, std::string& d) {
  d.clear(); for (char c : s) { if (c == ' ' || c == '-' || c == '\r' || c == '\n' || c == '\t') continue; if (c < '0' || c > '9') return false; d += c; }
  return d.size() == 8;
}

PairHost::PairHost(std::string c, std::function<void(const std::string&, bool)> f, std::vector<std::string> br) : code_(std::move(c)), fn_(std::move(f)), br_(std::move(br)) { th_ = std::thread([this] { run(); }); }
PairHost::~PairHost() { stop_ = true; ev_.set(); th_.join(); }
void PairHost::run() {
  while (!stop_) {
    std::string d = digits8(); struct Try { std::unique_ptr<Spake2> s; Bytes b, code; }; std::map<Bytes, Try> tries; uint32_t t0 = nowMs(), done = 0, full = 0;
    { Lock l(m_); q_.clear(); }
    Signal sig(room(d), true, [this](const Bytes& b) { { Lock l(m_); if (q_.size() < 32) q_.push_back(b); } ev_.set(); }, br_);
    fn_(d, false);
    while (!stop_ && nowMs() - t0 < 600000 && !(done && nowMs() - done > 8000)) {
      ev_.wait(500);
      for (;;) {
        Bytes b; { Lock l(m_); if (q_.empty()) break; b = std::move(q_.front()); q_.pop_front(); }
        Rd r(b); if (r.get<uint8_t>() != 1) continue;
        uint8_t ty = r.get<uint8_t>(); auto id = r.take(16); if (!id) continue; Bytes sid(id, id + 16); auto it = tries.find(sid);
        if (ty == P_A && r.n == 65) {
          if (it == tries.end()) {
            if (done || tries.size() >= 3) continue;                 // three guesses, then the number is thrown away (below)
            Try t; t.s = std::make_unique<Spake2>(false, d); if (!t.s->finish(Bytes(r.p, r.p + 65))) continue;
            Wr w; w.put<uint8_t>(1).put<uint8_t>(P_B).raw(sid.data(), 16).raw(t.s->msg.data(), 65).raw(t.s->confirmMine.data(), 32); t.b = w.b;
            it = tries.emplace(sid, std::move(t)).first;
          }
          sig.publish(it->second.b);
        } else if (ty == P_OK && r.n == 32 && it != tries.end()) {
          Try& t = it->second; Key k; memcpy(k.data(), r.p, 32); if (!sameKey(k, t.s->confirmPeer)) continue;
          if (t.code.empty()) {
            Gcm g; g.init(t.s->secret); uint8_t n[12] = {}; Bytes e(code_.size() + 16); if (!g.seal(n, (const uint8_t*)code_.data(), code_.size(), e.data())) continue;     // this key encrypts one message only
            Wr w; w.put<uint8_t>(1).put<uint8_t>(P_CODE).raw(sid.data(), 16).raw(e.data(), e.size()); t.code = w.b;
          }
          sig.publish(t.code); if (!done) { done = nowMs(); fn_(d, true); }
        }
      }
      if (!done && tries.size() >= 3) { if (!full) full = nowMs(); else if (nowMs() - full > 6000) break; }      // let the third try finish, then a new number
    }
  }
}

PairResult pairClient(const std::string& d, std::string& code, std::atomic<bool>& cancel, std::vector<std::string> br, uint32_t ms) {
  std::mutex m; std::deque<Bytes> q; Event ev; Bytes sid(16); randomBytes(sid.data(), 16);
  Spake2 s(true, d); bool checked = false; Bytes ok;
  Signal sig(room(d), false, [&](const Bytes& b) { { Lock l(m); if (q.size() < 32) q.push_back(b); } ev.set(); }, br);
  Wr a; a.put<uint8_t>(1).put<uint8_t>(P_A).raw(sid.data(), 16).raw(s.msg.data(), 65);
  uint32_t t0 = nowMs(), last = 0; int chans = 0;
  while (nowMs() - t0 < ms) {
    if (cancel) return PairResult::cancelled;
    int c = sig.connected(); if (c && (c > chans || nowMs() - last > 2500)) { sig.publish(checked ? ok : a.b); last = nowMs(); chans = c; }
    ev.wait(50);
    for (;;) {
      Bytes b; { Lock l(m); if (q.empty()) break; b = std::move(q.front()); q.pop_front(); }
      Rd r(b); if (r.get<uint8_t>() != 1) continue;
      uint8_t ty = r.get<uint8_t>(); auto id = r.take(16); if (!id || memcmp(id, sid.data(), 16)) continue;
      if (ty == P_B && r.n == 97 && !checked) {
        if (!s.finish(Bytes(r.p, r.p + 65))) continue;
        Key k; memcpy(k.data(), r.p + 65, 32); if (!sameKey(k, s.confirmPeer)) return PairResult::wrong;
        checked = true; Wr w; w.put<uint8_t>(1).put<uint8_t>(P_OK).raw(sid.data(), 16).raw(s.confirmMine.data(), 32); ok = w.b; sig.publish(ok); last = nowMs();
      } else if (ty == P_CODE && checked && r.n > 16 && r.n < 200) {
        Gcm g; g.init(s.secret); uint8_t n[12] = {}; Bytes o(r.n - 16); if (!g.open(n, r.p, r.n, o.data())) continue;
        code.assign(o.begin(), o.end()); Key k; return codeToKey(code, k) ? PairResult::ok : PairResult::wrong;
      }
    }
  }
  return chans ? PairResult::notFound : PairResult::offline;
}
