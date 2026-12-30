#include "video.h"
#include <mmsystem.h>

VideoTx::VideoTx(Session& s) : s_(s) { th_ = std::thread([this] { SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST); loop(); }); }
VideoTx::~VideoTx() { stop_ = true; ev_.set(); th_.join(); }

static uint16_t frags(size_t n) { return (uint16_t)((n + FRAG - 1) / FRAG); }

void VideoTx::push(Frame f) {
  if (f.d.empty() || f.d.size() > FRAG * 60000) return;
  { Lock l(m_);
    uint32_t id = f.id; uint16_t n = frags(f.d.size());
    if (f.key) { q_.clear(); rq_.clear(); rqSet_.clear(); store_.clear(); backlog_ = 0; }     // nothing older is needed any more
    backlog_ += f.d.size();
    store_[id] = std::move(f);
    while (store_.size() > 90) store_.erase(store_.begin());
    for (uint16_t i = 0; i < n; i++) q_.push_back({id, i}); }
  ev_.set();
}
bool VideoTx::sendFrag(uint32_t id, uint16_t idx) {
  uint8_t b[MAX_PLAIN]; size_t len;
  { Lock l(m_);
    auto it = store_.find(id);
    if (it == store_.end()) return false;
    Frame& f = it->second; uint16_t n = frags(f.d.size());
    if (idx >= n) return false;
    size_t off = idx * FRAG; len = std::min(FRAG, f.d.size() - off);
    memcpy(b, &id, 4); memcpy(b + 4, &idx, 2); memcpy(b + 6, &n, 2); b[8] = f.key; uint32_t t = nowMs(); memcpy(b + 9, &t, 4);
    memcpy(b + 13, f.d.data() + off, len); }
  s_.send(VIDEO, b, 13 + len);
  sentBytes_ += (uint32_t)len;
  return true;
}
void VideoTx::loop() {
  HANDLE tm = CreateWaitableTimerExW(nullptr, nullptr, 2 /*CREATE_WAITABLE_TIMER_HIGH_RESOLUTION*/, TIMER_ALL_ACCESS);
  double credit = 0, last = nowUs();
  while (!stop_) {
    double t = nowUs();
    double bps = std::max<double>(rate_ * 3.0, 6e6);            // drain a frame well inside its frame time
    credit = std::min(credit + (t - last) * bps / 8e6, std::max(bps / 8 * 0.003, 6000.0)); last = t;
    bool idle = false;
    while (credit > 0) {
      std::pair<uint32_t, uint16_t> j;
      { Lock l(m_);
        if (!rq_.empty()) { j = rq_.front(); rq_.pop_front(); rqSet_.erase(j); }
        else if (!q_.empty()) {
          j = q_.front(); q_.pop_front();
          if (q_.empty() || q_.front().first != j.first) s_.lastFrame = j.first;      // advertised only once it is fully out
          if (q_.empty()) backlog_ = 0; else backlog_ -= std::min<size_t>(backlog_, FRAG);
        }
        else { idle = true; break; } }
      sendFrag(j.first, j.second); credit -= FRAG + 60;
    }
    if (idle) { ev_.wait(1000); last = std::max(last, nowUs() - 3000); continue; }
    if (tm) { LARGE_INTEGER d; d.QuadPart = -5000; SetWaitableTimer(tm, &d, 0, nullptr, nullptr, FALSE); WaitForSingleObject(tm, 5); }
    else Sleep(1);
  }
  if (tm) CloseHandle(tm);
}
void VideoTx::onNack(const uint8_t* p, size_t n) {
  Rd r(p, n);
  { Lock l(m_);
    auto add = [&](uint32_t id, uint16_t i) { if (rqSet_.insert({id, i}).second) rq_.push_back({id, i}); };
    while (r.n >= 6 && rq_.size() < 3000) {
      uint32_t id = r.get<uint32_t>(); uint16_t i = r.get<uint16_t>();
      auto it = store_.find(id);
      if (it == store_.end()) continue;
      uint16_t c = frags(it->second.d.size());
      if (i == 0xFFFF) { for (uint16_t k = 0; k < c; k++) add(id, k); }
      else if (i < c) add(id, i);
    } }
  ev_.set();
}
void VideoTx::onFeedback(const uint8_t* p, size_t n) {
  Rd r(p, n); uint32_t got = r.get<uint32_t>(), exp = r.get<uint32_t>(), qd = r.get<uint32_t>();
  if (!r.ok) return;
  uint32_t t = nowMs(), dt = std::max<uint32_t>(t - lastFb_, 1); lastFb_ = t;
  uint32_t sent = sentBytes_.exchange(0);
  double used = dt < 1000 ? sent * 8000.0 / dt : 0, loss = exp > got && exp > 30 ? (double)(exp - got) / exp : 0;
  double rate = rate_;
  if (qd > 80 || loss > 0.10) {
    if (t - lastCut_ > 300) { rate *= qd > 200 || loss > 0.25 ? 0.6 : qd > 80 ? 0.8 : 0.88; lastCut_ = t; }
  } else if (qd < 25 && loss < 0.03 && used > rate * 0.5 && t - lastCut_ > 800) rate *= 1.05;
  rate_ = (uint32_t)std::clamp<double>(rate, 500000, maxRate);
}

