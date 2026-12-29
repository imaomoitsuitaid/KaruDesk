#pragma once
#include "net.h"
// Sound of the controlled PC: whatever Windows is playing, as plain 16-bit stereo. No codec: no added delay, no CPU,
// about 1.5 Mbps while something is audible and nothing in silence.
constexpr uint32_t AFRAMES = 240;        // per packet (5 ms at 48 kHz)

class AudioTx {      // host: loopback capture on its own thread
public:
  explicit AudioTx(std::function<void(const Bytes&)> send) : send_(std::move(send)) { th_ = std::thread([this] { loop(); }); }
  ~AudioTx() { stop_ = true; th_.join(); }
  void onNack(const uint8_t* p, size_t n);
  std::atomic<bool> twice{false};         // send everything a second time 10 ms later, so that a lost packet costs no round trip
private:
  void loop();
  bool capture();                         // until the device goes away
  void feed(const int16_t* s, uint32_t frames, uint32_t rate);
  std::function<void(const Bytes&)> send_; std::atomic<bool> stop_{false}; std::thread th_;
  std::mutex m_; std::map<uint32_t, Bytes> sent_; uint32_t seq_ = 0, quiet_ = 1000; std::vector<int16_t> acc_; uint32_t rate_ = 0;
};

// Client: puts packets back in order and holds them just long enough. How long is measured: the spread of the arrival
// times over the last seconds. The playback speed is trimmed by a fraction of a percent to stay there.
class Jitter {
public:
  void put(uint32_t seq, const int16_t* s, double t);           // AFRAMES stereo frames, arrival time in ms
  void read(int16_t* out, uint32_t frames, double t);           // always fills
  std::vector<uint32_t> missing(double t);            // packets worth asking for again, once each
  void reset();
  void setRate(uint32_t r) { ms_ = AFRAMES * 1000.0 / r; }
  void setBlock(double ms) { block_ = ms; }           // how much the player takes at a time
  double trim() const { return trim_; }               // play this much faster (+) or slower (-)
  double hold() const { return hold_; }               // wanted delay, ms
  double delay() const { return delay_; }             // present delay, ms
  uint32_t cuts = 0, hidden = 0, dry = 0;                       // concealed packets, times it ran empty
private:
  bool pull(double t); void measure(double t);
  using P = std::array<int16_t, AFRAMES * 2>;
  std::map<uint32_t, P> q_; std::set<uint32_t> asked_, lost_; uint32_t next_ = 0, top_ = 0; bool play_ = false, any_ = false;
  std::deque<std::pair<double, double>> late_;        // arrival time, arrival minus place in the stream
  double ms_ = 5, block_ = 10, base_ = 0, hold_ = 25, delay_ = 0, trim_ = 0, lastPut_ = 0, lastM_ = 0, floor_ = 0; int gap_ = 0;
  P cur_{}, last_{}; uint32_t pos_ = AFRAMES, fade_ = 0;
};

class AudioRx {      // client: jitter buffer + playback
public:
  explicit AudioRx(std::function<void(const Bytes&)> nack, bool play = true, std::function<void(AudioRx&)> prepare = {});
  ~AudioRx();
  void onPacket(const uint8_t* p, size_t n);
  void tick();                                        // net thread, every few ms
  std::atomic<uint32_t> packets{0};
  bool silent = false;                                // tests: play zeros, but tell when each sound would have been heard
  std::function<void(const float*, uint32_t, uint32_t rate, double queuedMs)> heard;
  double delay() { Lock l(m_); return j_.delay(); }   // ms held back
  std::function<void(const int16_t*, uint32_t)> tap;  // tests
private:
  void loop(); bool render();
  std::function<void(const Bytes&)> nack_; std::mutex m_; Jitter j_; std::atomic<uint32_t> rate_{0}, lastRx_{0};
  std::atomic<bool> stop_{false}; Event ev_; std::thread th_;
};
void blips(int secs, std::function<void(double)> at, uint32_t firstMs = 500);      // tests
