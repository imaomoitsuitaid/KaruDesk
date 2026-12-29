#include "signal.h"
#include <winhttp.h>

struct Signal::Chan {
  std::wstring host, path; INTERNET_PORT port = 443; bool tls = true, ntfy = false;
  std::mutex m;             // guards ws and closing
  std::mutex sendM; Event done;
  HINTERNET ses = nullptr, con = nullptr, req = nullptr, ws = nullptr;
  void hangUp() { HINTERNET h; { Lock l(m); h = ws; } if (h) { Lock s(sendM); WinHttpWebSocketShutdown(h, 1000, nullptr, 0); } }
  void close() {
    Lock l(m);
    for (HINTERNET* h : {&ws, &req, &con, &ses}) if (*h) { WinHttpCloseHandle(*h); *h = nullptr; }
  }
  bool send(const void* p, size_t n) {
    Lock s(sendM);
    HINTERNET h; { Lock l(m); h = ws; }
    return h && WinHttpWebSocketSend(h, WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE, (PVOID)p, (DWORD)n) == 0;
  }
};

static HINTERNET openSession() {
  HINTERNET s = WinHttpOpen(L"KaruDesk", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0);
  if (!s) s = WinHttpOpen(L"KaruDesk", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, nullptr, nullptr, 0);
  if (s) WinHttpSetTimeouts(s, 8000, 8000, 10000, 100000);   // silence longer than 100 s means a dead line
  return s;
}
static void mqttStr(Bytes& b, const std::string& s) {
  b.push_back((uint8_t)(s.size() >> 8)); b.push_back((uint8_t)s.size()); b.insert(b.end(), s.begin(), s.end());
}
static Bytes mqttPkt(uint8_t head, const Bytes& body) {
  Bytes r{head}; size_t n = body.size();
  do { uint8_t d = n & 127; n >>= 7; r.push_back(n ? d | 128 : d); } while (n);
  r.insert(r.end(), body.begin(), body.end());
  return r;
}

Signal::Signal(const Key& psk, bool host, Fn fn, std::vector<std::string> urls) : fn_(std::move(fn)) {
  stopEv_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  gcm_.init(derive(psk, "signal"));
  Key t = derive(psk, "topic");
  std::string id = "krd";
  for (int i = 0; i < 16; i++) { char h[3]; wsprintfA(h, "%02x", t[i]); id += h; }
  sub_ = id + (host ? "h" : "c"); pub_ = id + (host ? "c" : "h");
  if (urls.empty()) urls = {"wss://broker.emqx.io:8084/mqtt", "wss://broker.hivemq.com:8884/mqtt", "ntfy://ntfy.sh:443/"};
  for (auto& u : urls) {
    auto c = std::make_unique<Chan>();
    size_t a = u.find("://"), sl = u.find('/', a + 3), co = u.find(':', a + 3);
    if (a == std::string::npos || sl == std::string::npos || co == std::string::npos || co > sl) continue;
    std::string scheme = u.substr(0, a);
    c->tls = scheme != "ws" && scheme != "ntfy-plain"; c->ntfy = scheme.rfind("ntfy", 0) == 0;
    c->host = widen(u.substr(a + 3, co - a - 3));
    c->port = (INTERNET_PORT)atoi(u.c_str() + co + 1);
    c->path = c->ntfy ? widen("/" + sub_ + "/ws") : widen(u.substr(sl));
    ch_.push_back(std::move(c));
  }
  for (auto& c : ch_) th_.emplace_back([this, p = c.get()] { run(p); p->close(); p->done.set(); });
  th_.emplace_back([this] {    // MQTT keep-alive
    while (WaitForSingleObject(stopEv_, 45000) == WAIT_TIMEOUT)
      for (auto& c : ch_) if (!c->ntfy) { uint8_t ping[2] = {0xC0, 0}; c->send(ping, 2); }
  });
}
Signal::~Signal() {
  stop_ = true; SetEvent(stopEv_);
  // Say goodbye and let the reading threads finish by themselves; pull the plug only on those that do not.
  for (auto& c : ch_) c->hangUp();
  uint32_t t = nowMs();
  for (auto& c : ch_) { uint32_t e = nowMs() - t; if (!c->done.wait(e < 1500 ? 1500 - e : 0)) c->close(); }
  for (auto& t : th_) t.join();
  CloseHandle(stopEv_);
}

void Signal::incoming(const std::string& text) {
  Bytes e;
  if (text.size() > 8192 || !unb64(text, e) || e.size() < 12 + 16) return;
  Bytes m(e.size() - 28);
  { Lock l(gcmM_); if (!gcm_.open(e.data(), e.data() + 12, e.size() - 12, m.data())) return; }
  if (!stop_) fn_(m);
}

int Signal::probe() {
  static const char T[] = "probe"; Bytes e(12 + 5 + 16); randomBytes(e.data(), 12); int n = 0;
  { Lock l(gcmM_); if (!gcm_.seal(e.data(), (const uint8_t*)T, 5, e.data() + 12)) return 0; }
  std::string t = b64(e); Bytes b; mqttStr(b, sub_); b.insert(b.end(), t.begin(), t.end()); Bytes p = mqttPkt(0x30, b);
  for (auto& c : ch_) if (!c->ntfy) n += c->send(p.data(), p.size());
  return n;
}

