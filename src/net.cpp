#include "net.h"
#include <iphlpapi.h>
#include <mstcpip.h>

#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif

#ifdef KARU_TEST
std::atomic<uint32_t> gTestLoss{0};      // per mille
#endif

bool Addr::operator==(const Addr& o) const {
  if (s.ss_family != o.s.ss_family) return false;
  if (v6()) {
    auto a = (const sockaddr_in6*)&s, b = (const sockaddr_in6*)&o.s;
    return a->sin6_port == b->sin6_port && !memcmp(&a->sin6_addr, &b->sin6_addr, 16);
  }
  auto a = (const sockaddr_in*)&s, b = (const sockaddr_in*)&o.s;
  return a->sin_port == b->sin_port && a->sin_addr.s_addr == b->sin_addr.s_addr;
}
std::string Addr::str() const {
  char h[NI_MAXHOST] = "?", p[NI_MAXSERV] = "?";
  getnameinfo((const sockaddr*)&s, len, h, sizeof h, p, sizeof p, NI_NUMERICHOST | NI_NUMERICSERV);
  return v6() ? std::string("[") + h + "]:" + p : std::string(h) + ":" + p;
}
static Addr mk4(const void* ip, uint16_t portBE) {
  Addr a; auto s = (sockaddr_in*)&a.s; s->sin_family = AF_INET; s->sin_port = portBE; memcpy(&s->sin_addr, ip, 4); a.len = sizeof *s; return a;
}
static Addr mk6(const void* ip, uint16_t portBE) {
  Addr a; auto s = (sockaddr_in6*)&a.s; s->sin6_family = AF_INET6; s->sin6_port = portBE; memcpy(&s->sin6_addr, ip, 16); a.len = sizeof *s; return a;
}
void putCands(Wr& w, const Cands& c) {
  size_t n = std::min<size_t>(c.size(), 20);
  w.put((uint8_t)n);
  for (size_t i = 0; i < n; i++) {
    if (c[i].v6()) { auto s = (sockaddr_in6*)&c[i].s; w.put<uint8_t>(6).put(s->sin6_port).raw(&s->sin6_addr, 16); }
    else { auto s = (sockaddr_in*)&c[i].s; w.put<uint8_t>(4).put(s->sin_port).raw(&s->sin_addr, 4); }
  }
}
Cands getCands(Rd& r) {
  Cands c; int n = r.get<uint8_t>();
  for (int i = 0; i < n && i < 20 && r.ok; i++) {
    int f = r.get<uint8_t>(); uint16_t port = r.get<uint16_t>();
    auto p = r.take(f == 6 ? 16 : 4);
    if (p && port) c.push_back(f == 6 ? mk6(p, port) : mk4(p, port));
  }
  return c;
}

static SOCKET udp(int fam) {
  SOCKET s = WSASocketW(fam, SOCK_DGRAM, IPPROTO_UDP, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
  if (s == INVALID_SOCKET) return s;
  DWORD on = 1, off = 0, br; int rb = 4 << 20, sb = 1 << 20; u_long nb = 1;
  if (fam == AF_INET6) setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, (char*)&on, sizeof on);
  setsockopt(s, SOL_SOCKET, SO_RCVBUF, (char*)&rb, sizeof rb);
  setsockopt(s, SOL_SOCKET, SO_SNDBUF, (char*)&sb, sizeof sb);
  WSAIoctl(s, SIO_UDP_CONNRESET, &off, sizeof off, nullptr, 0, &br, nullptr, nullptr);
  ioctlsocket(s, FIONBIO, &nb);
  sockaddr_storage a{}; a.ss_family = (ADDRESS_FAMILY)fam;
  if (bind(s, (sockaddr*)&a, fam == AF_INET6 ? sizeof(sockaddr_in6) : sizeof(sockaddr_in))) { closesocket(s); return INVALID_SOCKET; }
  return s;
}
Session::Session() { s4_ = udp(AF_INET); s6_ = udp(AF_INET6); }
Session::~Session() {
  stop(false);
  if (s4_ != INVALID_SOCKET) closesocket(s4_);
  if (s6_ != INVALID_SOCKET) closesocket(s6_);
}

