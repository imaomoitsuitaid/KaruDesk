#include "client.h"
#include "host.h"
#include "pair.h"
#include "service.h"
#include "guard.h"
#include "update.h"
#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <dpapi.h>

static HINSTANCE gI;
static int gDpi = 96;
static int S(int v) { return MulDiv(v, gDpi, 96); }
static HFONT font(int px, int weight = 400, const wchar_t* face = L"Yu Gothic UI") { return CreateFontW(-S(px), 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, face); }
static HWND ctl(HWND p, const wchar_t* cls, const wchar_t* t, DWORD st, int x, int y, int w, int h, int id, HFONT f) {
  HWND c = CreateWindowExW(!wcscmp(cls, L"EDIT") ? WS_EX_CLIENTEDGE : 0, cls, t, WS_CHILD | WS_VISIBLE | st, S(x), S(y), S(w), S(h), p, (HMENU)(INT_PTR)id, gI, nullptr);
  SendMessageW(c, WM_SETFONT, (WPARAM)f, TRUE); return c;
}
static HWND window(const wchar_t* cls, WNDPROC proc, const wchar_t* title, int w, int h) {
  WNDCLASSW k{}; k.lpfnWndProc = proc; k.hInstance = gI; k.lpszClassName = cls; k.hIcon = LoadIconW(gI, MAKEINTRESOURCEW(1)); k.hCursor = LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW); k.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1); RegisterClassW(&k);
  DWORD st = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX; RECT r{0, 0, S(w), S(h)}; AdjustWindowRectExForDpi(&r, st, FALSE, 0, gDpi);
  int W = r.right - r.left, H = r.bottom - r.top;
  return CreateWindowExW(0, cls, title, st, (GetSystemMetrics(SM_CXSCREEN) - W) / 2, (GetSystemMetrics(SM_CYSCREEN) - H) / 2, W, H, nullptr, nullptr, gI, nullptr);
}
static void loop(HWND h) { ShowWindow(h, SW_SHOW); MSG m; while (GetMessageW(&m, nullptr, 0, 0) > 0) if (!IsDialogMessageW(h, &m)) { TranslateMessage(&m); DispatchMessageW(&m); } }
static std::string text(HWND h) { wchar_t b[128] = L""; GetWindowTextW(h, b, 128); return narrow(b); }

