#include "client.h"
#include <windowsx.h>
#include <iphlpapi.h>
#include <wlanapi.h>

namespace {
enum { WM_APP_STATE = WM_APP + 1, WM_APP_MSG, WM_APP_SHOW, WM_APP_ENDED, ID_FULL = 100, ID_MON, ID_QUIT, ID_SOUND, ID_RETRY, ID_QUAL, ID_MON1 = 120 };
struct View {
  HWND w = nullptr, canvas = nullptr, bar = nullptr, shut = nullptr, again = nullptr; uint32_t gone = 0, since = 0; bool late = false, wantFull = false; uint32_t topSince = 0, barUntil = 0; Client* c = nullptr; HMENU menu = nullptr; HHOOK hook = nullptr;
  std::wstring state = L"準備しています…"; bool ended = false;
  HCURSOR cur = nullptr; bool curVis = true, made = false;
  std::atomic<uint32_t> pic{0};                      // picture size w<<16|h
  int mons = 1, mon = 0; bool hwEnc = true;
  bool full = false, sound = true; WINDOWPLACEMENT wp{sizeof(WINDOWPLACEMENT)};
  int buttons = 0; bool rel = false; POINT anchor{}; double relX = 0, relY = 0;
  std::atomic<uint32_t> pos{0}, seq{0}; std::atomic<bool> moved{false}; std::atomic<uint32_t> lastMove{0};
  int qual = 0; std::wstring line; std::atomic<int> wifi{-1};      // wifi: signal in %, -1 when not on Wi-Fi
  std::set<uint32_t> down; std::wstring clip;
  ComPtr<IDXGISwapChain1> sc; Blitter bl; UINT sw = 0, sh = 0;
} v;

// How good the picture should be. A smaller one is less to carry: fewer packets to lose or hold up on the way.
struct Quality { const wchar_t* name; int w, h; uint32_t cap; };
const Quality QUAL[] = {{L"高", 0, 0, 0}, {L"中", 1600, 900, 5000000}, {L"低", 1280, 720, 2500000}};
const wchar_t* SETTINGS = L"Software\\KaruDesk";
void applyView() {
  MONITORINFO mi{sizeof mi}; if (!GetMonitorInfoW(MonitorFromWindow(v.w, MONITOR_DEFAULTTONEAREST), &mi)) return;
  int w = mi.rcMonitor.right - mi.rcMonitor.left, h = mi.rcMonitor.bottom - mi.rcMonitor.top; auto& q = QUAL[v.qual];
  if (q.w) { double s = std::min({1.0, (double)q.w / std::max(w, h), (double)q.h / std::min(w, h)}); w = std::max(320, (int)(w * s) & ~1); h = std::max(200, (int)(h * s) & ~1); }
  v.c->setCap(q.cap); v.c->setView(w, h);
}
void setQuality(int q) {
  v.qual = q; DWORD d = q; RegSetKeyValueW(HKEY_CURRENT_USER, SETTINGS, L"Quality", REG_DWORD, &d, sizeof d);
  std::wstring t = std::wstring(L"画質: ") + QUAL[q].name + L" (…+P)"; ModifyMenuW(v.menu, ID_QUAL, MF_BYCOMMAND | MF_STRING, ID_QUAL, t.c_str()); if (!v.full) DrawMenuBar(v.w);
  applyView();
}

// While connected over Wi-Fi, ask the adapter not to go looking for other networks: each such search silences the line for a moment.
// Windows takes the wish back by itself when we go.
void wifiLoop(HANDLE stop) {
  HMODULE m = LoadLibraryExW(L"wlanapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32); if (!m) return;
  auto open = (decltype(&WlanOpenHandle))(void*)GetProcAddress(m, "WlanOpenHandle"); auto shut = (decltype(&WlanCloseHandle))(void*)GetProcAddress(m, "WlanCloseHandle");
  auto query = (decltype(&WlanQueryInterface))(void*)GetProcAddress(m, "WlanQueryInterface"); auto set = (decltype(&WlanSetInterface))(void*)GetProcAddress(m, "WlanSetInterface"); auto fre = (decltype(&WlanFreeMemory))(void*)GetProcAddress(m, "WlanFreeMemory");
  HANDLE h = nullptr; DWORD ver; if (!open || !shut || !query || !set || !fre) return;
  do {
    if (!h && open(2, nullptr, &ver, &h)) { h = nullptr; continue; }
    sockaddr_in a{}; a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(0x08080808); DWORD ix = 0; NET_LUID lu; GUID g; int sig = -1;      // the adapter that leads to the internet
    if (!GetBestInterfaceEx((sockaddr*)&a, &ix) && !ConvertInterfaceIndexToLuid(ix, &lu) && !ConvertInterfaceLuidToGuid(&lu, &g)) {
      DWORD n; void* p = nullptr;
      if (!query(h, &g, wlan_intf_opcode_current_connection, nullptr, &n, &p, nullptr) && p) {
        sig = (int)((WLAN_CONNECTION_ATTRIBUTES*)p)->wlanAssociationAttributes.wlanSignalQuality; fre(p); p = nullptr;
        if (!query(h, &g, wlan_intf_opcode_media_streaming_mode, nullptr, &n, &p, nullptr) && p) { BOOL on = *(BOOL*)p; fre(p); if (!on) { on = TRUE; set(h, &g, wlan_intf_opcode_media_streaming_mode, sizeof on, &on, nullptr); } }
      }
    }
    v.wifi = sig;
  } while (WaitForSingleObject(stop, 5000) == WAIT_TIMEOUT);
  if (h) shut(h, nullptr);
}

RECT picRect(int cw, int ch) {
  uint32_t p = v.pic; double pw = p >> 16, ph = p & 0xFFFF;
  if (!p || cw <= 0 || ch <= 0) return {0, 0, cw, ch};
  double s = std::min(cw / pw, ch / ph); if (s > 1 && s < 1.02) s = 1;
  int w = std::max(1, (int)(pw * s + 0.5)), h = std::max(1, (int)(ph * s + 0.5)), x = (cw - w) / 2, y = (ch - h) / 2;
  return {x, y, x + w, y + h};
}
void present(Gpu& g, ID3D11Texture2D* t, UINT sl, UINT w, UINT h) {
  RECT r; GetClientRect(v.canvas, &r); UINT cw = std::max(8L, r.right), ch = std::max(8L, r.bottom);
  if (!v.sc) {
    ComPtr<IDXGIDevice> d; ComPtr<IDXGIAdapter> a; ComPtr<IDXGIFactory2> f;
    if (FAILED(g.dev.As(&d)) || FAILED(d->GetAdapter(&a)) || FAILED(a->GetParent(IID_PPV_ARGS(&f)))) return;
    DXGI_SWAP_CHAIN_DESC1 s{}; s.Width = cw; s.Height = ch; s.Format = DXGI_FORMAT_B8G8R8A8_UNORM; s.SampleDesc.Count = 1; s.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    s.BufferCount = 2; s.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD; s.Scaling = DXGI_SCALING_STRETCH; s.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    HRESULT e = f->CreateSwapChainForHwnd(g.dev.Get(), v.canvas, &s, nullptr, nullptr, &v.sc);
    if (FAILED(e)) { logf("swap chain %08lx", e); return; }
    f->MakeWindowAssociation(v.canvas, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
    v.sw = cw; v.sh = ch;
  }
  if (v.sw != cw || v.sh != ch) { if (FAILED(v.sc->ResizeBuffers(0, cw, ch, DXGI_FORMAT_UNKNOWN, 0))) { v.sc.Reset(); return; } v.sw = cw; v.sh = ch; }
  uint32_t np = w << 16 | h; bool first = v.pic.exchange(np) == 0;
  ComPtr<ID3D11Texture2D> bb; if (FAILED(v.sc->GetBuffer(0, IID_PPV_ARGS(&bb)))) return;
  if (v.bl.blit(g, t, sl, w, h, bb.Get(), cw, ch, picRect(cw, ch), false)) v.sc->Present(0, 0);
  if (first) PostMessageW(v.w, WM_APP_SHOW, 0, 0);
}

void flushMove() {
  if (!v.moved.exchange(false)) return;
  uint32_t p = v.pos; Wr w; w.put(++v.seq).put((uint16_t)(p >> 16)).put((uint16_t)p); v.lastMove = nowMs();
  v.c->sendPkt(MOVE, w.b);
}
void setPos(int x, int y) {
  RECT c; GetClientRect(v.w, &c); RECT r = picRect(c.right, c.bottom);
  auto n = [](int a, int lo, int hi) { return (uint32_t)std::clamp<int64_t>(hi - lo > 1 ? (int64_t)(a - lo) * 65535 / (hi - lo - 1) : 0, 0, 65535); };
  v.pos = n(x, r.left, r.right) << 16 | n(y, r.top, r.bottom); v.moved = true;
}
void setRel(bool on) {
  if (on == v.rel) return;
  v.rel = on; v.relX = v.relY = 0;
  if (on) GetCursorPos(&v.anchor); else SetCursorPos(v.anchor.x, v.anchor.y);
  SetCursor(on ? nullptr : v.cur);
}
void button(int b, bool d, LPARAM l) {
  if (!v.rel) setPos(GET_X_LPARAM(l), GET_Y_LPARAM(l));
  v.moved = false; uint32_t p = v.pos;
  Wr w; w.put<uint8_t>(M_BUTTON).put((uint8_t)b).put((uint8_t)d).put((uint8_t)!v.rel).put(++v.seq).put((uint16_t)(p >> 16)).put((uint16_t)p);
  v.c->sendMsg(w.b);
  if (d) { v.buttons |= 1 << b; SetCapture(v.w); } else { v.buttons &= ~(1 << b); if (!v.buttons) { ReleaseCapture(); setRel(false); } }
}
void release() { v.down.clear(); v.buttons = 0; setRel(false); v.c->sendMsg({M_RELEASE}); }
void fullscreen() {
  v.full = !v.full; DWORD st = GetWindowLongW(v.w, GWL_STYLE);
  if (v.full) {
    GetWindowPlacement(v.w, &v.wp); MONITORINFO mi{sizeof mi}; GetMonitorInfoW(MonitorFromWindow(v.w, MONITOR_DEFAULTTONEAREST), &mi);
    SetMenu(v.w, nullptr); SetWindowLongW(v.w, GWL_STYLE, st & ~WS_OVERLAPPEDWINDOW);
    SetWindowPos(v.w, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
  } else {
    SetWindowLongW(v.w, GWL_STYLE, st | WS_OVERLAPPEDWINDOW); SetMenu(v.w, v.menu); SetWindowPlacement(v.w, &v.wp);
    SetWindowPos(v.w, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
  }
}
void nextMon() { if (v.mons > 1) v.c->sendMsg({M_MONITOR, (uint8_t)((v.mon + 1) % v.mons)}); }

// The strip of buttons that comes down in full screen when the mouse rests at the top edge
void barBuild() {
  while (HWND c = GetWindow(v.bar, GW_CHILD)) DestroyWindow(c);
  int d = GetDpiForWindow(v.w), x = 6, H = MulDiv(30, d, 96), y = 6; auto px = [&](int n) { return MulDiv(n, d, 96); };
  static HFONT f = nullptr; if (f) DeleteObject(f);
  f = CreateFontW(-px(14), 0, 0, 0, 400, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Yu Gothic UI");
  auto add = [&](const wchar_t* t, int id, int w) { HWND b = CreateWindowExW(0, L"BUTTON", t, WS_CHILD | WS_VISIBLE, x, y, px(w), H, v.bar, (HMENU)(INT_PTR)id, nullptr, nullptr); SendMessageW(b, WM_SETFONT, (WPARAM)f, TRUE); x += px(w) + 6; };
  add(L"全画面をやめる", ID_FULL, 130);
  if (v.mons > 1) for (int i = 0; i < v.mons && i < 9; i++) { wchar_t t[32]; wsprintfW(t, i == v.mon ? L"●画面 %d" : L"画面 %d", i + 1); add(t, ID_MON1 + i, 78); }
  add(v.sound ? L"音を消す" : L"音を出す", ID_SOUND, 90); add((std::wstring(L"画質: ") + QUAL[v.qual].name).c_str(), ID_QUAL, 80); add(L"切断", ID_QUIT, 70);
  if (!v.line.empty()) { HWND s = CreateWindowExW(0, L"STATIC", v.line.c_str(), WS_CHILD | WS_VISIBLE | SS_CENTER, 6, y + H + px(3), x - 12, px(20), v.bar, nullptr, nullptr, nullptr); SendMessageW(s, WM_SETFONT, (WPARAM)f, TRUE); H += px(22); }
  RECT r; GetWindowRect(v.w, &r); SetWindowPos(v.bar, HWND_TOPMOST, (r.left + r.right - x) / 2, r.top, x, H + 12, SWP_NOACTIVATE);
}
void barShow(uint32_t ms) { if (!v.full) return; barBuild(); ShowWindow(v.bar, SW_SHOWNOACTIVATE); v.barUntil = nowMs() + ms; }
void barTick() {
  if (!v.full) { ShowWindow(v.bar, SW_HIDE); return; }
  POINT p; GetCursorPos(&p); RECT r, b; GetWindowRect(v.w, &r); GetWindowRect(v.bar, &b); uint32_t t = nowMs();
  if (IsWindowVisible(v.bar)) { if (PtInRect(&b, p)) v.barUntil = std::max(v.barUntil, t + 400); else if ((int32_t)(t - v.barUntil) > 0) ShowWindow(v.bar, SW_HIDE); return; }
  if (p.y <= r.top + 1 && p.x >= r.left && p.x < r.right && !v.buttons && GetForegroundWindow() == v.w) { if (!v.topSince) v.topSince = t; else if (t - v.topSince > 350) { v.topSince = 0; barShow(1200); } } else v.topSince = 0;
}
LRESULT CALLBACK barProc2(HWND h, UINT m, WPARAM w, LPARAM l) {
  if (m == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
  if (m == WM_COMMAND) { ShowWindow(h, SW_HIDE); PostMessageW(v.w, WM_COMMAND, LOWORD(w), 0); return 0; }
  return DefWindowProcW(h, m, w, l);
}
void monMenu() {      // one entry per screen of the other PC
  for (int i = 0; i < 9; i++) DeleteMenu(v.menu, ID_MON1 + i, MF_BYCOMMAND);
  if (v.mons > 1) for (int i = 0; i < v.mons && i < 9; i++) { wchar_t t[48]; wsprintfW(t, i == v.mon ? L"●画面%d" : L"画面%d (…+%d)", i + 1, i + 1); InsertMenuW(v.menu, ID_SOUND, MF_BYCOMMAND | MF_STRING, ID_MON1 + i, t); }
  if (!v.full) DrawMenuBar(v.w);
}

LRESULT CALLBACK keyHook(int code, WPARAM wp, LPARAM lp) {
  auto k = (KBDLLHOOKSTRUCT*)lp;
  if (code != HC_ACTION || GetForegroundWindow() != v.w || !v.c->up() || k->scanCode > 0xFF || k->vkCode == VK_PACKET || GetMenuState(v.menu, 0, MF_BYPOSITION) & MF_HILITE)
    return CallNextHookEx(nullptr, code, wp, lp);
  bool up = k->flags & LLKHF_UP, ext = k->flags & LLKHF_EXTENDED; uint32_t vk = k->vkCode;
  if (up) v.down.erase(vk); else v.down.insert(vk);
  auto has = [](std::initializer_list<uint32_t> l) { for (uint32_t x : l) if (v.down.count(x)) return true; return false; };
  if (!up && has({VK_LCONTROL, VK_RCONTROL}) && has({VK_LMENU, VK_RMENU}) && has({VK_LSHIFT, VK_RSHIFT}) && (vk == 'F' || vk == 'M' || vk == 'Q' || vk == 'S' || vk == 'P' || (vk >= '1' && vk <= '9'))) {
    release(); PostMessageW(v.w, WM_COMMAND, vk == 'F' ? ID_FULL : vk == 'M' ? ID_MON : vk == 'S' ? ID_SOUND : vk == 'P' ? ID_QUAL : vk == 'Q' ? ID_QUIT : ID_MON1 + (int)vk - '1', 0); return 1;
  }
  uint16_t s = (uint16_t)k->scanCode; uint8_t f = up ? 1 : 0;
  if (vk == VK_PAUSE) { s = VK_PAUSE; f |= 4; }
  else if (ext && vk != VK_RSHIFT && vk != VK_NUMLOCK) f |= 2;
  Wr w; w.put<uint8_t>(M_KEY).put(s).put(f); v.c->sendMsg(w.b);
  // Pressed before this window came to the front (Alt+Tab): this PC has to see it go up again, or it stays held here
  if (up && (GetAsyncKeyState(vk) & 0x8000)) return CallNextHookEx(nullptr, code, wp, lp);
  return 1;
}

void onCursorMsg(Rd& r) {
  bool vis = r.get<uint8_t>();
  if (!vis) { v.curVis = false; if (v.buttons) setRel(true); return; }
  int w = r.get<uint16_t>(), h = r.get<uint16_t>(), hx = r.get<uint16_t>(), hy = r.get<uint16_t>(); bool color = r.get<uint8_t>();
  if (!r.ok || !w || !h || w > 256 || h > 256) return;
  size_t mb = (w * h + 7) / 8; auto m = r.take(mb); auto c = r.take(color ? (size_t)w * h * 4 : mb);
  if (!m || !c) return;
  int st = (w + 15) / 16 * 2; Bytes and_(st * h * (color ? 1 : 2));
  auto put = [&](int y0, const uint8_t* bits) { for (int i = 0; i < w * h; i++) if (bits[i / 8] >> (i % 8) & 1) and_[(y0 + i / w) * st + i % w / 8] |= 0x80 >> (i % w % 8); };
  put(0, m); if (!color) put(h, c);
  ICONINFO ii{FALSE, (DWORD)std::min(hx, w - 1), (DWORD)std::min(hy, h - 1), CreateBitmap(w, color ? h : h * 2, 1, 1, and_.data()), color ? CreateBitmap(w, h, 1, 32, c) : nullptr};
  HCURSOR n = CreateIconIndirect(&ii); DeleteObject(ii.hbmMask); if (ii.hbmColor) DeleteObject(ii.hbmColor);
  if (!n) return;
  HCURSOR old = v.cur; bool was = v.made; v.cur = n; v.made = true; v.curVis = true; setRel(false);
  POINT p; GetCursorPos(&p); if (WindowFromPoint(p) == v.w || WindowFromPoint(p) == v.canvas) SendMessageW(v.w, WM_SETCURSOR, (WPARAM)v.w, MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
  if (was) DestroyCursor(old);
}

// While there is no picture: the message with buttons under it, so the window can always be closed with the mouse
void idleLayout() {
  bool idle = !IsWindowVisible(v.canvas) && !v.late; RECT r; GetClientRect(v.w, &r); int d = GetDpiForWindow(v.w); auto px = [&](int n) { return MulDiv(n, d, 96); };
  static HFONT f = nullptr; static int fd = 0; if (fd != d) { if (f) DeleteObject(f); fd = d; f = CreateFontW(-px(15), 0, 0, 0, 400, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Yu Gothic UI"); SendMessageW(v.shut, WM_SETFONT, (WPARAM)f, TRUE); SendMessageW(v.again, WM_SETFONT, (WPARAM)f, TRUE); }
  int W = px(170), H = px(40), y = r.bottom / 2 + px(50), x = v.ended ? r.right / 2 - W - px(6) : (r.right - W) / 2;
  if (v.ended) MoveWindow(v.again, x + W + px(12), y, W, H, TRUE);
  MoveWindow(v.shut, x, y, W, H, TRUE);
  ShowWindow(v.shut, idle ? SW_SHOWNA : SW_HIDE); ShowWindow(v.again, idle && v.ended ? SW_SHOWNA : SW_HIDE);
}

LRESULT CALLBACK canvasProc(HWND h, UINT m, WPARAM w, LPARAM l) {
  if (m == WM_NCHITTEST) return HTTRANSPARENT;
  if (m == WM_ERASEBKGND) return 1;
  if (m == WM_PAINT) { ValidateRect(h, nullptr); v.c->kick(); return 0; }
  return DefWindowProcW(h, m, w, l);
}
LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l) {
  switch (m) {
    case WM_SIZE: if (v.canvas) { MoveWindow(v.canvas, 0, 0, LOWORD(l), HIWORD(l), FALSE); v.c->kick(); idleLayout(); InvalidateRect(h, nullptr, TRUE); } return 0;
    case WM_PAINT: {
      PAINTSTRUCT p; HDC dc = BeginPaint(h, &p); RECT r; GetClientRect(h, &r);
      if (!IsWindowVisible(v.canvas)) {
        FillRect(dc, &r, (HBRUSH)GetStockObject(BLACK_BRUSH));
        HFONT f = CreateFontW(-MulDiv(15, GetDpiForWindow(h), 96), 0, 0, 0, 400, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Yu Gothic UI"); auto o = SelectObject(dc, f);
        SetBkMode(dc, TRANSPARENT); SetTextColor(dc, RGB(230, 230, 230));
        RECT q = r; int th = DrawTextW(dc, v.state.c_str(), -1, &q, DT_CENTER | DT_CALCRECT); q = {0, std::max(0L, r.bottom / 2 + MulDiv(30, GetDpiForWindow(h), 96) - th), r.right, r.bottom};
        DrawTextW(dc, v.state.c_str(), -1, &q, DT_CENTER); SelectObject(dc, o); DeleteObject(f);
      }
      EndPaint(h, &p); return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_SETCURSOR:
      if (LOWORD(l) != HTCLIENT) break;
      SetCursor(v.rel ? nullptr : v.pic && v.cur ? v.cur : LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW)); return TRUE;
    case WM_MOUSEMOVE:
      if (!v.c->up()) return 0;
      if (v.rel) {
        POINT p; GetCursorPos(&p); int dx = p.x - v.anchor.x, dy = p.y - v.anchor.y; if (!dx && !dy) return 0;
        RECT c; GetClientRect(h, &c); RECT r = picRect(c.right, c.bottom); double s = v.pic ? (double)(v.pic >> 16) / std::max(1L, r.right - r.left) : 1;
        v.relX += dx * s; v.relY += dy * s; int ix = (int)v.relX, iy = (int)v.relY; v.relX -= ix; v.relY -= iy;
        SetCursorPos(v.anchor.x, v.anchor.y);
        if (ix || iy) { Wr o; o.put<uint8_t>(M_MREL).put((int16_t)ix).put((int16_t)iy); v.c->sendMsg(o.b); }
        return 0;
      }
      setPos(GET_X_LPARAM(l), GET_Y_LPARAM(l)); if (nowMs() - v.lastMove >= 4) flushMove();       // otherwise the net thread's tick sends it
      return 0;
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: button(0, true, l); return 0;
    case WM_LBUTTONUP: button(0, false, l); return 0;
    case WM_RBUTTONDOWN: case WM_RBUTTONDBLCLK: button(1, true, l); return 0;
    case WM_RBUTTONUP: button(1, false, l); return 0;
    case WM_MBUTTONDOWN: case WM_MBUTTONDBLCLK: button(2, true, l); return 0;
    case WM_MBUTTONUP: button(2, false, l); return 0;
    case WM_XBUTTONDOWN: case WM_XBUTTONDBLCLK: button(HIWORD(w) == XBUTTON1 ? 3 : 4, true, l); return TRUE;
    case WM_XBUTTONUP: button(HIWORD(w) == XBUTTON1 ? 3 : 4, false, l); return TRUE;
    case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL: {
      int16_t d = GET_WHEEL_DELTA_WPARAM(w); Wr o; o.put<uint8_t>(M_WHEEL).put<int16_t>(m == WM_MOUSEHWHEEL ? d : 0).put<int16_t>(m == WM_MOUSEWHEEL ? d : 0); v.c->sendMsg(o.b); return 0;
    }
    case WM_ACTIVATE: if (LOWORD(w) == WA_INACTIVE) release(); return 0;
    case WM_CLIPBOARDUPDATE: { std::wstring s; if (v.c->up() && GetClipboardOwner() != h && clipGet(h, s) && s != v.clip) { v.clip = s; v.c->sendMsg(clipMsg(s)); } return 0; }
    case WM_COMMAND:
      if (LOWORD(w) == ID_RETRY) { v.ended = false; idleLayout(); v.c->retry(); SetFocus(h); return 0; }
      if (LOWORD(w) == ID_FULL) { v.wantFull = false; fullscreen(); barShow(3000); if (!v.full) ShowWindow(v.bar, SW_HIDE); }
      else if (LOWORD(w) >= ID_MON1 && LOWORD(w) < ID_MON1 + 9) { if (LOWORD(w) - ID_MON1 < v.mons) v.c->sendMsg({M_MONITOR, (uint8_t)(LOWORD(w) - ID_MON1)}); }
      else if (LOWORD(w) == ID_MON) nextMon(); else if (LOWORD(w) == ID_SOUND) {
        v.sound = !v.sound; v.c->setAudio(v.sound);
        ModifyMenuW(v.menu, ID_SOUND, MF_BYCOMMAND | MF_STRING, ID_SOUND, v.sound ? L"音を消す (…+S)" : L"音を出す (…+S)"); if (!v.full) DrawMenuBar(h);
      } else if (LOWORD(w) == ID_QUAL) { setQuality((v.qual + 1) % 3); if (IsWindowVisible(v.bar) || v.full) barShow(2500); }
      else if (LOWORD(w) == ID_QUIT) DestroyWindow(h);
      return 0;
    case WM_TIMER: {
      if (w == 2) {
        barTick();
        if (v.late && nowMs() - v.since > 800) { v.late = false; idleLayout(); }
        if (v.gone && v.full && nowMs() - v.gone > 1500) { v.gone = 0; v.wantFull = true; fullscreen(); ShowWindow(v.bar, SW_HIDE); }      // a short hiccup keeps full screen
        return 0;
      }
      static uint32_t last = nowMs(); uint32_t t = nowMs(), dt = std::max<uint32_t>(1, t - last); last = t;
      if (v.pic && v.c->up()) {
        Stats s = v.c->takeStats(); wchar_t b[256], wi[32] = L""; if (v.wifi >= 0) wsprintfW(wi, L"・Wi-Fi %d%%", v.wifi.load()); uint32_t mb = (uint32_t)((uint64_t)s.bytes * 80 / dt);     // 0.1 Mbps units... bytes*8/dt = kbps
        wsprintfW(b, L"往復 %u ms・揺れ %u ms・再送 %u・%u fps・%u.%u Mbps%s%s", s.rtt, s.sway, s.lost, s.frames * 1000 / dt, mb / 10000, mb / 1000 % 10, wi, v.hwEnc ? L"" : L"（相手はCPUで圧縮中）");
        v.line = b; SetWindowTextW(h, (L"KaruDesk — " + v.line).c_str());
      } else { v.line.clear(); SetWindowTextW(h, L"KaruDesk"); }
      return 0;
    }
    case WM_DISPLAYCHANGE: applyView(); return 0;
    case WM_APP_STATE: {
      std::unique_ptr<std::wstring> s((std::wstring*)l); if (s->empty()) return 0;
      v.state = *s; v.pic = 0; v.buttons = 0; v.ended = false; setRel(false); if (IsWindowVisible(v.canvas)) { v.gone = v.since = nowMs(); v.late = true; }     // the buttons wait a moment: the hand may be in the middle of a click
      ShowWindow(v.canvas, SW_HIDE); idleLayout(); InvalidateRect(h, nullptr, TRUE); return 0;
    }
    case WM_APP_ENDED: v.ended = true; idleLayout(); return 0;
    case WM_APP_SHOW:
      v.gone = 0; v.late = v.ended = false; ShowWindow(v.canvas, SW_SHOWNA); idleLayout(); SetFocus(h); v.c->kick();
      if (v.wantFull && !v.full) fullscreen();       // it was full screen before the line dropped
      v.wantFull = false; return 0;
    case WM_KEYDOWN: if (w == VK_ESCAPE && !v.c->up() && !v.late) DestroyWindow(h); return 0;       // while connected the hook sends keys across instead
    case WM_APP_MSG: {
      std::unique_ptr<Bytes> b((Bytes*)l); Rd r(*b); uint8_t t = r.get<uint8_t>();
      if (t == M_CURSOR) onCursorMsg(r);
      else if (t == M_CLIP && r.n % 2 == 0) { v.clip.assign((const wchar_t*)r.p, r.n / 2); clipSet(h, v.clip); }
      else if (t == M_VIDEOINFO) { r.get<uint32_t>(); v.mons = r.get<uint8_t>(); v.mon = r.get<uint8_t>(); v.hwEnc = r.get<uint8_t>(); monMenu(); }
      else if (t == M_STATUS) { uint8_t c = r.get<uint8_t>(); if (c == 2 && v.qual) setQuality(0); if (c) SendMessageW(h, WM_APP_STATE, 0, (LPARAM) new std::wstring(c == 1 ? L"つながりましたが、相手のPCに映っている画面がありません。\nモニターの電源を確かめてください。" : L"つながりましたが、相手のPCで画面を圧縮できません。")); }
      return 0;
    }
    case WM_DESTROY: PostQuitMessage(0); return 0;
  }
  return DefWindowProcW(h, m, w, l);
}
}  // namespace

int runViewer(HINSTANCE inst, const Key& psk, std::vector<std::string> brokers) {
  Client c(psk, brokers); v.c = &c;
  WNDCLASSW k{}; k.style = CS_DBLCLKS; k.lpfnWndProc = proc; k.hInstance = inst; k.lpszClassName = L"KaruDeskView"; k.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1)); RegisterClassW(&k);
  WNDCLASSW q{}; q.lpfnWndProc = canvasProc; q.hInstance = inst; q.lpszClassName = L"KaruDeskCanvas"; RegisterClassW(&q);
  v.menu = CreateMenu();
  AppendMenuW(v.menu, MF_STRING, ID_FULL, L"全画面 (Ctrl+Alt+Shift+F)"); AppendMenuW(v.menu, MF_STRING, ID_SOUND, L"音を消す (…+S)"); AppendMenuW(v.menu, MF_STRING, ID_QUIT, L"切断 (…+Q)"); InsertMenuW(v.menu, ID_QUIT, MF_BYCOMMAND | MF_STRING, ID_QUAL, L"画質");
  RECT wa; SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0); int W = (wa.right - wa.left) * 9 / 10, H = (wa.bottom - wa.top) * 9 / 10;
  v.w = CreateWindowExW(0, k.lpszClassName, L"KaruDesk", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, wa.left + (wa.right - wa.left - W) / 2, wa.top + (wa.bottom - wa.top - H) / 2, W, H, nullptr, v.menu, inst, nullptr);
  RECT r; GetClientRect(v.w, &r);
  v.canvas = CreateWindowExW(WS_EX_NOPARENTNOTIFY, q.lpszClassName, L"", WS_CHILD, 0, 0, r.right, r.bottom, v.w, nullptr, inst, nullptr);
  v.shut = CreateWindowExW(0, L"BUTTON", L"閉じる (Esc)", WS_CHILD, 0, 0, 10, 10, v.w, (HMENU)(INT_PTR)ID_QUIT, inst, nullptr); v.again = CreateWindowExW(0, L"BUTTON", L"つなぎ直す", WS_CHILD, 0, 0, 10, 10, v.w, (HMENU)(INT_PTR)ID_RETRY, inst, nullptr); idleLayout();
  AddClipboardFormatListener(v.w); SetTimer(v.w, 1, 1000, nullptr);
  WNDCLASSW bk{}; bk.lpfnWndProc = barProc2; bk.hInstance = inst; bk.lpszClassName = L"KaruDeskTop"; bk.hbrBackground = CreateSolidBrush(RGB(32, 32, 36)); bk.hCursor = LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW); RegisterClassW(&bk);
  v.bar = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, bk.lpszClassName, L"", WS_POPUP, 0, 0, 10, 10, v.w, nullptr, inst, nullptr); SetTimer(v.w, 2, 60, nullptr);
  ShowWindow(v.w, SW_SHOW);
  v.hook = SetWindowsHookExW(WH_KEYBOARD_LL, keyHook, inst, 0);
  c.onState = [](const std::wstring& s) { PostMessageW(v.w, WM_APP_STATE, 0, (LPARAM) new std::wstring(s)); };
  c.onMsg = [](const Bytes& b) { PostMessageW(v.w, WM_APP_MSG, 0, (LPARAM) new Bytes(b)); };
  c.onEnded = [] { PostMessageW(v.w, WM_APP_ENDED, 0, 0); };
  c.onTick = [] { flushMove(); };
  c.onPicture = [](Gpu& g, ID3D11Texture2D* t, UINT s, UINT w, UINT h, uint32_t) { if (t) present(g, t, s, w, h); };
  DWORD qv = 0, qn = sizeof qv; RegGetValueW(HKEY_CURRENT_USER, SETTINGS, L"Quality", RRF_RT_REG_DWORD, nullptr, &qv, &qn); setQuality(qv < 3 ? (int)qv : 0);
  FastTimers fast; HANDLE enough = CreateEventW(nullptr, TRUE, FALSE, nullptr); std::thread wifi(wifiLoop, enough);
  c.start();
  MSG m; while (GetMessageW(&m, nullptr, 0, 0) > 0) { TranslateMessage(&m); DispatchMessageW(&m); }
  UnhookWindowsHookEx(v.hook);
  c.stop(); SetEvent(enough); wifi.join(); CloseHandle(enough);
  return 0;
}