static uint16_t boundPort(SOCKET s) {
  sockaddr_storage a{}; int n = sizeof a;
  if (s == INVALID_SOCKET || getsockname(s, (sockaddr*)&a, &n)) return 0;
  return a.ss_family == AF_INET6 ? ((sockaddr_in6*)&a)->sin6_port : ((sockaddr_in*)&a)->sin_port;
}
static int waitRead(SOCKET a, SOCKET b, int ms) {
  fd_set f; FD_ZERO(&f);
  if (a != INVALID_SOCKET) FD_SET(a, &f);
  if (b != INVALID_SOCKET) FD_SET(b, &f);
  timeval tv{ms / 1000, (ms % 1000) * 1000};
  return select(0, &f, nullptr, nullptr, &tv);
}

Cands Session::gather() {
  Cands c;
  auto add = [&](const Addr& a) { for (auto& x : c) if (x == a) return; c.push_back(a); };
  uint16_t p4 = boundPort(s4_), p6 = boundPort(s6_);

  // STUN first in the list: the public addresses matter most
  uint8_t tid[12]; randomBytes(tid, 12);
  Bytes req{0, 1, 0, 0, 0x21, 0x12, 0xA4, 0x42}; req.insert(req.end(), tid, tid + 12);
  std::vector<std::thread> dns; std::mutex m; std::vector<Addr> servers; std::atomic<int> resolved{0};
  static const char* const S[][2] = {{"stun.l.google.com", "19302"}, {"stun.cloudflare.com", "3478"}};
  for (auto& s : S) dns.emplace_back([&, s] {
    addrinfo h{}, *r = nullptr; h.ai_socktype = SOCK_DGRAM;
    if (!getaddrinfo(s[0], s[1], &h, &r)) {
      Lock l(m);
      bool f4 = false, f6 = false;
      for (auto q = r; q; q = q->ai_next) {
        bool six = q->ai_family == AF_INET6; bool& f = six ? f6 : f4;
        if (f || (!six && q->ai_family != AF_INET)) continue;
        f = true; Addr a; memcpy(&a.s, q->ai_addr, q->ai_addrlen); a.len = (int)q->ai_addrlen; servers.push_back(a);
      }
      freeaddrinfo(r);
    }
    resolved++;
  });
  uint32_t t0 = nowMs(), last = 0; std::vector<Addr> answered; bool first = true;
  while (nowMs() - t0 < 900) {
    std::vector<Addr> sv; { Lock l(m); sv = servers; }
    if (resolved == 2 && (sv.empty() || answered.size() >= sv.size())) break;
    if (first || nowMs() - last > 150) {
      first = false; last = nowMs();
      for (auto& a : sv) { SOCKET s = a.v6() ? s6_ : s4_; if (s != INVALID_SOCKET) sendto(s, (char*)req.data(), (int)req.size(), 0, (sockaddr*)&a.s, a.len); }
    }
    if (waitRead(s4_, s6_, 30) <= 0) { Sleep(1); continue; }
    for (SOCKET s : {s4_, s6_}) {
      if (s == INVALID_SOCKET) continue;
      uint8_t b[1500]; int n; Addr from; from.len = sizeof from.s;
      while ((n = recvfrom(s, (char*)b, sizeof b, 0, (sockaddr*)&from.s, &from.len)) > 0) {
        if (n < 20 || b[0] != 1 || b[1] != 1 || memcmp(b + 8, tid, 12)) continue;
        if (std::find(answered.begin(), answered.end(), from) == answered.end()) answered.push_back(from);
        for (int i = 20; i + 4 <= n;) {
          int ty = b[i] << 8 | b[i + 1], ln = b[i + 2] << 8 | b[i + 3]; uint8_t* v = b + i + 4;
          if (i + 4 + ln > n) break;
          if (ty == 0x20 && ln >= 8) {
            uint16_t port; memcpy(&port, v + 2, 2); port ^= htons(0x2112);
            if (v[1] == 1) { uint8_t ip[4]; for (int k = 0; k < 4; k++) ip[k] = v[4 + k] ^ b[4 + k]; add(mk4(ip, port)); }
            else if (v[1] == 2 && ln >= 20) { uint8_t ip[16]; for (int k = 0; k < 16; k++) ip[k] = v[4 + k] ^ b[4 + k]; add(mk6(ip, port)); }
          }
          i += 4 + ((ln + 3) & ~3);
        }
      }
    }
  }
  for (auto& t : dns) t.join();
  size_t pub = c.size();

  ULONG sz = 32768; Bytes buf(sz);
  auto aa = (IP_ADAPTER_ADDRESSES*)buf.data();
  ULONG fl = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
  ULONG e = GetAdaptersAddresses(AF_UNSPEC, fl, nullptr, aa, &sz);
  if (e == ERROR_BUFFER_OVERFLOW) { buf.resize(sz); aa = (IP_ADAPTER_ADDRESSES*)buf.data(); e = GetAdaptersAddresses(AF_UNSPEC, fl, nullptr, aa, &sz); }
  if (!e) for (; aa; aa = aa->Next) {
    if (aa->OperStatus != IfOperStatusUp || aa->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
    for (auto u = aa->FirstUnicastAddress; u; u = u->Next) {
      auto sa = u->Address.lpSockaddr;
      if (sa->sa_family == AF_INET && p4) {
        auto ip = (uint8_t*)&((sockaddr_in*)sa)->sin_addr;
        if (!(ip[0] == 169 && ip[1] == 254)) add(mk4(ip, p4));
      } else if (sa->sa_family == AF_INET6 && p6) {
        auto ip = (uint8_t*)&((sockaddr_in6*)sa)->sin6_addr;
        if (!(ip[0] == 0xfe && (ip[1] & 0xc0) == 0x80)) add(mk6(ip, p6));     // link-local needs a scope id
      }
    }
  }
#ifdef KARU_TEST
  if (p4) { uint8_t lo[4] = {127, 0, 0, 1}; add(mk4(lo, p4)); }
#endif
  // Tailscale (100.64.0.0/10) is the way around networks that block direct UDP, so it must never fall off the end
  std::stable_partition(c.begin() + pub, c.end(), [](const Addr& a) { if (a.v6()) return false; auto ip = (const uint8_t*)&((const sockaddr_in*)&a.s)->sin_addr; return ip[0] == 100 && (ip[1] & 0xc0) == 64; });
  if (c.size() > 20) c.resize(20);
  logf("gather: %d public, %d total, %u ms", (int)pub, (int)c.size(), nowMs() - t0);
  return c;
}

void Session::start(const Key& psk, const Key& shared, const Bytes& cp, const Bytes& hp, const Cands& peer, bool host) {
  host_ = host; peer_ = peer;
  Key master = hmac(psk.data(), 32, shared.data(), 32);
  auto k = [&](const char* label) {
    Bytes b(label, label + strlen(label)); b.insert(b.end(), cp.begin(), cp.end()); b.insert(b.end(), hp.begin(), hp.end());
    return hmac(master.data(), 32, b.data(), b.size());
  };
  tx_.init(k(host ? "h2c" : "c2h")); rx_.init(k(host ? "c2h" : "h2c"));
  t0_ = lastRx_ = nowMs();
  th_ = std::thread([this] { SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST); loop(); });
}
void Session::stop(bool bye, uint8_t why) {
  if (bye && state_ == 1) for (int i = 0; i < 3; i++) send(BYE, &why, 1);
  stop_ = true;
  if (th_.joinable() && th_.get_id() != std::this_thread::get_id()) th_.join();
}

