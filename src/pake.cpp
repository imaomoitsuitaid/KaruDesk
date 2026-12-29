#include "pake.h"
#include <bcrypt.h>
#include <stdexcept>

// ---- 256-bit arithmetic, little-endian 32-bit limbs
using U = std::array<uint32_t, 8>;
static U hex(const char* s) { U r{}; for (int i = 0; i < 64; i++) { char c = s[i]; uint32_t v = c <= '9' ? c - '0' : c - 'a' + 10; r[(63 - i) / 8] |= v << ((63 - i) % 8 * 4); } return r; }
static U fromBE(const uint8_t* p) { U r{}; for (int i = 0; i < 32; i++) r[(31 - i) / 4] |= (uint32_t)p[i] << ((31 - i) % 4 * 8); return r; }
static void toBE(const U& a, uint8_t* p) { for (int i = 0; i < 32; i++) p[i] = (uint8_t)(a[(31 - i) / 4] >> ((31 - i) % 4 * 8)); }
static uint32_t add(U& r, const U& a, const U& b) { uint64_t c = 0; for (int i = 0; i < 8; i++) { c += (uint64_t)a[i] + b[i]; r[i] = (uint32_t)c; c >>= 32; } return (uint32_t)c; }
static uint32_t sub(U& r, const U& a, const U& b) { int64_t c = 0; for (int i = 0; i < 8; i++) { c += (int64_t)a[i] - b[i]; r[i] = (uint32_t)c; c >>= 32; } return (uint32_t)(c & 1); }
static U pick(uint32_t c, const U& a, const U& b) { U r; uint32_t m = 0u - (c & 1); for (int i = 0; i < 8; i++) r[i] = (a[i] & m) | (b[i] & ~m); return r; }
static bool zero(const U& a) { uint32_t x = 0; for (uint32_t v : a) x |= v; return !x; }

static const U P = hex("ffffffff00000001000000000000000000000000ffffffffffffffffffffffff"), Q = hex("ffffffff00000000ffffffffffffffffbce6faada7179e84f3b9cac2fc632551"),
  B = hex("5ac635d8aa3a93e7b3ebbd55769886bc651d06b0cc53b0f63bce3c3e27d2604b");

static U addm(const U& a, const U& b) { U r, t; uint32_t c = add(r, a, b), w = sub(t, r, P); return pick(c | (w ^ 1), t, r); }
static U subm(const U& a, const U& b) { U r, t; uint32_t w = sub(r, a, b); add(t, r, P); return pick(w, t, r); }
// Montgomery product; -P^-1 mod 2^32 is 1 for this prime
static U mont(const U& a, const U& b) {
  uint32_t t[10] = {};
  for (int i = 0; i < 8; i++) {
    uint64_t c = 0; for (int j = 0; j < 8; j++) { c += (uint64_t)a[j] * b[i] + t[j]; t[j] = (uint32_t)c; c >>= 32; } c += t[8]; t[8] = (uint32_t)c; t[9] = (uint32_t)(c >> 32);
    uint32_t m = t[0]; c = ((uint64_t)m * P[0] + t[0]) >> 32; for (int j = 1; j < 8; j++) { c += (uint64_t)m * P[j] + t[j]; t[j - 1] = (uint32_t)c; c >>= 32; } c += t[8]; t[7] = (uint32_t)c; t[8] = t[9] + (uint32_t)(c >> 32);
  }
  U r, s; for (int i = 0; i < 8; i++) r[i] = t[i];
  uint32_t w = sub(s, r, P); return pick(t[8] | (w ^ 1), s, r);
}
static const U& R2() { static const U r = [] { U x{1}; for (int i = 0; i < 512; i++) x = addm(x, x); return x; }(); return r; }
static U enter(const U& a) { return mont(a, R2()); }
static U leave(const U& a) { return mont(a, U{1}); }
static U powm(const U& a, const U& e) { U r = enter(U{1}); for (int i = 255; i >= 0; i--) { r = mont(r, r); r = pick(e[i / 32] >> (i % 32), mont(r, a), r); } return r; }
static U invm(const U& a) { U e; sub(e, P, U{2}); return powm(a, e); }

