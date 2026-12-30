#include "common.h"
#include <shlobj.h>
#include <mmsystem.h>
#include <cstdarg>
#include <cstdio>

static LARGE_INTEGER freq() { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f; }
double nowUs() {
  static const LARGE_INTEGER f = freq();
  LARGE_INTEGER c; QueryPerformanceCounter(&c);
  return (double)c.QuadPart * 1e6 / (double)f.QuadPart;
}
uint32_t nowMs() { return (uint32_t)(uint64_t)(nowUs() / 1000.0) + 1; }      // 0 is free to mean "never"

FastTimers::FastTimers() { timeBeginPeriod(1); }
FastTimers::~FastTimers() { timeEndPeriod(1); }

static std::mutex gLogM;
static std::wstring gLogPath;
void logOpen(const std::wstring& path) {
  Lock l(gLogM);
  gLogPath = path;
  WIN32_FILE_ATTRIBUTE_DATA a;
  if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a) && a.nFileSizeLow > 256 * 1024)
    MoveFileExW(path.c_str(), (path + L".old").c_str(), MOVEFILE_REPLACE_EXISTING);
}
void logf(const char* fmt, ...) {
  char b[1024];
  SYSTEMTIME t; GetLocalTime(&t);
  int n = snprintf(b, sizeof b, "%04d-%02d-%02d %02d:%02d:%02d.%03d ", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
  va_list v; va_start(v, fmt);
  int m = vsnprintf(b + n, sizeof b - n - 2, fmt, v);
  va_end(v);
  n = std::min<int>(n + std::max(m, 0), sizeof b - 3);
  b[n++] = '\r'; b[n++] = '\n';
  Lock l(gLogM);
#ifdef KARU_TEST
  fwrite(b, 1, n, stdout); fflush(stdout);
#endif
  if (gLogPath.empty()) return;
  HANDLE h = CreateFileW(gLogPath.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, 0, nullptr);
  if (h == INVALID_HANDLE_VALUE) return;
  DWORD w; WriteFile(h, b, n, &w, nullptr);
  CloseHandle(h);
}

std::wstring widen(const std::string& s) {
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
  std::wstring r(n, 0);
  MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), r.data(), n);
  return r;
}
std::string narrow(const std::wstring& s) {
  int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0, nullptr, nullptr);
  std::string r(n, 0);
  WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), r.data(), n, nullptr, nullptr);
  return r;
}
std::wstring dataDir() {
  wchar_t p[MAX_PATH];
  if (FAILED(SHGetFolderPathW(nullptr, CSIDL_COMMON_APPDATA, nullptr, 0, p))) return L"C:\\ProgramData\\KaruDesk";
  return std::wstring(p) + L"\\KaruDesk";
}
bool readFile(const std::wstring& path, Bytes& out) {
  HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  DWORD n = GetFileSize(h, nullptr), r = 0;
  bool ok = n < 1 << 20;
  if (ok) { out.resize(n); ok = ReadFile(h, out.data(), n, &r, nullptr) && r == n; }
  CloseHandle(h);
  return ok;
}
bool writeFile(const std::wstring& path, const void* p, size_t n) {
  HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  DWORD w = 0;
  bool ok = WriteFile(h, p, (DWORD)n, &w, nullptr) && w == n && FlushFileBuffers(h);
  CloseHandle(h);
  return ok;
}
