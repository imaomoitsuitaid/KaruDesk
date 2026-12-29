#include "guard.h"
#include "client.h"
#include "service.h"
#include "update.h"
#include <sddl.h>

static const wchar_t* TASK = L"KaruDeskGuard";
static const wchar_t* REG = L"Software\\KaruDesk";
static DWORD reg(const wchar_t* n, DWORD d) { DWORD v = d, z = sizeof v; if (RegGetValueW(HKEY_LOCAL_MACHINE, REG, n, RRF_RT_REG_DWORD, nullptr, &v, &z)) v = d; return v; }
static void setReg(const wchar_t* n, DWORD v) { RegSetKeyValueW(HKEY_LOCAL_MACHINE, REG, n, REG_DWORD, &v, sizeof v); }
std::wstring guardExe() { std::wstring e = installedExe(); return e.substr(0, e.rfind(L'\\')) + L"\\KaruGuard.exe"; }

SetupLock::SetupLock(DWORD ms) {
  PSECURITY_DESCRIPTOR sd = nullptr; ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;SY)(A;;GA;;;BA)", SDDL_REVISION_1, &sd, nullptr); SECURITY_ATTRIBUTES sa{sizeof sa, sd, FALSE};
  h = CreateMutexW(&sa, FALSE, L"Global\\KaruDeskSetup"); LocalFree(sd); DWORD r = h ? WaitForSingleObject(h, ms) : WAIT_FAILED; ok = r == WAIT_OBJECT_0 || r == WAIT_ABANDONED;
}
SetupLock::~SetupLock() { if (ok) ReleaseMutex(h); if (h) CloseHandle(h); }

