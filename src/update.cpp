#include "update.h"
#include <bcrypt.h>
#include <winhttp.h>

static bool ver(const std::string& s, int v[3]) { char c = 0; return s.size() < 20 && sscanf(s.c_str(), "%d.%d.%d%c", &v[0], &v[1], &v[2], &c) == 3 && v[0] >= 0 && v[1] >= 0 && v[2] >= 0; }
bool newer(const std::string& a, const std::string& b) { int x[3], y[3]; if (!ver(a, x) || !ver(b, y)) return false; return std::lexicographical_compare(y, y + 3, x, x + 3); }
static std::string field(const std::string& j, const char* key, size_t from) {
  size_t a = j.find(std::string("\"") + key + "\"", from); if (a == std::string::npos) return "";
  a = j.find_first_not_of(" :\t\r\n", a + strlen(key) + 2); if (a == std::string::npos || j[a] != '"') return "";
  size_t z = j.find('"', a + 1); return z == std::string::npos ? "" : j.substr(a + 1, z - a - 1);
}
bool parseRelease(const std::string& j, Release& r) {
  std::string t = field(j, "tag_name", 0); int v[3]; if (t.size() < 6 || t[0] != 'v' || !ver(t.substr(1), v)) return false;
  size_t as = j.find("\"assets\""), n = std::string::npos; if (as == std::string::npos) return false;
  for (size_t p = as; (p = j.find("\"name\"", p)) != std::string::npos; p++) if (field(j, "name", p) == "KaruDesk.exe") { n = p; break; }
  if (n == std::string::npos) return false;
  std::string d = field(j, "digest", n); if (d.size() != 71 || d.compare(0, 7, "sha256:") || d.find_first_not_of("0123456789abcdef", 7) != std::string::npos) return false;
  r = {t.substr(1), d.substr(7)}; return true;
}
static bool get(const wchar_t* host, const std::wstring& path, size_t cap, Bytes& out) {
  HINTERNET s = WinHttpOpen(L"KaruDesk", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0), c = nullptr, r = nullptr; bool ok = false; out.clear();
  if (s) { WinHttpSetTimeouts(s, 10000, 10000, 15000, 30000); c = WinHttpConnect(s, host, 443, 0); }
  if (c) r = WinHttpOpenRequest(c, L"GET", path.c_str(), nullptr, nullptr, nullptr, WINHTTP_FLAG_SECURE);      // redirects to plain http are refused by default
  if (r && WinHttpSendRequest(r, L"Accept: */*\r\n", (DWORD)-1, nullptr, 0, 0, 0) && WinHttpReceiveResponse(r, nullptr)) {
    DWORD st = 0, n = sizeof st; WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &st, &n, nullptr);
    uint8_t b[16384]; ok = st == 200;
    while (ok) { if (!WinHttpReadData(r, b, sizeof b, &n)) ok = false; if (!ok || !n) break; out.insert(out.end(), b, b + n); if (out.size() > cap) ok = false; }
  }
  for (HINTERNET h : {r, c, s}) if (h) WinHttpCloseHandle(h);
  return ok;
}
bool latestRelease(Release& r) { Bytes b; return get(L"api.github.com", L"/repos/imaomoitsuitaid/KaruDesk/releases/latest", 1 << 20, b) && parseRelease(std::string(b.begin(), b.end()), r); }
static std::string sha(const Bytes& d) {
  BCRYPT_ALG_HANDLE a; BCRYPT_HASH_HANDLE h; uint8_t o[32] = {}; std::string s;
  if (BCryptOpenAlgorithmProvider(&a, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) return s;
  if (BCryptCreateHash(a, &h, nullptr, 0, nullptr, 0, 0) >= 0) { if (BCryptHashData(h, (PUCHAR)d.data(), (ULONG)d.size(), 0) >= 0 && BCryptFinishHash(h, o, 32, 0) >= 0) for (uint8_t x : o) { char t[3]; snprintf(t, 3, "%02x", x); s += t; } BCryptDestroyHash(h); }
  BCryptCloseAlgorithmProvider(a, 0); return s;
}
std::string fileVersion(const std::wstring& p) {
  DWORD z, n = GetFileVersionInfoSizeW(p.c_str(), &z); if (!n) return ""; Bytes b(n); VS_FIXEDFILEINFO* f; UINT l; char s[64];
  if (!GetFileVersionInfoW(p.c_str(), 0, n, b.data()) || !VerQueryValueW(b.data(), L"\\", (void**)&f, &l)) return "";
  snprintf(s, sizeof s, "%u.%u.%u", HIWORD(f->dwFileVersionMS), LOWORD(f->dwFileVersionMS), HIWORD(f->dwFileVersionLS)); return s;
}
bool downloadRelease(const Release& r, const std::wstring& to) {
  Bytes b; if (!get(L"github.com", L"/imaomoitsuitaid/KaruDesk/releases/download/v" + widen(r.version) + L"/KaruDesk.exe", 20 << 20, b)) { logf("update: download failed"); return false; }
  if (sha(b) != r.sha256) { logf("update: checksum does not match"); return false; }
  DeleteFileW(to.c_str()); if (!writeFile(to, b.data(), b.size())) return false;
  if (fileVersion(to) != r.version) { logf("update: wrong version inside"); DeleteFileW(to.c_str()); return false; }
  return true;
}
bool swapIn(const std::wstring& n, const std::wstring& t) {
  MoveFileExW(t.c_str(), (t + L".old").c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);      // a running program can be renamed, not overwritten
  if (MoveFileExW(n.c_str(), t.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
  logf("replace failed %lu", GetLastError()); MoveFileExW((t + L".old").c_str(), t.c_str(), 0); return false;
}
bool swapExe(const std::wstring& t, const std::wstring& fresh) { std::wstring n = t + L".new"; return CopyFileW(fresh.c_str(), n.c_str(), FALSE) && fileVersion(n) == fileVersion(fresh) && swapIn(n, t); }