// ---------------------------------------------------------------- remembered code (viewer side), readable by this Windows user only
static std::wstring savedPath() { wchar_t p[MAX_PATH]; SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, p); return std::wstring(p) + L"\\KaruDesk"; }
static void saveCode(const std::string& c) {
  CreateDirectoryW(savedPath().c_str(), nullptr); DATA_BLOB in{(DWORD)c.size(), (BYTE*)c.data()}, out{};
  if (CryptProtectData(&in, L"KaruDesk", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) { writeFile(savedPath() + L"\\code.dat", out.pbData, out.cbData); LocalFree(out.pbData); }
}
static std::string loadCode() {
  Bytes b; std::string r; if (!readFile(savedPath() + L"\\code.dat", b)) return r;
  DATA_BLOB in{(DWORD)b.size(), b.data()}, out{};
  if (CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) { r.assign((char*)out.pbData, out.cbData); LocalFree(out.pbData); }
  return r;
}

// ---------------------------------------------------------------- start window
enum { WM_APP_PAIRED = WM_APP + 20, WM_APP_DIGITS, WM_APP_UPDATED };
// The viewer's own copy replaces itself in the background; the installed copy in Program Files is the service's job.
static void selfUpdate(HWND h) {
  std::thread([h] {      // h may be null: then the new version is used from the next start on
    std::wstring self = selfPath(); DeleteFileW((self + L".old").c_str()); if (!_wcsicmp(self.c_str(), installedExe().c_str())) return;
    Release r; CreateDirectoryW(savedPath().c_str(), nullptr); std::wstring f = savedPath() + L"\\KaruDesk-new.exe";
    if (!latestRelease(r) || !newer(r.version, KARU_VER) || !downloadRelease(r, f)) return;
    bool ok = swapExe(self, f); DeleteFileW(f.c_str()); if (ok && h) PostMessageW(h, WM_APP_UPDATED, 0, 0);
  }).detach();
}
// After the first connection: a copy in a place of its own, and an icon on the desktop and in the start menu that connects straight away
static std::wstring ownCopy() { return savedPath() + L"\\KaruDesk.exe"; }
static void makeIcons() {
  std::wstring own = ownCopy(), self = selfPath(); if (!_wcsicmp(self.c_str(), installedExe().c_str())) self = installedExe();
  if (_wcsicmp(own.c_str(), self.c_str())) { std::string have = fileVersion(own); if ((have.empty() || newer(KARU_VER, have)) && !swapExe(own, self)) return; }
  CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  for (int f : {CSIDL_DESKTOPDIRECTORY, CSIDL_PROGRAMS}) {
    wchar_t d[MAX_PATH]; if (FAILED(SHGetFolderPathW(nullptr, f, nullptr, 0, d))) continue;
    std::wstring mark = savedPath() + (f == CSIDL_PROGRAMS ? L"\\icon2" : L"\\icon1"); if (GetFileAttributesW(mark.c_str()) != INVALID_FILE_ATTRIBUTES) continue;      // made once; if it was deleted, that was on purpose
    IShellLinkW* s = nullptr; IPersistFile* p = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW, (void**)&s))) {
      s->SetPath(own.c_str()); s->SetArguments(L"--connect"); s->SetDescription(L"前のPCにすぐつなぐ"); s->SetIconLocation(own.c_str(), 0);
      if (SUCCEEDED(s->QueryInterface(IID_IPersistFile, (void**)&p))) { if (SUCCEEDED(p->Save((std::wstring(d) + L"\\KaruDesk（つなぐ）.lnk").c_str(), TRUE))) writeFile(mark, "1", 1); p->Release(); }
      s->Release();
    }
  }
  CoUninitialize();
}
static HWND gEdit, gState, gGoBtn, gOther, gHint; static std::string gGo, gSaved; static bool gEnter; static std::atomic<bool> gCancel{false}; static std::thread gPairT;
static void elevate(HWND h) {
  std::wstring self = selfPath(); SHELLEXECUTEINFOW e{}; e.cbSize = sizeof e; e.fMask = SEE_MASK_NOCLOSEPROCESS; e.hwnd = h; e.lpVerb = L"runas"; e.lpFile = self.c_str(); e.lpParameters = L"--host-settings"; e.nShow = SW_SHOW;
  if (ShellExecuteExW(&e) && e.hProcess) CloseHandle(e.hProcess);
}
static void startMode(bool enter) {        // enter: ask for a number; otherwise one button is all there is
  gEnter = enter; ShowWindow(gEdit, enter ? SW_SHOW : SW_HIDE);
  SetWindowTextW(gHint, enter ? L"デスクトップの設定画面に出ている8桁の番号" : L"登録済みのPCにつなぎます");
  SetWindowTextW(gGoBtn, enter ? L"登録してつなぐ" : L"つなぐ"); SetWindowTextW(gOther, enter ? L"戻る" : L"別のPCを登録"); ShowWindow(gOther, gSaved.empty() ? SW_HIDE : SW_SHOW);
  SetFocus(enter ? gEdit : gGoBtn);
}
static LRESULT CALLBACK startProc(HWND h, UINT m, WPARAM w, LPARAM l) {
  if (m == WM_COMMAND && LOWORD(w) == 1) {
    if (!gEnter) { gGo = gSaved; DestroyWindow(h); return 0; }
    std::string c = text(gEdit), d; Key k;
    if (codeToKey(c, k)) { saveCode(c); gGo = c; DestroyWindow(h); return 0; }                  // the long code works too
    if (!pairDigits(c, d)) { MessageBoxW(h, L"デスクトップの設定画面に出ている8桁の番号を入れてください。", APP_NAME, MB_ICONINFORMATION); return 0; }
    EnableWindow(gGoBtn, FALSE); SetWindowTextW(gGoBtn, L"確かめています…");
    if (gPairT.joinable()) gPairT.join();
    gPairT = std::thread([h, d] { auto out = std::make_unique<std::string>(); PairResult r = pairClient(d, *out, gCancel); if (r != PairResult::cancelled) PostMessageW(h, WM_APP_PAIRED, (WPARAM)r, (LPARAM)out.release()); });
    return 0;
  }
  if (m == WM_APP_PAIRED) {
    std::unique_ptr<std::string> c((std::string*)l); PairResult r = (PairResult)w; EnableWindow(gGoBtn, TRUE);
    if (r == PairResult::ok) { saveCode(*c); gGo = *c; DestroyWindow(h); return 0; }
    startMode(true);
    MessageBoxW(h, r == PairResult::wrong ? L"番号が違います。デスクトップに今出ている番号を確かめてください。" : r == PairResult::offline ? L"インターネットにつながっていません。" : L"相手が見つかりません。\nデスクトップで設定画面を開いたまま、出ている番号を入れてください。", APP_NAME, MB_ICONINFORMATION);
    return 0;
  }
  if (m == WM_APP_UPDATED) {          // restart into it only if nothing has been started or typed yet
    if (!IsWindowEnabled(gGoBtn) || (gEnter && GetWindowTextLengthW(gEdit))) return 0;
    std::wstring self = selfPath(); STARTUPINFOW si{}; si.cb = sizeof si; PROCESS_INFORMATION pi; std::wstring c = L"\"" + self + L"\"";
    if (CreateProcessW(self.c_str(), c.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) { CloseHandle(pi.hThread); CloseHandle(pi.hProcess); DestroyWindow(h); }
    return 0;
  }
  if (m == WM_COMMAND && LOWORD(w) == 2) { elevate(h); return 0; }
  if (m == WM_COMMAND && LOWORD(w) == 3) { startMode(!gEnter); return 0; }
  if (m == WM_TIMER) {
    const wchar_t* s = serviceRunning() ? L"このPC：受け付け中（このexeは閉じても大丈夫）" : serviceInstalled() ? L"このPC：止まっています" : L"このPC：受け付けていません";
    wchar_t b[64]; GetWindowTextW(gState, b, 64); if (wcscmp(b, s)) SetWindowTextW(gState, s); return 0;
  }
  if (m == WM_CTLCOLORSTATIC) { SetBkMode((HDC)w, TRANSPARENT); return (LRESULT)GetStockObject(WHITE_BRUSH); }
  if (m == WM_DESTROY) { gCancel = true; PostQuitMessage(0); return 0; }
  return DefWindowProcW(h, m, w, l);
}
static void startWindow() {
  HWND h = window(L"KaruDeskStart", startProc, L"KaruDesk " KARU_VERSION, 420, 322);
  HFONT f = font(14), b = font(16, 600), big = font(22, 600, L"Consolas"); Key k;
  gSaved = loadCode(); if (!codeToKey(gSaved, k)) gSaved.clear();
  ctl(h, L"STATIC", L"別のPCを操作する", 0, 20, 16, 380, 24, 0, b);
  gHint = ctl(h, L"STATIC", L"", 0, 20, 42, 380, 20, 0, f);
  gEdit = ctl(h, L"EDIT", L"", WS_TABSTOP | ES_CENTER | ES_AUTOHSCROLL, 20, 66, 380, 36, 10, big);
  gGoBtn = ctl(h, L"BUTTON", L"", WS_TABSTOP | BS_DEFPUSHBUTTON, 20, 110, 380, 40, 1, f);
  gOther = ctl(h, L"BUTTON", L"", WS_TABSTOP, 20, 156, 380, 28, 3, f);
  ctl(h, L"STATIC", L"", SS_ETCHEDHORZ, 20, 200, 380, 2, 0, f);
  ctl(h, L"STATIC", L"このPCを操作される側にする", 0, 20, 214, 380, 24, 0, b);
  gState = ctl(h, L"STATIC", L"", 0, 20, 242, 380, 20, 0, f);
  ctl(h, L"BUTTON", L"設定を開く（管理者の許可が出ます）", WS_TABSTOP, 20, 268, 380, 36, 2, f);
  startMode(gSaved.empty()); selfUpdate(h);
  SetTimer(h, 1, 1000, nullptr); SendMessageW(h, WM_TIMER, 1, 0);
  loop(h);
  if (gPairT.joinable()) gPairT.join();
}

// ---------------------------------------------------------------- settings of the controlled side (administrator)
static HWND gCode, gHs, gOn, gOff, gNew, gSleep; static std::unique_ptr<PairHost> gPair; static std::string gPairFor;
static void label(HWND w, const std::wstring& t) { wchar_t b[256]; GetWindowTextW(w, b, 256); if (t != b) SetWindowTextW(w, t.c_str()); }      // once a second, so only touch what changed
static void refresh() {
  std::string c; bool in = serviceInstalled(), run = serviceRunning(), have = in && hostCode(c);
  if (!run || !have) { gPair.reset(); gPairFor.clear(); label(gCode, L""); }
  else if (gPairFor != c) {
    gPair.reset(); gPairFor = c; HWND h = GetParent(gCode); SetWindowTextW(gCode, L"…");
    gPair = std::make_unique<PairHost>(c, [h](const std::string& d, bool ok) { PostMessageW(h, WM_APP_DIGITS, ok, atoi(d.c_str())); });
  }
  std::string iv = in ? fileVersion(installedExe()) : ""; bool older = in && newer(iv, KARU_VER), update = in && newer(KARU_VER, iv);
  label(gHs, run ? L"受け付け中です（版 " + widen(iv) + L"）。新しいPCの登録には、この番号を使います。" : in ? L"止まっています。" : L"まだ受け付けていません。");
  label(gOn, !in ? L"受け付けを始める" : older ? L"もっと新しい版が入っています" : update ? L"新しい版 " KARU_VERSION L" にする" : run ? L"この版で入れ直す" : L"受け付けを再開する");
  auto en = [](HWND x, bool e) { if (!IsWindowEnabled(x) == e) EnableWindow(x, e); };
  en(gOn, !older || !run); for (HWND x : {gOff, gNew, gSleep}) en(x, in);
  WPARAM ns = noSleep(); if ((WPARAM)SendMessageW(gSleep, BM_GETCHECK, 0, 0) != ns) SendMessageW(gSleep, BM_SETCHECK, ns, 0);
}
static void install(HWND h, std::string c) {
  std::wstring e; SetCursor(LoadCursorW(nullptr, (LPCWSTR)IDC_WAIT)); SetWindowTextW(gHs, L"準備しています…"); UpdateWindow(h);
  if (!hostInstall(c, e)) MessageBoxW(h, e.c_str(), APP_NAME, MB_ICONERROR);
  SetCursor(LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW)); refresh();
}
static LRESULT CALLBACK hostProc(HWND h, UINT m, WPARAM w, LPARAM l) {
  if (m == WM_APP_DIGITS) { wchar_t b[64]; if (w) lstrcpyW(b, L"登録しました"); else wsprintfW(b, L"%04d %04d", (int)l / 10000, (int)l % 10000); SetWindowTextW(gCode, b); return 0; }
  if (m == WM_COMMAND) switch (LOWORD(w)) {
    case 1: install(h, ""); return 0;
    case 2: case 3: case 5: {
      HANDLE b = OpenEventW(SYNCHRONIZE, FALSE, BUSY_EVENT); bool away = b && WaitForSingleObject(b, 0) == WAIT_OBJECT_0; if (b) CloseHandle(b);
      if (away) { MessageBoxW(h, L"遠隔操作中は変えられません。\n離れた場所から押すと、つなげなくなるおそれがあるためです。このPCの前で、切断してから変えてください。", APP_NAME, MB_ICONINFORMATION); refresh(); return 0; }
    }
    }
    if (m == WM_COMMAND) switch (LOWORD(w)) {
    case 2: if (MessageBoxW(h, L"このPCへの遠隔操作をやめて、常駐・コード・ファイアウォールの設定を消します。", APP_NAME, MB_OKCANCEL | MB_ICONQUESTION) == IDOK) { hostRemove(); refresh(); } return 0;
    case 3: if (MessageBoxW(h, L"今まで登録したPCからは、つなげなくなります。もう一度番号で登録すれば使えます。", APP_NAME, MB_OKCANCEL | MB_ICONQUESTION) == IDOK) install(h, newCode()); return 0;
    case 5: setNoSleep(SendMessageW(gSleep, BM_GETCHECK, 0, 0)); refresh(); return 0;
  }
  if (m == WM_CTLCOLORSTATIC) { SetBkMode((HDC)w, TRANSPARENT); return (LRESULT)GetStockObject(WHITE_BRUSH); }
  if (m == WM_TIMER) { refresh(); return 0; }
  if (m == WM_DESTROY) { gPair.reset(); PostQuitMessage(0); return 0; }
  return DefWindowProcW(h, m, w, l);
}
static void hostWindow() {
  HWND h = window(L"KaruDeskHost", hostProc, L"KaruDesk — 操作される側の設定", 460, 282);
  HFONT f = font(14), mono = font(24, 600, L"Consolas");
  gHs = ctl(h, L"STATIC", L"", 0, 20, 16, 420, 22, 0, f);
  gCode = ctl(h, L"EDIT", L"", ES_READONLY | ES_CENTER, 20, 44, 420, 40, 10, mono);
  gNew = ctl(h, L"BUTTON", L"登録したPCを全部取り消す", WS_TABSTOP, 20, 92, 420, 32, 3, f);
  gSleep = ctl(h, L"BUTTON", L"外からつなげるように、このPCを自動でスリープさせない", WS_TABSTOP | BS_AUTOCHECKBOX, 20, 134, 420, 26, 5, f);
  gOn = ctl(h, L"BUTTON", L"", WS_TABSTOP | BS_DEFPUSHBUTTON, 20, 176, 420, 38, 1, f);
  gOff = ctl(h, L"BUTTON", L"遠隔操作をやめる（設定を消す）", WS_TABSTOP, 20, 226, 420, 34, 2, f);
  refresh(); SetTimer(h, 1, 1000, nullptr);
  if (serviceInstalled() && newer(KARU_VER, fileVersion(installedExe()))) PostMessageW(h, WM_COMMAND, 1, 0);       // a newer exe was opened: that is what it is for
  loop(h);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR, int) {
  gI = inst;
  SetDllDirectoryW(L"");
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  WSADATA wd; WSAStartup(MAKEWORD(2, 2), &wd);
  gDpi = GetDpiForSystem();
  int n; LPWSTR* a = CommandLineToArgvW(GetCommandLineW(), &n); std::wstring cmd = n > 1 ? a[1] : L"";
  if (cmd == L"--service") return serviceMain();
  if (cmd == L"--restart-updated") return restartUpdated();
  if (cmd == L"--guard") return guardMain();
  if (cmd == L"--finish-update") return finishUpdate();
  if (cmd == L"--self-check") { logOpen(dataDir() + L"\\log.txt"); return 10 + selfCheck(); }
  if (cmd == L"--agent") {
    HANDLE stop = OpenEventW(SYNCHRONIZE, FALSE, STOP_EVENT); std::string c; Key k;
    if (!stop) return 2;                               // only the service starts agents
    logOpen(dataDir() + L"\\log.txt");
    if (!hostCode(c) || !codeToKey(c, k)) { logf("no pairing code"); return 3; }
#ifdef KARU_BROKEN      // for the tests: an update that starts well but cannot be reached
    { HANDLE b = OpenEventW(EVENT_MODIFY_STATE, FALSE, BEAT_EVENT); while (WaitForSingleObject(stop, 5000) == WAIT_TIMEOUT) SetEvent(b); return 0; }
#endif
    runHost(k, stop, {}, true, OpenEventW(EVENT_MODIFY_STATE, FALSE, BUSY_EVENT), OpenEventW(EVENT_MODIFY_STATE, FALSE, UPDATE_EVENT), OpenEventW(EVENT_MODIFY_STATE, FALSE, BEAT_EVENT)); return 0;
  }
  INITCOMMONCONTROLSEX ic{sizeof ic, ICC_STANDARD_CLASSES}; InitCommonControlsEx(&ic);
  if (cmd == L"--host-install") { std::string c; std::wstring e; return hostInstall(c, e) ? 0 : 1; }      // same as the button, for scripts (administrator)
  if (cmd == L"--host-remove") { hostRemove(); return 0; }
  if (cmd == L"--host-settings") { hostWindow(); return 0; }
  Key k;
  if (cmd == L"--connect" && codeToKey(loadCode(), k)) { gGo = loadCode(); selfUpdate(nullptr); } else startWindow();
  if (!gGo.empty() && codeToKey(gGo, k)) { logOpen(savedPath() + L"\\log.txt"); std::thread(makeIcons).detach(); return runViewer(inst, k, {}); }
  return 0;
}
