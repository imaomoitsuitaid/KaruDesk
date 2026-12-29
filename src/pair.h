#pragma once
#include "common.h"
// First-time pairing with an 8-digit number that is valid once, for ten minutes, while the settings window is open.
class PairHost {
public:
  PairHost(std::string longCode, std::function<void(const std::string& digits, bool paired)> onChange, std::vector<std::string> brokers = {});
  ~PairHost();
private:
  void run();
  std::string code_; std::function<void(const std::string&, bool)> fn_; std::vector<std::string> br_;
  std::atomic<bool> stop_{false}; Event ev_; std::mutex m_; std::deque<Bytes> q_; std::thread th_;
};
enum class PairResult { ok, notFound, wrong, offline, cancelled };
bool pairDigits(const std::string& s, std::string& digits);              // "1234 5678" → 8 digits
PairResult pairClient(const std::string& digits, std::string& longCode, std::atomic<bool>& cancel, std::vector<std::string> brokers = {}, uint32_t ms = 25000);