bool Session::sendTo(const Addr& a, Pkt t, const void* p, size_t n) {
  if (n + 1 > MAX_PLAIN) return false;
  uint8_t pl[MAX_PLAIN], w[8 + MAX_PLAIN + 16], nonce[12] = {};
  pl[0] = t; if (n) memcpy(pl + 1, p, n);
  SOCKET s = a.v6() ? s6_ : s4_;
  if (s == INVALID_SOCKET) return false;
  { Lock l(txM_);
    uint64_t c = ++txCtr_;
    memcpy(w, &c, 8); memcpy(nonce + 4, &c, 8);
    if (!tx_.seal(nonce, pl, n + 1, w + 8)) return false; }
#ifdef KARU_TEST
  if (gTestLoss && (uint32_t)rand() % 1000 < gTestLoss) return true;
#endif
  return sendto(s, (char*)w, (int)(n + 1 + 24), 0, (const sockaddr*)&a.s, a.len) > 0;
}
bool Session::send(Pkt t, const void* p, size_t n) {
  Addr a; { Lock l(addrM_); a = active_; }
  return a.len && sendTo(a, t, p, n);
}
std::string Session::peerStr() { Lock l(addrM_); return active_.len ? active_.str() : "-"; }

void Session::sendMsg(const Bytes& m) {
  constexpr size_t C = 1100;
  { Lock l(relM_);
    if (out_.size() > 4000) return;
    for (size_t i = 0; i < m.size() || !i; i += C) {
      Seg s; size_t n = std::min(C, m.size() - i);
      s.end = i + n >= m.size(); s.d.assign(m.begin() + i, m.begin() + i + n);
      out_.push_back(std::move(s));
    } }
  if (state_ == 1) pumpRel(nowMs());
}
void Session::pumpRel(uint32_t t) {
  Lock l(relM_);
  uint32_t rto = std::max<uint32_t>(30, rtt_ * 3 / 2 + 10);
  for (size_t i = 0; i < out_.size() && i < 64; i++) {
    Seg& s = out_[i];
    if (s.acked || (s.sent && t - s.sent < rto)) continue;
    Wr w; w.put(outBase_ + (uint32_t)i).put(s.end).raw(s.d.data(), s.d.size());
    s.sent = t;
    send(REL, w.b.data(), w.b.size());
  }
}