void Signal::publish(const Bytes& msg) {
  Bytes e(12 + msg.size() + 16);
  randomBytes(e.data(), 12);
  { Lock l(gcmM_); if (!gcm_.seal(e.data(), msg.data(), msg.size(), e.data() + 12)) return; }
  std::string t = b64(e);
  for (auto& c : ch_) {
    if (!c->ntfy) {
      Bytes b; mqttStr(b, pub_); b.insert(b.end(), t.begin(), t.end());
      Bytes p = mqttPkt(0x30, b);
      c->send(p.data(), p.size());
      continue;
    }
    // ntfy: a separate short POST, off-thread because it may be slow
    std::thread([host = c->host, port = c->port, tls = c->tls, path = widen("/" + pub_), t] {
      HINTERNET s = openSession(), k = nullptr, r = nullptr;
      if (s) k = WinHttpConnect(s, host.c_str(), port, 0);
      if (k) r = WinHttpOpenRequest(k, L"POST", path.c_str(), nullptr, nullptr, nullptr, tls ? WINHTTP_FLAG_SECURE : 0);
      if (r && WinHttpSendRequest(r, L"Cache: no\r\nFirebase: no\r\n", (DWORD)-1, (PVOID)t.data(), (DWORD)t.size(), (DWORD)t.size(), 0))
        WinHttpReceiveResponse(r, nullptr);
      for (HINTERNET h : {r, k, s}) if (h) WinHttpCloseHandle(h);
    }).detach();
  }
}

void Signal::run(Chan* c) {
  DWORD backoff = 1000;
  while (!stop_) {
    bool up = false;
    HINTERNET ws = nullptr;
    {
      HINTERNET s = openSession(), k = nullptr, r = nullptr;
      if (s) k = WinHttpConnect(s, c->host.c_str(), c->port, 0);
      if (k) r = WinHttpOpenRequest(k, L"GET", c->path.c_str(), nullptr, nullptr, nullptr, c->tls ? WINHTTP_FLAG_SECURE : 0);
      { Lock l(c->m); c->ses = s; c->con = k; c->req = r; }
      if (stop_) break;
      if (r && WinHttpSetOption(r, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0) &&
          WinHttpSendRequest(r, c->ntfy ? WINHTTP_NO_ADDITIONAL_HEADERS : L"Sec-WebSocket-Protocol: mqtt\r\n", c->ntfy ? 0 : (DWORD)-1, nullptr, 0, 0, 0) &&
          WinHttpReceiveResponse(r, nullptr))
        ws = WinHttpWebSocketCompleteUpgrade(r, 0);
      if (ws) { DWORD to = 100000; WinHttpSetOption(ws, WINHTTP_OPTION_RECEIVE_TIMEOUT, &to, sizeof to); }
      Lock l(c->m); c->ws = ws;
    }
    if (ws && !stop_) {
      if (!c->ntfy) {
        uint8_t r[8]; randomBytes(r, 8);
        std::string cid = "k"; for (uint8_t x : r) { char h[3]; wsprintfA(h, "%02x", x); cid += h; }
        Bytes b; mqttStr(b, "MQTT"); b.push_back(4); b.push_back(2); b.push_back(0); b.push_back(120); mqttStr(b, cid);
        Bytes p = mqttPkt(0x10, b); c->send(p.data(), p.size());
      }
      Bytes acc, buf(8192);
      std::string text;
      for (;;) {
        DWORD n = 0; WINHTTP_WEB_SOCKET_BUFFER_TYPE ty;
        if (WinHttpWebSocketReceive(ws, buf.data(), (DWORD)buf.size(), &n, &ty) || ty == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) break;
        if (c->ntfy) {
          text.append((char*)buf.data(), n);
          if (text.size() > 65536) break;
          if (ty == WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE || ty == WINHTTP_WEB_SOCKET_BINARY_FRAGMENT_BUFFER_TYPE) continue;
          if (!up) { up = true; up_++; backoff = 1000; }
          size_t a = text.find("\"message\":\"");     // our payload never needs JSON escapes
          if (text.find("\"event\":\"message\"") != std::string::npos && a != std::string::npos) {
            a += 11; size_t z = text.find('"', a);
            if (z != std::string::npos) incoming(text.substr(a, z - a));
          }
          text.clear();
          continue;
        }
        acc.insert(acc.end(), buf.begin(), buf.begin() + n);
        for (;;) {                                    // MQTT packets may span or share frames
          size_t len = 0, i = 1; int sh = 0; bool full = false;
          while (i < acc.size() && i < 5) { len |= (size_t)(acc[i] & 127) << sh; sh += 7; if (!(acc[i++] & 128)) { full = true; break; } }
          if (!full || acc.size() < i + len) break;
          uint8_t t = acc[0] >> 4;
          if (t == 2 && len >= 2 && acc[i + 1] == 0) {           // CONNACK → subscribe
            Bytes b{0, 1}; mqttStr(b, sub_); b.push_back(0);
            Bytes p = mqttPkt(0x82, b); c->send(p.data(), p.size());
          } else if (t == 9) {                                   // SUBACK → ready
            if (!up) { up = true; up_++; backoff = 1000; }
          } else if (t == 3 && len >= 2) {
            size_t tl = (size_t)acc[i] << 8 | acc[i + 1];
            if (2 + tl <= len) incoming(std::string(acc.begin() + i + 2 + tl, acc.begin() + i + len));
          }
          acc.erase(acc.begin(), acc.begin() + i + len);
        }
        if (acc.size() > 65536) break;
      }
    }
    if (up) up_--;
    if (!stop_) logf("signal %s: %s", narrow(c->host).c_str(), up ? "line dropped" : "could not connect");
    c->close();
    if (WaitForSingleObject(stopEv_, backoff) == WAIT_OBJECT_0) break;
    backoff = std::min<DWORD>(backoff * 2, 60000);
  }
}