// Copies first and renames last, so that a power cut never leaves a missing or half-written program
static bool place(const std::wstring& from, const std::wstring& to) {
  std::wstring n = to + L".new"; if (!CopyFileW(from.c_str(), n.c_str(), FALSE)) { logf("copy failed %lu", GetLastError()); return false; }
  HANDLE h = CreateFileW(n.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr); if (h != INVALID_HANDLE_VALUE) { FlushFileBuffers(h); CloseHandle(h); }
  if (fileVersion(n).empty() || fileVersion(n) != fileVersion(from)) return false;
  return swapIn(n, to);
}
void ensureGuard() {
  std::wstring g = guardExe(), s = selfPath(); if (_wcsicmp(g.c_str(), s.c_str()) && fileVersion(g).empty()) place(s, g);
  std::wstring x = L"\xFEFF<?xml version=\"1.0\" encoding=\"UTF-16\"?><Task version=\"1.2\" xmlns=\"http://schemas.microsoft.com/windows/2004/02/mit/task\"><RegistrationInfo><Description>KaruDesk が受け付けられる状態かを5分ごとに確かめ、だめなら直します。</Description></RegistrationInfo>"
    L"<Triggers><BootTrigger><Enabled>true</Enabled><Delay>PT1M</Delay></BootTrigger><TimeTrigger><Repetition><Interval>PT5M</Interval></Repetition><StartBoundary>2026-01-01T00:00:00</StartBoundary><Enabled>true</Enabled></TimeTrigger></Triggers>"
    L"<Principals><Principal id=\"A\"><UserId>S-1-5-18</UserId><RunLevel>HighestAvailable</RunLevel></Principal></Principals>"
    L"<Settings><MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy><DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries><StopIfGoingOnBatteries>false</StopIfGoingOnBatteries><StartWhenAvailable>true</StartWhenAvailable><ExecutionTimeLimit>PT30M</ExecutionTimeLimit></Settings>"
    L"<Actions Context=\"A\"><Exec><Command>\"" + g + L"\"</Command><Arguments>--guard</Arguments></Exec></Actions></Task>";
  std::wstring f = dataDir() + L"\\task.xml"; if (!writeFile(f, x.data(), x.size() * 2)) return;
  DWORD c = runSystem(L"schtasks.exe", L"/create /f /tn " + std::wstring(TASK) + L" /xml \"" + f + L"\""); if (c) logf("guard task: %lu", c);
  DeleteFileW(f.c_str());
}
void removeGuard() {
  runSystem(L"schtasks.exe", L"/delete /f /tn " + std::wstring(TASK));
  for (const wchar_t* x : {L"", L".old", L".new"}) { std::wstring f = guardExe() + x; if (!DeleteFileW(f.c_str())) MoveFileExW(f.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT); }
}
bool startGuard(const wchar_t* arg, DWORD ms, DWORD* code) {
  std::wstring g = guardExe(), c = L"\"" + g + L"\" " + arg; STARTUPINFOW si{}; si.cb = sizeof si; PROCESS_INFORMATION pi;
  if (!CreateProcessW(g.c_str(), c.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) { logf("guard did not start %lu", GetLastError()); return false; }
  bool ok = true; if (code) { if (WaitForSingleObject(pi.hProcess, ms) != WAIT_OBJECT_0) { TerminateProcess(pi.hProcess, 0); ok = false; } else GetExitCodeProcess(pi.hProcess, code); }
  CloseHandle(pi.hThread); CloseHandle(pi.hProcess); return ok;
}

// Connects to this PC the way the notebook does: through the relays, with the real key
int selfCheck() {
  std::string c; Key k; if (!hostCode(c) || !codeToKey(c, k)) return 0;
  std::atomic<bool> pic{false}, taken{false}; bool was = false, relay; Client cl(k, {}); cl.playAudio = false; cl.setAudio(false); cl.setView(1280, 720);
  cl.onMsg = [&](const Bytes& m) { if (!m.empty() && m[0] == M_VIDEOINFO) pic = true; };
  cl.onEnded = [&] { taken = true; };              // a real viewer came in meanwhile: better proof than ours
  cl.start(); uint32_t t = nowMs(), got = 0; uint64_t bytes = 0;
  while (nowMs() - t < 50000) {
    Sleep(100); if (cl.up() && !was) { was = true; got = nowMs(); } bytes += cl.takeStats().bytes;
    if (taken || (pic && bytes > 1000) || (was && nowMs() - got > 12000)) break;
  }
  relay = cl.relay; int r = taken || (pic && bytes > 1000) ? 2 : was ? 1 : relay ? 0 : -1; cl.stop(); logf("self-check: %d", r); return r;
}
static bool someoneIsHere() { HANDLE h = OpenEventW(SYNCHRONIZE, FALSE, BUSY_EVENT); bool b = h && WaitForSingleObject(h, 0) == WAIT_OBJECT_0; if (h) CloseHandle(h); return b; }

// Decides about an installed version that has not been proven yet. True: settled one way or the other.
static bool judge(bool quick) {
  std::wstring e = installedExe(), g = guardExe(); std::string v = fileVersion(e);
  for (int i = 0; i < (quick ? 3 : 1); i++) {
    if (i) Sleep(15000);
    if (someoneIsHere()) return false;             // leave them alone; asked again in five minutes
    int r = selfCheck(); if (r < 0) return false;  // no internet: says nothing about the version
    if (r >= (int)reg(L"Baseline", 1)) { setReg(L"Fails", 0); logf("version %s works", v.c_str()); place(e, g); return true; }
    DWORD f = reg(L"Fails", 0) + 1; setReg(L"Fails", f); if (f < 3) continue;
    logf("version %s does not work here; going back to %s", v.c_str(), fileVersion(g).c_str()); setReg(L"Fails", 0);
    serviceStop(); CopyFileW(e.c_str(), (e + L".bad").c_str(), FALSE); place(g, e); serviceStart(30); return true;
  }
  return false;
}
int finishUpdate() {
  logOpen(dataDir() + L"\\log.txt"); SetupLock l(120000); if (!l.ok) return 1;
  std::wstring e = installedExe(), f = dataDir() + L"\\KaruDesk-new.exe"; setReg(L"Fails", 0);
  std::string v = fileVersion(f); if (v.empty()) return 1;
  serviceStop(); bool ok = place(f, e); DeleteFileW(f.c_str()); logf("update to %s: %s", v.c_str(), ok ? "in place" : "could not replace the program");
  if (!serviceStart(30) && ok) { logf("it does not start; going back"); serviceStop(); CopyFileW(e.c_str(), (e + L".bad").c_str(), FALSE); place(guardExe(), e); return serviceStart(30) ? 0 : 1; }
  if (ok) { Sleep(5000); judge(true); }
  return 0;
}
int guardMain() {
  SetupLock l(0); if (!l.ok) return 0;             // being installed or updated right now
  logOpen(dataDir() + L"\\log.txt"); std::wstring e = installedExe(), g = guardExe();
  std::string ev = fileVersion(e), gv = fileVersion(g);
  if (ev.empty() || newer(gv, ev)) { logf("guard: the program was %s; putting %s back", ev.empty() ? "missing or damaged" : "older", gv.c_str()); serviceStop(); place(g, e); }
  if (serviceRepair()) logf("guard: service settings repaired");
  if (!serviceRunning()) {
    logf("guard: the service was not running");
    if (!serviceStart(60) && fileVersion(e) != gv) { logf("guard: it does not start; putting %s back", gv.c_str()); serviceStop(); CopyFileW(e.c_str(), (e + L".bad").c_str(), FALSE); place(g, e); serviceStart(60); }
    return 0;
  }
  HANDLE a = OpenEventW(EVENT_MODIFY_STATE, FALSE, ASK_EVENT), y = OpenEventW(SYNCHRONIZE, FALSE, YES_EVENT); bool alive = !a || !y;      // an older service cannot answer
  for (int i = 0; i < 2 && !alive; i++) { SetEvent(a); alive = WaitForSingleObject(y, 60000) == WAIT_OBJECT_0; }
  if (a) CloseHandle(a);
  if (y) CloseHandle(y);
  if (!alive) { logf("guard: no answer; restarting the service"); serviceKill(); serviceStart(60); return 0; }
  if (newer(ev, gv)) judge(false);
  return 0;
}