void Session::takeRxCounts(uint32_t& got, uint32_t& expected) {
  got = got_; expected = (uint32_t)(rxTop_ - expBase_); got_ = 0; expBase_ = rxTop_;
}

void Session::handle(const Addr& from, const uint8_t* p, size_t n) {
  if (n < 8 + 1 + 16 || n > 8 + MAX_PLAIN + 16) return;
  uint64_t c; memcpy(&c, p, 8);
  constexpr uint64_t W = 127 * 64;   // one word less than the bitmap, so a cleared word is never inside the window
  if (!c || c + W <= rxTop_) return;
  if (c <= rxTop_ && (seen_[c / 64 % 128] >> (c % 64) & 1)) return;
  uint8_t nonce[12] = {}, pl[MAX_PLAIN]; memcpy(nonce + 4, &c, 8);
  if (!rx_.open(nonce, p + 8, n - 8, pl)) return;
  if (c > rxTop_) {
    if (c - rxTop_ >= W) std::fill(seen_.begin(), seen_.end(), 0);
    else for (uint64_t w = rxTop_ / 64 + 1; w <= c / 64; w++) seen_[w % 128] = 0;
    rxTop_ = c;
  }
  seen_[c / 64 % 128] |= 1ull << (c % 64);
  uint32_t t = nowMs();
  lastRx_ = t; got_++; rxBytes_ += n;
  n -= 24;
  Pkt ty = (Pkt)pl[0]; Rd r(pl + 1, n - 1);

  if (ty == PING) {
    uint32_t ts = r.get<uint32_t>(); uint8_t sel = r.get<uint8_t>(); uint32_t lf = r.get<uint32_t>();
    if (!r.ok) return;
    sendTo(from, PONG, &ts, 4);
    if (host_ && sel && c > activeCtr_) {          // the client decides which path is used, and may move
      { Lock l(addrM_); active_ = from; } activeCtr_ = c;
      if (state_ == 0) { state_ = 1; expBase_ = rxTop_; got_ = 0; if (onUp) onUp(); }
    }
    if (!host_ && lf > lastFrame) lastFrame = lf;
    if (host_ && state_ == 0) {                    // peer-reflexive address: answer there as well
      bool known = false; for (auto& a : peer_) known |= a == from;
      if (!known && peer_.size() < 32) peer_.push_back(from);
    }
    return;
  }
  if (ty == PONG) {
    uint32_t d = t - r.get<uint32_t>();
    if (!r.ok || d > 10000) return;
    if (!host_ && probing_) {
      if (!firstPong_) firstPong_ = t;
      for (auto& q : paths_) if (q.a == from) { q.rtt = std::min(q.rtt, d); return; }
      paths_.push_back({from, d});
    } else { Lock l(addrM_); if (from == active_) rtt_ = (rtt_ * 7 + d + 4) / 8; }
    return;
  }
  if (state_ != 1) return;
  if (ty == REL) {
    uint32_t seq = r.get<uint32_t>(); uint8_t end = r.get<uint8_t>();
    if (!r.ok) return;
    ackDue_ = true;
    if (seq < inNext_ || seq > inNext_ + 256) return;
    Seg s; s.end = end; s.d.assign(r.p, r.p + r.n); in_.emplace(seq, std::move(s));
    for (auto it = in_.find(inNext_); it != in_.end(); it = in_.find(inNext_)) {
      inMsg_.insert(inMsg_.end(), it->second.d.begin(), it->second.d.end());
      bool e = it->second.end; in_.erase(it); inNext_++;
      if (inMsg_.size() > (4u << 20)) { inMsg_.clear(); state_ = 2; return; }
      if (e) { Bytes m; m.swap(inMsg_); if (onMsg && !m.empty()) onMsg(m); }
    }
  } else if (ty == ACK) {
    uint32_t next = r.get<uint32_t>(); uint64_t sack = r.get<uint64_t>();
    if (!r.ok) return;
    Lock l(relM_);
    while (!out_.empty() && outBase_ < next) { out_.pop_front(); outBase_++; }
    for (int i = 0; i < 64; i++) if (sack >> i & 1) { uint32_t q = next + 1 + i; if (q >= outBase_ && q - outBase_ < out_.size()) out_[q - outBase_].acked = true; }
  } else if (ty == BYE) { bye = r.get<uint8_t>() == 1; state_ = 2; }
  else if (onPkt) onPkt(ty, r.p, r.n);
}