uint32_t Governor::report(uint32_t cap, uint32_t t, uint32_t delay) {
  uint32_t dt = std::clamp<uint32_t>(t - last_, 1, 1000); last_ = t;
  avg_ += (bytes * 8000.0 / dt - avg_) * std::min(1.0, dt / 300.0); bytes = 0;
  if (!cap) return delay;
  return std::max<uint32_t>(delay, avg_ > cap * 1.6 ? 201 : avg_ > cap ? 81 : avg_ > cap * 0.6 ? 40 : 0);
}

void VideoRx::onVideo(const uint8_t* p, size_t n) {
  Rd r(p, n); uint32_t id = r.get<uint32_t>(); uint16_t i = r.get<uint16_t>(), c = r.get<uint16_t>(); bool key = r.get<uint8_t>(); uint32_t ts = r.get<uint32_t>();
  if (!r.ok || !r.n || i >= c || (i + 1 < c && r.n != FRAG)) return;
  uint32_t t = nowMs();
  int32_t owd = (int32_t)(t - ts);                      // clocks differ; only the change matters
  if (!haveOwd_) { haveOwd_ = true; owdMin_ = owdMinPrev_ = owd; owdT_ = t; }
  if (t - owdT_ > 15000) { owdMinPrev_ = owdMin_; owdMin_ = owd; owdT_ = t; }
  owdMin_ = std::min(owdMin_, owd); owdCur_ = fresh_ ? std::min(owdCur_, owd) : owd; fresh_ = true;
  if (id < next_ || id > next_ + 100000) return;
  newest_ = std::max(newest_, id);
  auto& a = a_[id];
  if (a.f.empty()) { a.f.resize(c); a.key = key; a.first = t; holes_.erase(id); }
  if (a.f.size() != c || !a.f[i].empty()) return;
  a.f[i].assign(r.p, r.p + r.n); a.have++; a.maxIdx = std::max<int>(a.maxIdx, i); a.lastRx = t; a.ts = ts;
  if (a.have == c) deliver();
  if (a_.size() > 200) { a_.clear(); wait_ = true; next_ = newest_ + 1; }
}
uint32_t VideoRx::queueDelay() {
  if (!fresh_) return 0;
  fresh_ = false;
  return (uint32_t)std::max(0, owdCur_ - std::min(owdMin_, owdMinPrev_));
}
void VideoRx::deliver() {
  for (;;) {
    auto it = a_.end();
    if (!wait_) { it = a_.find(next_); if (it != a_.end() && it->second.have != it->second.f.size()) it = a_.end(); }
    if (it == a_.end())                                   // a complete key frame lets us skip whatever is stuck
      for (auto k = a_.begin(); k != a_.end(); ++k) if (k->second.key && k->second.have == k->second.f.size()) it = k;
    if (it == a_.end()) return;
    Frame f; f.id = it->first; f.key = it->second.key; f.ts = it->second.ts;
    for (auto& x : it->second.f) f.d.insert(f.d.end(), x.begin(), x.end());
    next_ = f.id + 1; wait_ = false; stuckSince_ = 0;
    a_.erase(a_.begin(), std::next(it));
    holes_.erase(holes_.begin(), holes_.lower_bound(next_));
    out_(std::move(f));
  }
}
void VideoRx::tick(uint32_t rtt, uint32_t sent) {
  uint32_t t = nowMs();
  if (sent > newest_ && sent < newest_ + 100000) newest_ = sent;
  if (force_.exchange(false)) wait_ = true;
  bool behind = newest_ >= next_;
  if (!behind) stuckSince_ = 0; else if (!stuckSince_) stuckSince_ = t;
  if (!wait_ && behind && t - stuckSince_ > std::max<uint32_t>(300, rtt * 3 + 100)) wait_ = true;
  if (!born_) born_ = t;                              // the first key frame comes unasked
  if (wait_ && (haveOwd_ || t - born_ > 700) && t - lastReq_ > std::max<uint32_t>(300, rtt * 2)) {
    // a key frame that is already on its way in is worth waiting for
    bool coming = false; for (auto& [id, a] : a_) coming |= a.key && t - a.lastRx < 150;
    if (!coming) { lastReq_ = t; send_(KEYREQ, nullptr, 0); }
  }
  Wr w; uint32_t again = rtt * 5 / 4 + 10;
  if (behind && newest_ - next_ < 90) for (uint32_t id = next_; id <= newest_ && w.b.size() < 1100; id++) {
    auto it = a_.find(id);
    if (it == a_.end()) {
      if (wait_) continue;
      uint32_t& h = holes_[id];
      if (!h) h = t - again + 8;                          // allow a little reordering first
      if (t - h >= again) { h = t; w.put(id).put<uint16_t>(0xFFFF); lost++; }
      continue;
    }
    Asm& a = it->second;
    if (a.have == a.f.size() || (wait_ && !a.key)) continue;
    bool tail = id < newest_ || t - a.lastRx > 15;        // nothing more is coming by itself
    if (!tail && a.maxIdx + 1 == (int)a.have) continue;
    if (t - a.lastRx < 4 && t - a.first < 8) continue;
    if (a.nacked && t - a.nacked < again) continue;
    a.nacked = t;
    size_t end = tail ? a.f.size() : (size_t)a.maxIdx;
    for (size_t i = 0; i < end && w.b.size() < 1100; i++) if (a.f[i].empty()) { w.put(id).put((uint16_t)i); lost++; }
  }
  if (!w.b.empty()) send_(NACK, w.b.data(), w.b.size());
}
