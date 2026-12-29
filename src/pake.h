#pragma once
#include "common.h"
// SPAKE2 on P-256 (RFC 9382): two PCs that share only a short number agree on a strong key.
// An eavesdropper learns nothing to try numbers against; someone actively guessing gets one try per exchange.
class Spake2 {
public:
  Spake2(bool clientA, const std::string& digits);                       // A = viewer, B = controlled PC
  Spake2(bool clientA, const std::string& a, const std::string& b, const Key& w, const Key& x) : a_(clientA), idA_(a), idB_(b), w_(w), x_(x) { make(); }   // RFC vectors
  Bytes msg;                                                             // 65 bytes to send
  bool finish(const Bytes& peerMsg);                                     // false: not a valid point
  Key confirmMine{}, confirmPeer{}, secret{};
private:
  void make();
  bool a_; std::string idA_, idB_; Key w_, x_;
};
bool sameKey(const Key& a, const Key& b);                                // constant time