// ---- points: homogeneous coordinates with the complete formulas of Renes–Costello–Batina (a = -3), so no special cases
struct Pt { U x, y, z; };
static Pt addp(const Pt& p, const Pt& q) {
  static const U b = enter(B);
  U t0 = mont(p.x, q.x), t1 = mont(p.y, q.y), t2 = mont(p.z, q.z), t3 = mont(addm(p.x, p.y), addm(q.x, q.y)); t3 = subm(t3, addm(t0, t1));
  U t4 = mont(addm(p.y, p.z), addm(q.y, q.z)); t4 = subm(t4, addm(t1, t2));
  U y3 = mont(addm(p.x, p.z), addm(q.x, q.z)); y3 = subm(y3, addm(t0, t2));
  U z3 = mont(b, t2), x3 = subm(y3, z3); z3 = addm(x3, x3); x3 = addm(x3, z3); z3 = subm(t1, x3); x3 = addm(t1, x3);
  y3 = mont(b, y3); U s = addm(t2, t2); t2 = addm(s, t2); y3 = subm(subm(y3, t2), t0); s = addm(y3, y3); y3 = addm(s, y3);
  s = addm(t0, t0); t0 = addm(s, t0); t0 = subm(t0, t2);
  U u = mont(t4, y3), v = mont(t0, y3); y3 = addm(mont(x3, z3), v); x3 = subm(mont(t3, x3), u); z3 = addm(mont(t4, z3), mont(t3, t0));
  return {x3, y3, z3};
}
static Pt inf() { return {U{}, enter(U{1}), U{}}; }
static Pt mul(const U& k, const Pt& p) {
  Pt r = inf(); for (int i = 255; i >= 0; i--) { r = addp(r, r); Pt s = addp(r, p); uint32_t c = k[i / 32] >> (i % 32); r = {pick(c, s.x, r.x), pick(c, s.y, r.y), pick(c, s.z, r.z)}; } return r;
}
static Pt neg(const Pt& p) { return {p.x, subm(U{}, p.y), p.z}; }
static U rhs(const U& x) { U t = mont(mont(x, x), x), x3 = addm(addm(x, x), x); return addm(subm(t, x3), enter(B)); }
static Pt known(const char* x, int odd) {      // decompress a constant
  U X = enter(hex(x)), e, y, p1; add(p1, P, U{1}); for (int i = 0; i < 8; i++) e[i] = p1[i] >> 2 | (i < 7 ? p1[i + 1] << 30 : 0);      // (p+1)/4
  y = powm(rhs(X), e); if ((int)(leave(y)[0] & 1) != odd) y = subm(U{}, y);
  return {X, y, enter(U{1})};
}
static Bytes pack(const Pt& p) { U i = invm(p.z); Bytes r(65); r[0] = 4; toBE(leave(mont(p.x, i)), &r[1]); toBE(leave(mont(p.y, i)), &r[33]); return r; }
static bool unpack(const Bytes& b, Pt& p) {
  if (b.size() != 65 || b[0] != 4) return false;
  U x = fromBE(&b[1]), y = fromBE(&b[33]), t; if (!sub(t, x, P) || !sub(t, y, P)) return false;
  p = {enter(x), enter(y), enter(U{1})}; return mont(p.y, p.y) == rhs(p.x);
}
static const Pt& G() { static const Pt g{enter(hex("6b17d1f2e12c4247f8bce6e563a440f277037d812deb33a0f4a13945d898c296")), enter(hex("4fe342e2fe1a7f9b8ee7eb4a7c0f9e162bce33576b315ececbb6406837bf51f5")), enter(U{1})}; return g; }
static const Pt& M() { static const Pt m = known("886e2f97ace46e55ba9dd7242579f2993b64e16ef3dcab95afd497333d8fa12f", 0); return m; }
static const Pt& N() { static const Pt n = known("d8bbd6c639c62937b04d997f38c3770719c629d7014d49a24b4f98baa1292b49", 1); return n; }

static Key sha(const Bytes& d) {
  BCRYPT_ALG_HANDLE a; Key r; BCRYPT_HASH_HANDLE h;
  if (BCryptOpenAlgorithmProvider(&a, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) throw std::runtime_error("CNG");
  bool ok = BCryptCreateHash(a, &h, nullptr, 0, nullptr, 0, 0) >= 0 && BCryptHashData(h, (PUCHAR)d.data(), (ULONG)d.size(), 0) >= 0 && BCryptFinishHash(h, r.data(), 32, 0) >= 0;
  BCryptDestroyHash(h); BCryptCloseAlgorithmProvider(a, 0); if (!ok) throw std::runtime_error("CNG"); return r;
}
bool sameKey(const Key& a, const Key& b) { uint8_t x = 0; for (int i = 0; i < 32; i++) x |= a[i] ^ b[i]; return !x; }

Spake2::Spake2(bool a, const std::string& digits) : a_(a), idA_("KaruDesk viewer"), idB_("KaruDesk host") {
  static const char salt[] = "KaruDesk pairing v1"; BCRYPT_ALG_HANDLE h;
  if (BCryptOpenAlgorithmProvider(&h, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG) < 0 || BCryptDeriveKeyPBKDF2(h, (PUCHAR)digits.data(), (ULONG)digits.size(), (PUCHAR)salt, sizeof salt - 1, 200000, w_.data(), 32, 0) < 0) throw std::runtime_error("CNG");
  BCryptCloseAlgorithmProvider(h, 0);
  auto reduce = [](Key& k) { U v = fromBE(k.data()), t; uint32_t b = sub(t, v, Q); toBE(pick(b, v, t), k.data()); };
  reduce(w_); do { randomBytes(x_.data(), 32); reduce(x_); } while (zero(fromBE(x_.data())));
  make();
}
void Spake2::make() { msg = pack(addp(mul(fromBE(w_.data()), a_ ? M() : N()), mul(fromBE(x_.data()), G()))); }
bool Spake2::finish(const Bytes& peer) {
  Pt p; if (!unpack(peer, p)) return false;
  Pt k = mul(fromBE(x_.data()), addp(p, neg(mul(fromBE(w_.data()), a_ ? N() : M()))));
  if (zero(k.z)) return false;
  Bytes tt, K = pack(k); auto put = [&](const void* d, uint64_t n) { auto l = (uint8_t*)&n; tt.insert(tt.end(), l, l + 8); tt.insert(tt.end(), (const uint8_t*)d, (const uint8_t*)d + n); };
  const Bytes &A = a_ ? msg : peer, &B_ = a_ ? peer : msg;
  put(idA_.data(), idA_.size()); put(idB_.data(), idB_.size()); put(A.data(), 65); put(B_.data(), 65); put(K.data(), 65); put(w_.data(), 32);
  Key h = sha(tt), z{}, prk = hmac(z.data(), 32, h.data() + 16, 16); static const char info[] = "ConfirmationKeys\x01"; Key c = hmac(prk.data(), 32, info, sizeof info - 1);
  Key ca = hmac(c.data(), 16, tt.data(), tt.size()), cb = hmac(c.data() + 16, 16, tt.data(), tt.size());
  confirmMine = a_ ? ca : cb; confirmPeer = a_ ? cb : ca; secret = hmac(h.data(), 16, "KaruDesk pairing key", 20);
  return true;
}
