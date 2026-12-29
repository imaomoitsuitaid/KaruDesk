#include "service.h"
#include "guard.h"
#include "update.h"
#include <aclapi.h>
#include <sddl.h>
#include <shlobj.h>
#include <wtsapi32.h>

std::wstring selfPath() { wchar_t p[1024]; GetModuleFileNameW(nullptr, p, 1024); return p; }
std::wstring installedExe() {
  wchar_t p[MAX_PATH]; if (FAILED(SHGetFolderPathW(nullptr, CSIDL_PROGRAM_FILES, nullptr, 0, p))) return L"C:\\Program Files\\KaruDesk\\KaruDesk.exe";
  return std::wstring(p) + L"\\KaruDesk\\KaruDesk.exe";
}
static std::wstring keyPath() { return dataDir() + L"\\host.key"; }
static bool saveKey(const std::string& c) {               // a second copy, because losing it would lock every registered PC out
  std::wstring p = keyPath(), n = p + L".new"; Bytes b;
  if (!writeFile(n, c.data(), c.size()) || !MoveFileExW(n.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return false;
  writeFile(p + L".bak", c.data(), c.size()); return true;
}
static void mendKey() {
  std::string c; Bytes b; Key k; std::wstring bak = keyPath() + L".bak"; bool have = hostCode(c), spare = readFile(bak, b) && codeToKey(std::string(b.begin(), b.end()), k);
  if (have && !spare) writeFile(bak, c.data(), c.size());
  if (!have && spare) { logf("pairing key was damaged; restored"); saveKey(std::string(b.begin(), b.end())); }
}

struct Sc { SC_HANDLE h; ~Sc() { if (h) CloseServiceHandle(h); } operator SC_HANDLE() const { return h; } };
// However the program ends (Task Manager, a crash), Windows starts it again; only a proper stop or removal keeps it down
static void comeBack(SC_HANDLE s) {
  SC_ACTION a[3] = {{SC_ACTION_RESTART, 1000}, {SC_ACTION_RESTART, 1000}, {SC_ACTION_RESTART, 5000}}; SERVICE_FAILURE_ACTIONSW f{3600, nullptr, nullptr, 3, a};
  ChangeServiceConfig2W(s, SERVICE_CONFIG_FAILURE_ACTIONS, &f); SERVICE_FAILURE_ACTIONS_FLAG g{TRUE}; ChangeServiceConfig2W(s, SERVICE_CONFIG_FAILURE_ACTIONS_FLAG, &g);
}
// ---------------------------------------------------------------- the service: keeps one agent running on the console session
static SERVICE_STATUS_HANDLE gSt; static HANDLE gStop, gWake, gBusy;
static void report(DWORD s) {
  SERVICE_STATUS st{SERVICE_WIN32_OWN_PROCESS, s, s == SERVICE_RUNNING ? (DWORD)(SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN | SERVICE_ACCEPT_SESSIONCHANGE | SERVICE_ACCEPT_POWEREVENT) : 0, 0, 0, 0, 15000};
  SetServiceStatus(gSt, &st);
}
static DWORD WINAPI control(DWORD c, DWORD ty, LPVOID, LPVOID) {
  if (c == SERVICE_CONTROL_STOP || c == SERVICE_CONTROL_SHUTDOWN) { report(SERVICE_STOP_PENDING); SetEvent(gStop); }
  else if (c == SERVICE_CONTROL_SESSIONCHANGE) SetEvent(gWake);
  else if (c == SERVICE_CONTROL_POWEREVENT && ty == PBT_APMSUSPEND && gBusy && WaitForSingleObject(gBusy, 0) == WAIT_OBJECT_0) {
    static HANDLE t = CreateWaitableTimerW(nullptr, TRUE, nullptr); LARGE_INTEGER d; d.QuadPart = -600000000LL;      // sent to sleep by someone who is not here: wake up again in a minute
    if (t && SetWaitableTimer(t, &d, 0, nullptr, nullptr, TRUE)) logf("put to sleep from afar; waking in a minute");
  }
  return NO_ERROR;
}
static HANDLE spawnAgent(DWORD session, HANDLE job) {
  HANDLE t = nullptr, d = nullptr; PROCESS_INFORMATION pi{};
  if (OpenProcessToken(GetCurrentProcess(), TOKEN_ALL_ACCESS, &t) && DuplicateTokenEx(t, TOKEN_ALL_ACCESS, nullptr, SecurityImpersonation, TokenPrimary, &d) &&
      SetTokenInformation(d, TokenSessionId, &session, sizeof session)) {
    std::wstring exe = selfPath(), cmd = L"\"" + exe + L"\" --agent"; wchar_t desk[] = L"winsta0\\default";
    STARTUPINFOW si{}; si.cb = sizeof si; si.lpDesktop = desk;
    if (!CreateProcessAsUserW(d, exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED | CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) logf("agent start failed %lu", GetLastError());
  } else logf("agent token failed %lu", GetLastError());
  if (pi.hProcess) { AssignProcessToJobObject(job, pi.hProcess); ResumeThread(pi.hThread); CloseHandle(pi.hThread); }
  if (d) CloseHandle(d);
  if (t) CloseHandle(t);
  return pi.hProcess;
}
// Looks for a new version a minute after start, every six hours, and when a newer viewer has been here. Never while in use.
static void updater(HANDLE stop, HANDLE busy, HANDLE ask) {
  DWORD wait = 60000; HANDLE h[2] = {stop, ask};
  for (;;) {
    DWORD r = WaitForMultipleObjects(2, h, FALSE, wait); if (r == WAIT_OBJECT_0) return;
    wait = 6 * 3600 * 1000; Release rel; std::wstring f = dataDir() + L"\\KaruDesk-new.exe";
    if (!latestRelease(rel) || !newer(rel.version, KARU_VER) || fileVersion(selfPath() + L".bad") == rel.version /* tried, did not start */ || !downloadRelease(rel, f)) continue;
    while (WaitForSingleObject(busy, 0) == WAIT_OBJECT_0) if (WaitForSingleObject(stop, 5000) == WAIT_OBJECT_0) return;
    // How well does the present version do? The new one has to do at least as well.
    ensureGuard(); DWORD now = 0; int lvl = startGuard(L"--self-check", 90000, &now) ? (int)now - 10 : 0; if (lvl < 0) { wait = 1800000; continue; }
    DWORD base = std::max(1, lvl); RegSetKeyValueW(HKEY_LOCAL_MACHINE, L"Software\\KaruDesk", L"Baseline", REG_DWORD, &base, sizeof base);
    if (WaitForSingleObject(stop, 3000) == WAIT_OBJECT_0) return;
    if (WaitForSingleObject(busy, 0) == WAIT_OBJECT_0) { wait = 600000; continue; }
    logf("update to %s", rel.version.c_str()); startGuard(L"--finish-update", 0, nullptr);
  }
}
static void WINAPI svcMain(DWORD, LPWSTR*) {
  gStop = CreateEventW(nullptr, TRUE, FALSE, nullptr); gWake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  gSt = RegisterServiceCtrlHandlerExW(SVC, control, nullptr);
  if (!gSt) return;
  logOpen(dataDir() + L"\\log.txt"); logf("service %ls started", KARU_VERSION);
  report(SERVICE_RUNNING);
  { Sc m{OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)}; Sc s{m ? OpenServiceW(m, SVC, SERVICE_CHANGE_CONFIG | SERVICE_START) : nullptr}; if (s) comeBack(s); }     // installs made by older versions too
  PSECURITY_DESCRIPTOR sd = nullptr; ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;SY)(A;;0x100000;;;BA)" /* administrators may look */, SDDL_REVISION_1, &sd, nullptr);
  SECURITY_ATTRIBUTES sa{sizeof sa, sd, FALSE};
  HANDLE agentStop = CreateEventW(&sa, TRUE, FALSE, STOP_EVENT);
  HANDLE busy = CreateEventW(&sa, TRUE, FALSE, BUSY_EVENT), ask = CreateEventW(&sa, FALSE, FALSE, UPDATE_EVENT); gBusy = busy;
  HANDLE beat = CreateEventW(&sa, FALSE, FALSE, BEAT_EVENT), there = CreateEventW(&sa, FALSE, FALSE, ASK_EVENT), yes = CreateEventW(&sa, FALSE, FALSE, YES_EVENT);
  mendKey(); std::thread([] { SetupLock l(60000); if (l.ok) ensureGuard(); }).detach();
  std::thread up(updater, gStop, busy, ask);
  HANDLE job = CreateJobObjectW(nullptr, nullptr); JOBOBJECT_EXTENDED_LIMIT_INFORMATION ji{}; ji.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  SetInformationJobObject(job, JobObjectExtendedLimitInformation, &ji, sizeof ji);
  if (noSleep()) SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED);
  HANDLE agent = nullptr; DWORD sess = 0xFFFFFFFF; DWORD wait = 0; uint32_t began = 0; int fast = 0, silent = 0; uint32_t lastBeat = 0;
  auto end = [&] { if (!agent) return; SetEvent(agentStop); if (WaitForSingleObject(agent, 5000) != WAIT_OBJECT_0) TerminateProcess(agent, 1); CloseHandle(agent); agent = nullptr; ResetEvent(agentStop); ResetEvent(busy); };
  for (;;) {
    HANDLE h[5] = {gStop, gWake, there, beat, agent};
    DWORD r = WaitForMultipleObjects(agent ? 5 : 4, h, FALSE, agent ? 20000 : wait);
    if (r == WAIT_OBJECT_0) break;
    if (r == WAIT_OBJECT_0 + 3) { silent = 0; lastBeat = nowMs(); continue; }
    if (r == WAIT_OBJECT_0 + 2) { if (agent ? nowMs() - (lastBeat ? lastBeat : began) < 60000 : WTSGetActiveConsoleSessionId() == 0xFFFFFFFF || nowMs() - began < 60000) SetEvent(yes); continue; }
    if (agent && r == WAIT_TIMEOUT && ++silent >= 2) { logf("agent is stuck; starting a fresh one"); TerminateProcess(agent, 9); WaitForSingleObject(agent, 5000); silent = 0; continue; }
    if (r == WAIT_OBJECT_0 + 4) { DWORD c = 0; GetExitCodeProcess(agent, &c); logf("agent ended (%lu)", c); CloseHandle(agent); agent = nullptr; ResetEvent(busy); fast = nowMs() - began > 60000 ? 0 : fast + 1; wait = fast < 3 ? 500 : 5000; continue; }
    DWORD now = WTSGetActiveConsoleSessionId();
    if (agent && now != sess) end();
    if (!agent) { wait = 3000; if (now != 0xFFFFFFFF) { sess = now; began = nowMs(); silent = 0; lastBeat = 0; mendKey(); agent = spawnAgent(now, job); } }
  }
  end(); CloseHandle(job); up.join(); logf("service stopped"); report(SERVICE_STOPPED);
}
int serviceMain() { SERVICE_TABLE_ENTRYW t[] = {{(LPWSTR)SVC, svcMain}, {nullptr, nullptr}}; return StartServiceCtrlDispatcherW(t) ? 0 : 1; }

