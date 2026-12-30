#pragma once
#include "common.h"

struct Addr {
  sockaddr_storage s{}; int len = 0;
  bool v6() const { return s.ss_family == AF_INET6; }
  bool operator==(const Addr& o) const;
  std::string str() const;
};
using Cands = std::vector<Addr>;
void putCands(Wr& w, const Cands& c);
Cands getCands(Rd& r);

enum Pkt : uint8_t { PING = 1, PONG, VIDEO, NACK, KEYREQ, FEEDBACK, MOVE, REL, ACK, BYE, AUDIO, ANACK };
enum Msg : uint8_t {   // reliable, ordered
  M_VIDEOINFO = 1, M_CURSOR, M_CLIP, M_STATUS,                                   // host → client (CLIP both ways)
  M_KEY = 32, M_BUTTON, M_WHEEL, M_MREL, M_MONITOR, M_VIEW, M_RELEASE, M_AUDIO, M_VERSION            // client → host
};
constexpr size_t MAX_PLAIN = 1176;       // + counter + tag = 1200-byte datagrams
constexpr size_t FRAG = 1160;

// One encrypted UDP path between two PCs. Opens its own sockets, so an idle host listens on nothing.
class Session {
public:
  Session();
  ~Session();
  Cands gather();                                   // own addresses incl. the public ones (STUN), < 1 s
  void start(const Key& psk, const Key& shared, const Bytes& clientPub, const Bytes& hostPub, const Cands& peer, bool host);
  void stop(bool bye, uint8_t why = 0);              // why 1: do not come back
  bool connected() const { return state_ == 1; }
  bool dead() const { return state_ == 2; }
  std::atomic<bool> bye{false};                     // the other side hung up and does not want a new call
  bool send(Pkt t, const void* p, size_t n);
  void sendMsg(const Bytes& m);                     // reliable
  uint32_t rtt() const { return rtt_; }
  std::string peerStr();
  uint64_t rxBytes() const { return rxBytes_; }
  void takeRxCounts(uint32_t& got, uint32_t& expected);   // net thread only
  size_t relBacklog() { Lock l(relM_); return out_.size(); }
  // All callbacks run on the net thread.
  std::function<void()> onUp, onTick;               // onTick: about every 5 ms while connected
  std::function<void(Pkt, const uint8_t*, size_t)> onPkt;
  std::function<void(const Bytes&)> onMsg;
  std::atomic<uint32_t> hot{0};                     // client: time of the last input; for a moment after it we ping often, so a Wi-Fi radio does not doze before the answer
  std::atomic<uint32_t> lastFrame{0};               // host: newest frame id, advertised in pings
private:
  void loop();
  void handle(const Addr& from, const uint8_t* p, size_t n);
  void timers(uint32_t t);
  bool sendTo(const Addr& a, Pkt t, const void* p, size_t n);
  void pumpRel(uint32_t t);
  SOCKET s4_ = INVALID_SOCKET, s6_ = INVALID_SOCKET;
  bool host_ = false;
  Gcm tx_, rx_; std::mutex txM_; uint64_t txCtr_ = 0;
  uint64_t rxTop_ = 0; std::vector<uint64_t> seen_ = std::vector<uint64_t>(128);
  std::thread th_; std::atomic<bool> stop_{false};
  std::atomic<int> state_{0};
  std::mutex addrM_; Addr active_; uint64_t activeCtr_ = 0;
  Cands peer_;
  struct Path { Addr a; uint32_t rtt; };
  std::vector<Path> paths_;
  uint32_t t0_ = 0, firstPong_ = 0, lastRx_ = 0, lastPunch_ = 0, lastPing_ = 0;
  bool probing_ = true;
  std::atomic<uint32_t> rtt_{50};
  std::atomic<uint64_t> rxBytes_{0};
  uint32_t got_ = 0; uint64_t expBase_ = 0;
  // reliable stream
  struct Seg { uint8_t end; Bytes d; uint32_t sent = 0; bool acked = false; };
  std::mutex relM_; std::deque<Seg> out_; uint32_t outBase_ = 1;
  uint32_t inNext_ = 1; std::map<uint32_t, Seg> in_; Bytes inMsg_; bool ackDue_ = false;
};
