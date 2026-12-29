#pragma once
#include "common.h"
constexpr const wchar_t* SVC = L"KaruDesk";
constexpr const wchar_t* STOP_EVENT = L"Global\\KaruDeskAgentStop";
constexpr const wchar_t* BUSY_EVENT = L"Global\\KaruDeskBusy";       // set while someone is connected
constexpr const wchar_t* UPDATE_EVENT = L"Global\\KaruDeskCheckUpdate";
int restartUpdated();                               // helper process that finishes an update
int serviceMain();                                  // entry when started by Windows
constexpr const wchar_t* BEAT_EVENT = L"Global\\KaruDeskBeat";       // the agent is alive and not stuck
void serviceStop();                                 // admin, like the next three; waits
bool serviceStart(int seconds);
void serviceKill();
bool serviceRepair();                               // registers it again or switches it back on; true if something was wrong
DWORD runSystem(const wchar_t* exe, const std::wstring& args);      // a tool from System32, hidden
bool serviceRunning();                              // works without admin
bool serviceInstalled();
bool hostInstall(std::string& code, std::wstring& err);   // admin; empty code → keep the existing one, or make one
void hostRemove();                                  // admin
bool hostCode(std::string& code);                   // admin
bool noSleep();
void setNoSleep(bool on);                           // admin; restarts the service
std::wstring installedExe();
std::wstring selfPath();
