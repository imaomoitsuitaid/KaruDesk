#pragma once
#include "net.h"
// The two notes exchanged through the rendezvous (already encrypted with the pairing key)
struct Hello {
  Bytes nonce, pub; Cands cands;
  Bytes build() const { Wr w; w.put<uint8_t>(1).put<uint8_t>(1).raw(nonce.data(), 16).raw(pub.data(), 64); putCands(w, cands); return w.b; }
  bool parse(const Bytes& b, uint8_t kind = 1) {
    Rd r(b); if (r.get<uint8_t>() != 1 || r.get<uint8_t>() != kind) return false;
    auto n = r.take(16), p = r.take(64); if (!n || !p) return false;
    nonce.assign(n, n + 16); pub.assign(p, p + 64); cands = getCands(r); return r.ok;
  }
};
struct Answer : Hello {
  Bytes build() const { Bytes b = Hello::build(); b[1] = 2; return b; }
  bool parse(const Bytes& b) { return Hello::parse(b, 2); }
};
bool clipGet(HWND h, std::wstring& s);
void clipSet(HWND h, const std::wstring& s);
Bytes clipMsg(const std::wstring& s);