// ---------------------------------------------------------------- setup
bool serviceInstalled() { Sc m{OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)}; Sc s{m ? OpenServiceW(m, SVC, SERVICE_QUERY_STATUS) : nullptr}; return s.h; }
bool serviceRunning() { Sc m{OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)}; Sc s{m ? OpenServiceW(m, SVC, SERVICE_QUERY_STATUS) : nullptr}; SERVICE_STATUS st; return s && QueryServiceStatus(s, &st) && st.dwCurrentState == SERVICE_RUNNING; }
static void stopSvc(SC_HANDLE s) {
  SERVICE_STATUS st; ControlService(s, SERVICE_CONTROL_STOP, &st);
  for (int i = 0; i < 150 && QueryServiceStatus(s, &st) && st.dwCurrentState != SERVICE_STOPPED; i++) Sleep(100);
}
void serviceStop() { Sc m{OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)}; Sc s{m ? OpenServiceW(m, SVC, SERVICE_ALL_ACCESS) : nullptr}; if (!s) return;
  for (int i = 0; i < 4; i++) { stopSvc(s); SERVICE_STATUS st; if (!QueryServiceStatus(s, &st) || st.dwCurrentState == SERVICE_STOPPED) return; serviceKill(); Sleep(1500); }      // Windows restarts a killed one after a second; then it stops properly
}
bool serviceStart(int sec) {
  Sc m{OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)}; Sc s{m ? OpenServiceW(m, SVC, SERVICE_ALL_ACCESS) : nullptr}; if (!s) return false;
  for (int i = 0; i < sec * 2; i++) { if (i % 6 == 0) StartServiceW(s, 0, nullptr); Sleep(500); if (serviceRunning()) { Sleep(3000); if (serviceRunning()) return true; } }
  return false;
}
void serviceKill() {
  Sc m{OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)}; Sc s{m ? OpenServiceW(m, SVC, SERVICE_QUERY_STATUS) : nullptr}; SERVICE_STATUS_PROCESS p{}; DWORD n;
  if (!s || !QueryServiceStatusEx(s, SC_STATUS_PROCESS_INFO, (LPBYTE)&p, sizeof p, &n) || !p.dwProcessId) return;
  if (HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, p.dwProcessId)) { TerminateProcess(h, 9); WaitForSingleObject(h, 5000); CloseHandle(h); } Sleep(500);
}
int restartUpdated() {        // used only when updating from 1.1.x, which had no guard
  logOpen(dataDir() + L"\\log.txt");
  Sc m{OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)}; Sc s{m ? OpenServiceW(m, SVC, SERVICE_ALL_ACCESS) : nullptr}; if (!s) return 1;
  auto healthy = [&] { StartServiceW(s, 0, nullptr); for (int i = 0; i < 20; i++) { Sleep(1000); if (i > 6 && serviceRunning()) return true; } return false; };
  stopSvc(s); if (healthy()) return 0;
  logf("the new version did not start; going back"); stopSvc(s);
  std::wstring e = selfPath(); MoveFileExW(e.c_str(), (e + L".bad").c_str(), MOVEFILE_REPLACE_EXISTING); MoveFileExW((e + L".old").c_str(), e.c_str(), MOVEFILE_REPLACE_EXISTING); StartServiceW(s, 0, nullptr);
  return 1;
}
DWORD runSystem(const wchar_t* tool, const std::wstring& args) {     // by full path and without a window
  wchar_t sys[MAX_PATH]; GetSystemDirectoryW(sys, MAX_PATH); DWORD r = 1;
  std::wstring exe = std::wstring(sys) + L"\\" + tool, c = L"\"" + exe + L"\" " + args;
  STARTUPINFOW si{}; si.cb = sizeof si; PROCESS_INFORMATION pi;
  if (CreateProcessW(exe.c_str(), c.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) { WaitForSingleObject(pi.hProcess, 15000); GetExitCodeProcess(pi.hProcess, &r); CloseHandle(pi.hProcess); CloseHandle(pi.hThread); }
  return r;
}
static void run(const std::wstring& args) { runSystem(L"netsh.exe", args); }
static SC_HANDLE registerSvc(SC_HANDLE m) {
  std::wstring cmd = L"\"" + installedExe() + L"\" --service";
  SC_HANDLE s = CreateServiceW(m, SVC, L"KaruDesk リモートデスクトップ", SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL, cmd.c_str(), nullptr, nullptr, L"Tcpip\0Dnscache\0", nullptr, nullptr);
  if (!s) return nullptr;
  SERVICE_DESCRIPTIONW d{(LPWSTR)L"接続コードを知っている自分のPCからの遠隔操作を受け付けます。"}; ChangeServiceConfig2W(s, SERVICE_CONFIG_DESCRIPTION, &d); comeBack(s); return s;
}
bool serviceRepair() {
  Sc m{OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ALL_ACCESS)}; if (!m) return false; Sc s{OpenServiceW(m, SVC, SERVICE_ALL_ACCESS)};
  if (!s) { if (GetLastError() != ERROR_SERVICE_DOES_NOT_EXIST) return false; s.h = registerSvc(m); return s.h; }
  alignas(8) uint8_t b[8192]; DWORD n; auto q = (QUERY_SERVICE_CONFIGW*)b; if (!QueryServiceConfigW(s, q, sizeof b, &n) || q->dwStartType == SERVICE_AUTO_START) return false;
  return ChangeServiceConfigW(s, SERVICE_NO_CHANGE, SERVICE_AUTO_START, SERVICE_NO_CHANGE, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
}
static bool secureDir() {       // only SYSTEM and administrators may read the pairing code
  std::wstring d = dataDir();
  PSECURITY_DESCRIPTOR sd = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"O:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)", SDDL_REVISION_1, &sd, nullptr)) return false;
  SECURITY_ATTRIBUTES sa{sizeof sa, sd, FALSE}; bool ok = CreateDirectoryW(d.c_str(), &sa);
  if (!ok && GetLastError() == ERROR_ALREADY_EXISTS) {
    DWORD at = GetFileAttributesW(d.c_str());
    PSID o = nullptr; PACL a = nullptr; BOOL p, q; GetSecurityDescriptorOwner(sd, &o, &q); GetSecurityDescriptorDacl(sd, &p, &a, &q);
    ok = !(at & FILE_ATTRIBUTE_REPARSE_POINT) && SetNamedSecurityInfoW(d.data(), SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, o, nullptr, a, nullptr) == ERROR_SUCCESS;
  }
  LocalFree(sd);
  return ok;
}
bool hostCode(std::string& c) { Bytes b; Key k; if (!readFile(keyPath(), b)) return false; c.assign(b.begin(), b.end()); return codeToKey(c, k); }
bool noSleep() { DWORD v = 1, n = sizeof v; RegGetValueW(HKEY_LOCAL_MACHINE, L"Software\\KaruDesk", L"NoSleep", RRF_RT_REG_DWORD, nullptr, &v, &n); return v != 0; }

