#include "common.h"
#include <bcrypt.h>
#include <stdexcept>

static void ck(NTSTATUS s) { if (s < 0) throw std::runtime_error("CNG failure"); }

void randomBytes(void* p, size_t n) { ck(BCryptGenRandom(nullptr, (PUCHAR)p, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG)); }

static BCRYPT_ALG_HANDLE alg(const wchar_t* id, ULONG flags = 0) {
  BCRYPT_ALG_HANDLE h; ck(BCryptOpenAlgorithmProvider(&h, id, nullptr, flags)); return h;
}
Key hmac(const void* key, size_t kn, const void* data, size_t dn) {
  static BCRYPT_ALG_HANDLE a = alg(BCRYPT_SHA256_ALGORITHM, BCRYPT_ALG_HANDLE_HMAC_FLAG);
  BCRYPT_HASH_HANDLE h; Key out;
  ck(BCryptCreateHash(a, &h, nullptr, 0, (PUCHAR)key, (ULONG)kn, 0));
  NTSTATUS s = BCryptHashData(h, (PUCHAR)data, (ULONG)dn, 0);
  if (s >= 0) s = BCryptFinishHash(h, out.data(), 32, 0);
  BCryptDestroyHash(h);
  ck(s);
  return out;
}

static const char A32[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";  // Crockford
std::string newCode() {
  uint8_t r[25]; randomBytes(r, 25);
  std::string s;
  for (int i = 0; i < 25; i++) { if (i && i % 5 == 0) s += '-'; s += A32[r[i] & 31]; }
  return s;
}
bool codeToKey(const std::string& code, Key& out) {
  std::string n;
  for (char c : code) {
    if (c >= 'a' && c <= 'z') c -= 32;
    if (c == 'O') c = '0';
    if (c == 'I' || c == 'L') c = '1';
    if (c == '-' || c == ' ' || c == '\r' || c == '\n' || c == '\t') continue;
    if (!c || !strchr(A32, c)) return false;
    n += c;
  }
  if (n.size() != 25) return false;
  static const char L[] = "KaruDesk v1 pairing";
  out = hmac(L, sizeof L - 1, n.data(), n.size());
  return true;
}

void Gcm::init(const Key& key) {
  static BCRYPT_ALG_HANDLE a = [] {
    auto h = alg(BCRYPT_AES_ALGORITHM);
    ck(BCryptSetProperty(h, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_GCM, sizeof(BCRYPT_CHAIN_MODE_GCM), 0));
    return h;
  }();
  if (k_) BCryptDestroyKey(k_), k_ = nullptr;
  BCRYPT_KEY_HANDLE k;
  ck(BCryptGenerateSymmetricKey(a, &k, nullptr, 0, (PUCHAR)key.data(), 32, 0));
  k_ = k;
}
Gcm::~Gcm() { if (k_) BCryptDestroyKey(k_); }
bool Gcm::seal(const uint8_t nonce[12], const uint8_t* in, size_t n, uint8_t* out) {
  BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO i; BCRYPT_INIT_AUTH_MODE_INFO(i);
  i.pbNonce = (PUCHAR)nonce; i.cbNonce = 12; i.pbTag = out + n; i.cbTag = 16;
  ULONG w;
  return k_ && BCryptEncrypt(k_, (PUCHAR)in, (ULONG)n, &i, nullptr, 0, out, (ULONG)n, &w, 0) >= 0;
}
bool Gcm::open(const uint8_t nonce[12], const uint8_t* in, size_t n, uint8_t* out) {
  if (!k_ || n < 16) return false;
  n -= 16;
  BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO i; BCRYPT_INIT_AUTH_MODE_INFO(i);
  i.pbNonce = (PUCHAR)nonce; i.cbNonce = 12; i.pbTag = (PUCHAR)in + n; i.cbTag = 16;
  ULONG w;
  return BCryptDecrypt(k_, (PUCHAR)in, (ULONG)n, &i, nullptr, 0, out, (ULONG)n, &w, 0) >= 0;
}

static BCRYPT_ALG_HANDLE ecAlg() { static BCRYPT_ALG_HANDLE a = alg(BCRYPT_ECDH_P256_ALGORITHM); return a; }
Ecdh::Ecdh() {
  BCRYPT_KEY_HANDLE k;
  ck(BCryptGenerateKeyPair(ecAlg(), &k, 256, 0));
  k_ = k;
  ck(BCryptFinalizeKeyPair(k, 0));
  uint8_t b[128]; ULONG n;
  ck(BCryptExportKey(k, nullptr, BCRYPT_ECCPUBLIC_BLOB, b, sizeof b, &n, 0));
  if (n != sizeof(BCRYPT_ECCKEY_BLOB) + 64) throw std::runtime_error("ECC blob");
  pub.assign(b + sizeof(BCRYPT_ECCKEY_BLOB), b + n);
}
Ecdh::~Ecdh() { if (k_) BCryptDestroyKey(k_); }
bool Ecdh::agree(const uint8_t* peer, Key& out) {
  uint8_t b[sizeof(BCRYPT_ECCKEY_BLOB) + 64];
  BCRYPT_ECCKEY_BLOB h{BCRYPT_ECDH_PUBLIC_P256_MAGIC, 32};
  memcpy(b, &h, sizeof h); memcpy(b + sizeof h, peer, 64);
  BCRYPT_KEY_HANDLE pk; BCRYPT_SECRET_HANDLE s;
  if (BCryptImportKeyPair(ecAlg(), nullptr, BCRYPT_ECCPUBLIC_BLOB, &pk, b, sizeof b, 0) < 0) return false;
  bool ok = false;
  if (BCryptSecretAgreement(k_, pk, &s, 0) >= 0) {
    BCryptBuffer pb{sizeof(BCRYPT_SHA256_ALGORITHM), KDF_HASH_ALGORITHM, (PVOID)BCRYPT_SHA256_ALGORITHM};
    BCryptBufferDesc d{BCRYPTBUFFER_VERSION, 1, &pb};
    ULONG n = 0;
    ok = BCryptDeriveKey(s, BCRYPT_KDF_HASH, &d, out.data(), 32, &n, 0) >= 0 && n == 32;
    BCryptDestroySecret(s);
  }
  BCryptDestroyKey(pk);
  return ok;
}

static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
std::string b64(const Bytes& b) {
  std::string s; uint32_t acc = 0; int bits = 0;
  for (uint8_t c : b) { acc = acc << 8 | c; bits += 8; while (bits >= 6) { bits -= 6; s += B64[acc >> bits & 63]; } }
  if (bits) s += B64[acc << (6 - bits) & 63];
  return s;
}
bool unb64(const std::string& s, Bytes& out) {
  out.clear(); uint32_t acc = 0; int bits = 0;
  for (char c : s) {
    const char* q = c ? strchr(B64, c) : nullptr;
    if (!q) return false;
    acc = acc << 6 | (uint32_t)(q - B64); bits += 6;
    if (bits >= 8) { bits -= 8; out.push_back((uint8_t)(acc >> bits)); }
  }
  return true;
}
