#pragma once
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <array>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "version.h"          // written by make from VERSION
#define KARU_W2(x) L##x
#define KARU_W(x) KARU_W2(x)
#define KARU_VERSION KARU_W(KARU_VER)
#define APP_NAME L"KaruDesk"

using Bytes = std::vector<uint8_t>;
using Lock = std::lock_guard<std::mutex>;

// ---- util.cpp
uint32_t nowMs();                 // monotonic, milliseconds
double nowUs();                   // monotonic, microseconds
struct FastTimers { FastTimers(); ~FastTimers(); };      // while one exists, short waits end when they should: Windows otherwise wakes a program only every 15.6 ms
void logOpen(const std::wstring& path);
void logf(const char* fmt, ...);
std::wstring widen(const std::string& s);
std::string narrow(const std::wstring& s);
std::wstring dataDir();           // %ProgramData%\KaruDesk
bool readFile(const std::wstring& path, Bytes& out);
bool writeFile(const std::wstring& path, const void* p, size_t n);

struct Event {                    // auto-reset event
  HANDLE h = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  ~Event() { CloseHandle(h); }
  void set() { SetEvent(h); }
  bool wait(DWORD ms) { return WaitForSingleObject(h, ms) == WAIT_OBJECT_0; }
};

// Bounds-checked little-endian reader / writer. A short read clears ok and yields zeros.
struct Rd {
  const uint8_t* p; size_t n; bool ok = true;
  Rd(const uint8_t* p_, size_t n_) : p(p_), n(n_) {}
  explicit Rd(const Bytes& b) : p(b.data()), n(b.size()) {}
  template <class T> T get() {
    T v{};
    if (n < sizeof(T)) { ok = false; n = 0; return v; }
    memcpy(&v, p, sizeof(T)); p += sizeof(T); n -= sizeof(T); return v;
  }
  const uint8_t* take(size_t k) {
    if (n < k) { ok = false; n = 0; return nullptr; }
    auto r = p; p += k; n -= k; return r;
  }
};
struct Wr {
  Bytes b;
  template <class T> Wr& put(T v) { auto q = (const uint8_t*)&v; b.insert(b.end(), q, q + sizeof(T)); return *this; }
  Wr& raw(const void* p, size_t n) { auto q = (const uint8_t*)p; b.insert(b.end(), q, q + n); return *this; }
};

// ---- crypto.cpp
void randomBytes(void* p, size_t n);
using Key = std::array<uint8_t, 32>;
Key hmac(const void* key, size_t kn, const void* data, size_t dn);
inline Key derive(const Key& k, const std::string& label) { return hmac(k.data(), 32, label.data(), label.size()); }
std::string newCode();                                  // XXXXX-XXXXX-XXXXX-XXXXX-XXXXX (125 bits)
bool codeToKey(const std::string& code, Key& out);      // false when the code is malformed
class Gcm {
  void* k_ = nullptr;
public:
  ~Gcm();
  void init(const Key& key);
  // out must hold n+16 bytes
  bool seal(const uint8_t nonce[12], const uint8_t* in, size_t n, uint8_t* out);
  bool open(const uint8_t nonce[12], const uint8_t* in, size_t n, uint8_t* out);  // n includes the tag
};
class Ecdh {
  void* k_ = nullptr;
public:
  Bytes pub;                                            // 64 bytes, P-256 X|Y
  Ecdh();
  ~Ecdh();
  bool agree(const uint8_t* peerPub64, Key& out);
};
std::string b64(const Bytes& b);                        // URL-safe, no padding
bool unb64(const std::string& s, Bytes& out);
