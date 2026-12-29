#include "client.h"
#include "host.h"
#include "service.h"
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
static HWND gEdit, gState; static std::string gGo;
static void elevate(HWND h) {
  std::wstring self = selfPath(); SHELLEXECUTEINFOW e{}; e.cbSize = sizeof e; e.fMask = SEE_MASK_NOCLOSEPROCESS; e.hwnd = h; e.lpVerb = L"runas"; e.lpFile = self.c_str(); e.lpParameters = L"--host-settings"; e.nShow = SW_SHOW;
  if (ShellExecuteExW(&e) && e.hProcess) CloseHandle(e.hProcess);
}
static LRESULT CALLBACK startProc(HWND h, UINT m, WPARAM w, LPARAM l) {
  if (m == WM_COMMAND && LOWORD(w) == 1) {
    std::string c = text(gEdit); Key k;
    if (!codeToKey(c, k)) { MessageBoxW(h, L"接続コードは25文字です。デスクトップ側の画面に出ているコードを、そのまま入れてください。", APP_NAME, MB_ICONINFORMATION); return 0; }
    saveCode(c); gGo = c; DestroyWindow(h); return 0;
  }
  if (m == WM_COMMAND && LOWORD(w) == 2) { elevate(h); return 0; }
  if (m == WM_TIMER) {
    const wchar_t* s = serviceRunning() ? L"このPC：受け付け中" : serviceInstalled() ? L"このPC：止まっています" : L"このPC：受け付けていません";
    wchar_t b[64]; GetWindowTextW(gState, b, 64); if (wcscmp(b, s)) SetWindowTextW(gState, s); return 0;
  }
  if (m == WM_CTLCOLORSTATIC) { SetBkMode((HDC)w, TRANSPARENT); return (LRESULT)GetStockObject(WHITE_BRUSH); }
  if (m == WM_DESTROY) { PostQuitMessage(0); return 0; }
  return DefWindowProcW(h, m, w, l);
}
static void startWindow() {
  HWND h = window(L"KaruDeskStart", startProc, L"KaruDesk " KARU_VERSION, 420, 262);
  HFONT f = font(14), b = font(16, 600), mono = font(16, 400, L"Consolas");
  ctl(h, L"STATIC", L"別のPCを操作する", 0, 20, 16, 380, 24, 0, b);
  gEdit = ctl(h, L"EDIT", widen(loadCode()).c_str(), WS_TABSTOP | ES_UPPERCASE | ES_AUTOHSCROLL, 20, 46, 380, 30, 10, mono);
  SendMessageW(gEdit, EM_SETCUEBANNER, TRUE, (LPARAM)L"接続コード（25文字）");
  ctl(h, L"BUTTON", L"つなぐ", WS_TABSTOP | BS_DEFPUSHBUTTON, 20, 86, 380, 36, 1, f);
  ctl(h, L"STATIC", L"", SS_ETCHEDHORZ, 20, 140, 380, 2, 0, f);
  ctl(h, L"STATIC", L"このPCを操作される側にする", 0, 20, 154, 380, 24, 0, b);
  gState = ctl(h, L"STATIC", L"", 0, 20, 182, 380, 20, 0, f);
  ctl(h, L"BUTTON", L"設定を開く（管理者の許可が出ます）", WS_TABSTOP, 20, 208, 380, 36, 2, f);
  SetTimer(h, 1, 1000, nullptr); SendMessageW(h, WM_TIMER, 1, 0);
  loop(h);
}