void Session::timers(uint32_t t) {
  auto ping = [&](const Addr& a, uint8_t sel) { Wr w; w.put(t).put(sel).put((uint32_t)(host_ ? lastFrame.load() : 0)); sendTo(a, PING, w.b.data(), w.b.size()); };
  if (state_ == 0 || (!host_ && probing_)) {
    if (t - lastPunch_ >= (t - t0_ < 3000 ? 40u : 200u)) { lastPunch_ = t; for (auto& a : peer_) ping(a, 0); }
    if (!host_ && firstPong_ && t - firstPong_ > 120) {
      auto best = std::min_element(paths_.begin(), paths_.end(), [](auto& a, auto& b) { return a.rtt < b.rtt; });
      { Lock l(addrM_); active_ = best->a; } rtt_ = std::max<uint32_t>(best->rtt, 1);
      logf("path %s, %u ms (%d usable)", best->a.str().c_str(), best->rtt, (int)paths_.size());
      probing_ = false; lastRx_ = t;
      for (int i = 0; i < 3; i++) ping(best->a, 1);
      lastPing_ = t;
      if (state_ == 0) { state_ = 1; expBase_ = rxTop_; got_ = 0; if (onUp) onUp(); }
    }
    if (state_ == 0 && t - t0_ > 15000) state_ = 2;
  }
  if (state_ != 1) return;
  if (t - lastRx_ > 10000) { state_ = 2; return; }
  if (!host_ && !probing_ && t - lastRx_ > 1500) {   // path went quiet: look for another one
    probing_ = true; firstPong_ = 0; paths_.clear(); t0_ = t;
  }
  if (!probing_ || host_) if (t - lastPing_ >= (!host_ && hot && t - hot < 1000 ? 20u : 100u)) { lastPing_ = t; Addr a; { Lock l(addrM_); a = active_; } ping(a, 1); }
  if (ackDue_) {
    ackDue_ = false; uint64_t sack = 0;
    for (auto& [q, s] : in_) if (q > inNext_ && q - inNext_ - 1 < 64) sack |= 1ull << (q - inNext_ - 1);
    Wr w; w.put(inNext_).put(sack); send(ACK, w.b.data(), w.b.size());
  }
  pumpRel(t);
  if (onTick) onTick();
}

void Session::loop() {
  uint32_t lastT = 0; std::vector<uint8_t> b(2048);
  while (!stop_ && state_ != 2) {
    if (waitRead(s4_, s6_, 5) < 0) Sleep(5);
    for (SOCKET s : {s4_, s6_}) {
      if (s == INVALID_SOCKET) continue;
      for (int i = 0; i < 256; i++) {
        Addr a; a.len = sizeof a.s;
        int n = recvfrom(s, (char*)b.data(), (int)b.size(), 0, (sockaddr*)&a.s, &a.len);
        if (n <= 0) break;
        handle(a, b.data(), n);
      }
    }
    uint32_t t = nowMs();
    if (t - lastT >= 4) { lastT = t; timers(t); }
  }
  if (state_ != 2) state_ = 2;
}