bool hostInstall(std::string& code, std::wstring& err) {
  if (!secureDir()) { err = L"設定フォルダーを作れませんでした。"; return false; }
  SetupLock lock(60000); if (!lock.ok) { err = L"更新の途中です。少し待ってから、もう一度押してください。"; return false; }
  std::string old; mendKey(); if (code.empty()) code = hostCode(old) ? old : newCode();
  Sc m{OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ALL_ACCESS)};
  if (!m) { err = L"管理者の許可が必要です。"; return false; }
  Sc s{OpenServiceW(m, SVC, SERVICE_ALL_ACCESS)};
  if (s) stopSvc(s);
  std::wstring exe = installedExe(), self = selfPath();
  if (_wcsicmp(exe.c_str(), self.c_str()) && !(s && newer(fileVersion(exe), KARU_VER))) {      // never put an older version over a newer one
    CreateDirectoryW(exe.substr(0, exe.rfind(L'\\')).c_str(), nullptr);
    if (!swapExe(exe, self)) { err = L"プログラムをコピーできませんでした。"; return false; }
  }
  if (!saveKey(code)) { err = L"コードを保存できませんでした。"; return false; }
  if (!s && !(s.h = registerSvc(m))) { err = L"常駐の登録に失敗しました。"; return false; }
  run(L"advfirewall firewall delete rule name=\"KaruDesk\"");
  run(L"advfirewall firewall add rule name=\"KaruDesk\" dir=in action=allow protocol=udp profile=any program=\"" + exe + L"\"");
  if (!StartServiceW(s, 0, nullptr) && GetLastError() != ERROR_SERVICE_ALREADY_RUNNING) { err = L"常駐を開始できませんでした。"; return false; }
  for (int i = 0; i < 100 && !serviceRunning(); i++) Sleep(100);
  if (!serviceRunning()) { err = L"常駐を開始できませんでした。"; return false; }
  return true;
}
void setNoSleep(bool on) {
  SetupLock lock(60000);
  DWORD v = on; RegSetKeyValueW(HKEY_LOCAL_MACHINE, L"Software\\KaruDesk", L"NoSleep", REG_DWORD, &v, sizeof v);
  Sc m{OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)}; Sc s{m ? OpenServiceW(m, SVC, SERVICE_ALL_ACCESS) : nullptr};
  if (s) { stopSvc(s); StartServiceW(s, 0, nullptr); }
}
void hostRemove() {
  SetupLock lock(60000); removeGuard();
  Sc m{OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ALL_ACCESS)}; Sc s{m ? OpenServiceW(m, SVC, SERVICE_ALL_ACCESS) : nullptr};
  if (s) { stopSvc(s); DeleteService(s); }
  run(L"advfirewall firewall delete rule name=\"KaruDesk\"");
  for (const wchar_t* x : {L"", L".bak", L".new"}) DeleteFileW((keyPath() + x).c_str());
  DeleteFileW((dataDir() + L"\\KaruDesk-new.exe").c_str()); DeleteFileW((dataDir() + L"\\log.txt").c_str()); DeleteFileW((dataDir() + L"\\log.txt.old").c_str()); RemoveDirectoryW(dataDir().c_str());
  RegDeleteTreeW(HKEY_LOCAL_MACHINE, L"Software\\KaruDesk");
  std::wstring e = installedExe(), d = e.substr(0, e.rfind(L'\\')); DeleteFileW((e + L".old").c_str()); DeleteFileW((e + L".bad").c_str());
  if (!DeleteFileW(e.c_str())) MoveFileExW(e.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
  if (!RemoveDirectoryW(d.c_str())) MoveFileExW(d.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
}