// ---------------------------------------------------------------- settings of the controlled side (administrator)
static HWND gCode, gHs, gOn, gOff, gNew, gCopy, gSleep;
static void refresh() {
  std::string c; bool in = serviceInstalled(), run = serviceRunning(), have = in && hostCode(c);
  SetWindowTextW(gCode, have ? widen(c).c_str() : L"");
  SetWindowTextW(gHs, run ? L"受け付け中です。下のコードを、操作する側のPCに入れてください。" : in ? L"止まっています。" : L"まだ受け付けていません。");
  SetWindowTextW(gOn, in ? L"このexeの版で入れ直す" : L"受け付けを始める");
  for (HWND x : {gOff, gNew, gCopy, gSleep}) EnableWindow(x, in);
  SendMessageW(gSleep, BM_SETCHECK, noSleep(), 0);
}
static void install(HWND h, std::string c) {
  std::wstring e; SetCursor(LoadCursorW(nullptr, (LPCWSTR)IDC_WAIT)); SetWindowTextW(gHs, L"準備しています…"); UpdateWindow(h);
  if (!hostInstall(c, e)) MessageBoxW(h, e.c_str(), APP_NAME, MB_ICONERROR);
  SetCursor(LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW)); refresh();
}
static LRESULT CALLBACK hostProc(HWND h, UINT m, WPARAM w, LPARAM l) {
  if (m == WM_COMMAND) switch (LOWORD(w)) {
    case 1: install(h, ""); return 0;
    case 2: if (MessageBoxW(h, L"このPCへの遠隔操作をやめて、常駐・コード・ファイアウォールの設定を消します。", APP_NAME, MB_OKCANCEL | MB_ICONQUESTION) == IDOK) { hostRemove(); refresh(); } return 0;
    case 3: if (MessageBoxW(h, L"新しいコードにすると、今のコードではつなげなくなります。", APP_NAME, MB_OKCANCEL | MB_ICONQUESTION) == IDOK) install(h, newCode()); return 0;
    case 4: clipSet(h, widen(text(gCode))); return 0;
    case 5: setNoSleep(SendMessageW(gSleep, BM_GETCHECK, 0, 0)); refresh(); return 0;
  }
  if (m == WM_CTLCOLORSTATIC) { SetBkMode((HDC)w, TRANSPARENT); return (LRESULT)GetStockObject(WHITE_BRUSH); }
  if (m == WM_DESTROY) { PostQuitMessage(0); return 0; }
  return DefWindowProcW(h, m, w, l);
}
static void hostWindow() {
  HWND h = window(L"KaruDeskHost", hostProc, L"KaruDesk — 操作される側の設定", 460, 282);
  HFONT f = font(14), mono = font(17, 600, L"Consolas");
  gHs = ctl(h, L"STATIC", L"", 0, 20, 16, 420, 22, 0, f);
  gCode = ctl(h, L"EDIT", L"", ES_READONLY | ES_CENTER, 20, 44, 420, 34, 10, mono);
  gCopy = ctl(h, L"BUTTON", L"コードをコピー", WS_TABSTOP, 20, 88, 205, 34, 4, f);
  gNew = ctl(h, L"BUTTON", L"新しいコードにする", WS_TABSTOP, 235, 88, 205, 34, 3, f);
  gSleep = ctl(h, L"BUTTON", L"外からつなげるように、このPCを自動でスリープさせない", WS_TABSTOP | BS_AUTOCHECKBOX, 20, 134, 420, 26, 5, f);
  gOn = ctl(h, L"BUTTON", L"", WS_TABSTOP | BS_DEFPUSHBUTTON, 20, 176, 420, 38, 1, f);
  gOff = ctl(h, L"BUTTON", L"遠隔操作をやめる（設定を消す）", WS_TABSTOP, 20, 226, 420, 34, 2, f);
  refresh(); loop(h);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR, int) {
  gI = inst;
  SetDllDirectoryW(L"");
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  WSADATA wd; WSAStartup(MAKEWORD(2, 2), &wd);
  gDpi = GetDpiForSystem();
  int n; LPWSTR* a = CommandLineToArgvW(GetCommandLineW(), &n); std::wstring cmd = n > 1 ? a[1] : L"";
  if (cmd == L"--service") return serviceMain();
  if (cmd == L"--agent") {
    HANDLE stop = OpenEventW(SYNCHRONIZE, FALSE, STOP_EVENT); std::string c; Key k;
    if (!stop) return 2;                               // only the service starts agents
    logOpen(dataDir() + L"\\log.txt");
    if (!hostCode(c) || !codeToKey(c, k)) { logf("no pairing code"); return 3; }
    runHost(k, stop, {}, true); return 0;
  }
  INITCOMMONCONTROLSEX ic{sizeof ic, ICC_STANDARD_CLASSES}; InitCommonControlsEx(&ic);
  if (cmd == L"--host-install") { std::string c; std::wstring e; return hostInstall(c, e) ? 0 : 1; }      // same as the button, for scripts (administrator)
  if (cmd == L"--host-remove") { hostRemove(); return 0; }
  if (cmd == L"--host-settings") { hostWindow(); return 0; }
  startWindow();
  Key k; if (!gGo.empty() && codeToKey(gGo, k)) { logOpen(savedPath() + L"\\log.txt"); return runViewer(inst, k, {}); }
  return 0;
}
