#pragma once
#include "common.h"
// Rendezvous: how the two PCs find each other. Small encrypted notes go through public relays
// (MQTT over WebSocket, ntfy). The relays see neither the pairing code nor any addresses.
class Signal {
public:
  using Fn = std::function<void(const Bytes&)>;
  // brokers: optional list of URLs replacing the built-in ones (tests)
  Signal(const Key& psk, bool host, Fn onMsg, std::vector<std::string> brokers = {});
  ~Signal();
  void publish(const Bytes& msg);
  int probe();                    // sends a note to our own address through the MQTT relays; returns how many took it
  int connected() const { return up_; }
private:
  struct Chan;
  void run(Chan* c);
  void incoming(const std::string& text);
  Gcm gcm_; std::mutex gcmM_;
  std::string sub_, pub_;
  Fn fn_;
  std::vector<std::unique_ptr<Chan>> ch_;
  std::vector<std::thread> th_;
  std::atomic<bool> stop_{false};
  std::atomic<int> up_{0};
  HANDLE stopEv_;
};
