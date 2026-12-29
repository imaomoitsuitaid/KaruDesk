#pragma once
#include "common.h"
constexpr const wchar_t* SVC = L"KaruDesk";
constexpr const wchar_t* STOP_EVENT = L"Global\\KaruDeskAgentStop";
constexpr const wchar_t* BUSY_EVENT = L"Global\\KaruDeskBusy";       // set while someone is connected
constexpr const wchar_t* UPDATE_EVENT = L"Global\\KaruDeskCheckUpdate";
int restartUpdated();                               // helper process that finishes an update
int serviceMain();                                  // entry when started by Windows
bool serviceRunning();                              // works without admin
bool serviceInstalled();
bool hostInstall(std::string& code, std::wstring& err);   // admin; empty code → keep the existing one, or make one
void hostRemove();                                  // admin
bool hostCode(std::string& code);                   // admin
bool noSleep();
void setNoSleep(bool on);                           // admin; restarts the service
std::wstring installedExe();
std::wstring selfPath();
