#pragma once
#include "audio.h"
#include "handshake.h"
#include "media.h"
#include "signal.h"
#include "video.h"

struct Stats { uint32_t frames = 0, bytes = 0, rtt = 0, lost = 0, sway = 0 /* longest hold-up on the way, ms */; double decodeMs = 0; };

// Connection to the controlled PC, without any window. Reconnects by itself until stopped.
class Client {
public:
  Client(const Key& psk, std::vector<std::string> brokers) : psk_(psk), brokers_(std::move(brokers)) {}
  ~Client() { stop(); }
  void start();
  void stop();
  void sendMsg(const Bytes& m) { Lock l(sM_); if (s_ && s_->connected()) { s_->hot = nowMs(); s_->sendMsg(m); } }
  void sendPkt(Pkt t, const Bytes& b) { Lock l(sM_); if (s_ && s_->connected()) { s_->hot = nowMs(); s_->send(t, b.data(), b.size()); } }
  void setView(int w, int h) { view_ = (uint32_t)w << 16 | (uint32_t)h; sendView(); }
  void setCap(uint32_t bps) { cap_ = bps; }      // the most the picture may use; 0: whatever fits
  void setAudio(bool on) { audioOn_ = on; sendMsg({M_AUDIO, (uint8_t)on, 1 /* understands doubled packets */}); }
  bool playAudio = true;                          // false: receive only (tests)
  std::function<void(const int16_t*, uint32_t)> onSound;
  std::function<void(const float*, uint32_t, uint32_t, double)> onHeard;      // tests: replaces the speaker
  Stats takeStats();
  std::atomic<bool> relay{false};                 // a relay has answered: the internet works
  bool up() const { return up_; }
  void retry() { retry_.set(); }                  // after onEnded: call again
  void kick() { q_.set(); }                       // repaint
  // Any-thread callbacks; set before start()
  std::function<void(const std::wstring&)> onState;               // text to show while there is no picture; empty = connected
  std::function<void(const Bytes&)> onMsg;
  std::function<void()> onTick, onEnded;
  std::function<bool(Gpu&)> onGpu;                                 // decode thread: device ready
  std::function<void(Gpu&, ID3D11Texture2D*, UINT, UINT, UINT, uint32_t capTs)> onPicture;   // newest picture; null texture: repaint
private:
  void run();
  void decodeLoop();
  void sendView() { uint32_t v = view_; if (v) { Wr w; w.put<uint8_t>(M_VIEW).put((uint16_t)(v >> 16)).put((uint16_t)v); sendMsg(w.b); } }
  Key psk_; std::vector<std::string> brokers_;
  std::mutex sM_; std::shared_ptr<Session> s_; std::unique_ptr<VideoRx> rx_;
  std::mutex qM_; std::deque<Frame> fq_; Event q_; std::atomic<bool> flush_{false};
  std::atomic<bool> stop_{false}, up_{false}, needKey_{false}; Event stopEv_, retry_; std::thread th_, dec_;
  std::atomic<uint32_t> view_{0}, cap_{0}; std::atomic<bool> audioOn_{true};
  std::mutex stM_; Stats st_;
};

int runViewer(HINSTANCE inst, const Key& psk, std::vector<std::string> brokers);   // window; returns when closed
