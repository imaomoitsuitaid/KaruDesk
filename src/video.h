#pragma once
#include "net.h"

struct Frame { uint32_t id; bool key; uint32_t ts; Bytes d; };

// Host side: splits frames into packets, paces them, answers retransmit requests, adapts the bitrate.
class VideoTx {
public:
  explicit VideoTx(Session& s);
  ~VideoTx();
  void push(Frame f);
  void onNack(const uint8_t* p, size_t n);
  void onFeedback(const uint8_t* p, size_t n);
  size_t backlog() const { return backlog_; }
  uint32_t bitrate() const { return rate_; }
  std::atomic<uint32_t> maxRate{40000000};
private:
  void loop();
  bool sendFrag(uint32_t id, uint16_t idx);
  Session& s_;
  std::mutex m_; std::map<uint32_t, Frame> store_;
  std::deque<std::pair<uint32_t, uint16_t>> q_, rq_; std::set<std::pair<uint32_t, uint16_t>> rqSet_;
  std::atomic<size_t> backlog_{0};
  std::atomic<uint32_t> rate_{10000000};
  std::atomic<uint32_t> sentBytes_{0};
  uint32_t lastCut_ = 0, lastFb_ = 0;
  Event ev_; std::atomic<bool> stop_{false}; std::thread th_;
};

// Client side: keeps the picture under a limit of our own. The host slows down when it hears of delay and holds between 25 and 80 ms,
// so reporting a little more than there is steers it; hosts of every version understand that.
struct Governor {
  uint32_t bytes = 0;                               // picture data since the last report
  uint32_t report(uint32_t cap, uint32_t t, uint32_t delay);
private:
  double avg_ = 0; uint32_t last_ = 0;
};

// Client side: reassembles frames, asks for what is missing, hands them over in decodable order.
class VideoRx {
public:
  VideoRx(std::function<void(Pkt, const void*, size_t)> send, std::function<void(Frame&&)> out) : send_(send), out_(out) {}
  void onVideo(const uint8_t* p, size_t n);
  void tick(uint32_t rtt, uint32_t newestSent);
  void needKey() { force_ = true; }                 // any thread
  uint32_t queueDelay();
  std::atomic<uint32_t> lost{0};
private:
  struct Asm { std::vector<Bytes> f; size_t have = 0; bool key = false; uint32_t ts = 0, first = 0, lastRx = 0, nacked = 0; int maxIdx = -1; };
  void deliver();
  std::function<void(Pkt, const void*, size_t)> send_; std::function<void(Frame&&)> out_;
  std::map<uint32_t, Asm> a_;
  uint32_t next_ = 1, newest_ = 0; bool wait_ = true; std::atomic<bool> force_{false};
  uint32_t born_ = 0, lastReq_ = 0, stuckSince_ = 0;
  std::map<uint32_t, uint32_t> holes_;              // frames not one packet of which has arrived → last request
  bool haveOwd_ = false; int32_t owdCur_ = 0, owdMin_ = 0, owdMinPrev_ = 0; uint32_t owdT_ = 0; bool fresh_ = false;
};
