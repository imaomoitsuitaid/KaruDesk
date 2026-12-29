#pragma once
#include "common.h"
// The safety net: a second copy of the program, always the last version that was proven to work by really connecting to it.
// Windows' task scheduler runs it at start-up and every five minutes; it repairs whatever keeps the service from answering,
// and it is also what installs updates, so that a version that does not work is taken back.
constexpr const wchar_t* ASK_EVENT = L"Global\\KaruDeskAreYouThere";
constexpr const wchar_t* YES_EVENT = L"Global\\KaruDeskYes";
std::wstring guardExe();
void ensureGuard();                       // SYSTEM or admin: the copy and the scheduled task exist
void removeGuard();
int guardMain();                          // --guard
int finishUpdate();                       // --finish-update: puts KaruDesk-new.exe in place, proves it, or goes back
int selfCheck();                          // --self-check: -1 no internet, 0 cannot connect, 1 connects, 2 connects and sees a picture
bool startGuard(const wchar_t* arg, DWORD waitMs, DWORD* code);
struct SetupLock { HANDLE h; bool ok; explicit SetupLock(DWORD ms); ~SetupLock(); };      // one repair, update or change at a time
