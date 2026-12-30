// QuickSnip - a small, fast replacement for the Windows Snipping Tool.
// Plain Win32 API, one file, no libraries to install.
//
// How it works:
//   1. A tiny background thread watches the keyboard for Print Screen / Win+Shift+S.
//   2. On a press, the main thread copies the whole desktop into memory (the "frozen" picture)
//      and shows it, darkened, in a borderless window that covers every monitor.
//   3. You drag a box. A toolbar appears: draw arrows and shapes on top if you like.
//   4. Ctrl+C (or Enter, double-click, the Copy button) puts the result on the clipboard.
//
// Build (MinGW):  see build.sh next to this file.

#ifndef UNICODE
#define UNICODE
#define _UNICODE
#endif
#define _WIN32_WINNT 0x0A00
#define NOMINMAX
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <shlobj.h>
#include <dwmapi.h>
#include <gdiplus.h>
#include <sddl.h>
#include <taskschd.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#ifndef DWMWA_CLOAK
#define DWMWA_CLOAK 13
#endif
#ifndef DWMWA_CLOAKED
#define DWMWA_CLOAKED 14
#endif
#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x11
#endif

// ---------------------------------------------------------------- constants

static const wchar_t* APP        = L"QuickSnip";
static const wchar_t* MAIN_CLASS = L"QuickSnipMain";
static const wchar_t* MUTEX_NAME = L"Local\\QuickSnip.SingleInstance";
static const wchar_t* REG_APP    = L"Software\\QuickSnip";
static const wchar_t* REG_RUN    = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static const wchar_t* REG_KBD    = L"Control Panel\\Keyboard";
static const wchar_t* VAL_PRTSC  = L"PrintScreenKeyForSnippingEnabled";

enum { WM_APP_SNIP = WM_APP + 1, WM_APP_TRAY, WM_APP_UNUSED, WM_APP_SAVED, WM_APP_TOAST };
enum { HK_PRTSC = 1, HK_ESC = 2, HK_COPY = 3, HK_LAST = 4 };
enum { TM_HEALTH = 1, TM_TOAST = 2, TM_OVERLAY_IDLE = 3, TM_TRAYSNIP = 4, TM_ASKADMIN = 5 };
enum { ID_LAST = 99, ID_SNIP = 100, ID_ADJUST, ID_SAVE, ID_FOLDER, ID_PICKFOLDER, ID_ADMIN, ID_AUTOSTART, ID_EXIT, ID_UNINSTALL };

static const COLORREF ACCENT = RGB(0, 153, 255);
static const UINT OVERLAY_IDLE_MS = 90 * 1000;       // a forgotten overlay closes itself...
static const UINT EDITOR_IDLE_MS  = 15 * 60 * 1000;  // ...but take your time while drawing

// ---------------------------------------------------------------- state

// Hover..Drag = choosing the area. Edit = area chosen, toolbar visible. The last four are "mouse button held".
enum class Mode { Closed, Hover, Drag, Edit, Draw, Button, Move, Resize };
enum { HIT_NONE = 0, HIT_L = 1, HIT_T = 2, HIT_R = 4, HIT_B = 8, HIT_INSIDE = 16 };

struct Surface {              // an in-memory picture we can draw on and read directly
    HDC dc = nullptr; HBITMAP bmp = nullptr; HGDIOBJ old = nullptr;
    DWORD* px = nullptr; int w = 0, h = 0;
    bool create(int W, int H) {
        BITMAPINFO bi = {};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = W; bi.bmiHeader.biHeight = -H;   // negative = top row first
        bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
        dc = CreateCompatibleDC(nullptr);
        if (!dc) return false;
        bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void**)&px, nullptr, 0);
        if (!bmp) { DeleteDC(dc); dc = nullptr; return false; }
        old = SelectObject(dc, bmp); w = W; h = H;
        return true;
    }
    void destroy() {
        if (dc) { SelectObject(dc, old); DeleteObject(bmp); DeleteDC(dc); }
        dc = nullptr; bmp = nullptr; px = nullptr; w = h = 0;
    }
};

static HINSTANCE g_inst;
static HWND g_main, g_overlay, g_toast;
static HICON g_icon;
static UINT g_taskbarCreated;
static bool g_trayOk, g_prtscOk, g_toastInvisibleToCapture;
static bool g_admin;                   // running with admin rights from Program Files (see "admin mode")
static DWORD g_lastTrigger;
static bool g_relaunchNormal;
static wchar_t g_exe[MAX_PATH];

static bool g_optEdit = true, g_optSave, g_optAutostart = true;
static DWORD g_hintsLeft = 5;

static Mode g_mode = Mode::Closed;
static Surface g_shot, g_dim, g_back, g_edit;   // g_edit = g_shot plus your drawings (made on first use)
static int g_vx, g_vy;                 // desktop position of the overlay's top-left
static RECT g_sel; static bool g_hasSel;
static POINT g_anchor, g_last; static bool g_moved;
static bool g_dragFromEdit;            // drawing a new box while the editor was already open
static bool g_clickedBox;              // last press was a plain click on the box (first half of a double-click)
static int g_hit; static RECT g_grabSel; static POINT g_grabPt;
static std::vector<RECT> g_windows;    // front-to-back window rectangles, for click-to-snip
static HWND g_prevFg;
static HFONT g_font; static int g_scale = 96;
static RECT g_hintRc; static bool g_showHint;
static std::wstring g_toastText;

// ---- drawing tools
enum Tool { T_MOVE, T_ARROW, T_BOX, T_CIRCLE, T_LINE, T_PEN, T_MARKER, T_ERASER, T_COUNT };
struct Shape { int tool; COLORREF color; float width; std::vector<Gdiplus::PointF> pts; };
static std::vector<Shape> g_shapes;
static std::vector<std::vector<Shape>> g_past, g_future;   // undo / redo: what the drawing looked like before each step
// The previous snip, kept in memory only (never on disk) so it can be reopened with its drawings.
static struct { Surface shot; std::vector<Shape> shapes; std::vector<std::vector<Shape>> past, future; RECT sel; int vx, vy; } g_lastSnip;
static bool g_copied;
static int g_toolBeforeEraser = T_ARROW;
static Shape g_cur;                     // the one being drawn right now
static int g_tool = T_ARROW, g_size = 1;
static int g_colorIx[2] = { 0, 1 };     // [0] normal tools (red), [1] highlighter (yellow)
static const COLORREF COLORS[] = { RGB(235, 30, 40), RGB(255, 214, 0), RGB(30, 180, 75), RGB(0, 120, 255), RGB(0, 0, 0), RGB(255, 255, 255) };
static const int NCOLORS = 6, SIZES[] = { 3, 5, 9 }, ERASER_SIZES[] = { 12, 24, 44 };

// ---- toolbar
enum { B_TOOL = 0, B_COLOR = 20, B_SIZE = 40, B_UNDO, B_REDO, B_SAVE, B_COPY, B_CLOSE };
struct Button { int id; RECT rc; };
static std::vector<Button> g_btns;
static RECT g_bar; static int g_hot = -1, g_pressed = -1;   // button ids

static int S(int v) { return MulDiv(v, g_scale, 96); }

// ---------------------------------------------------------------- registry helpers

static bool regGet(const wchar_t* key, const wchar_t* name, DWORD& out) {
    DWORD cb = sizeof(out);
    return RegGetValueW(HKEY_CURRENT_USER, key, name, RRF_RT_REG_DWORD, nullptr, &out, &cb) == ERROR_SUCCESS;
}
static void regSet(const wchar_t* key, const wchar_t* name, DWORD v) {
    RegSetKeyValueW(HKEY_CURRENT_USER, key, name, REG_DWORD, &v, sizeof(v));
}
static std::wstring regGetStr(const wchar_t* name) {
    wchar_t buf[1024]; DWORD cb = sizeof(buf);
    return RegGetValueW(HKEY_CURRENT_USER, REG_APP, name, RRF_RT_REG_SZ, nullptr, buf, &cb) == ERROR_SUCCESS ? buf : L"";
}
static void regSetStr(const wchar_t* name, const std::wstring& v) {
    RegSetKeyValueW(HKEY_CURRENT_USER, REG_APP, name, REG_SZ, v.c_str(), (DWORD)((v.size() + 1) * sizeof(wchar_t)));
}
static void loadSettings() {
    DWORD v;
    if (regGet(REG_APP, L"EditAfterSelect", v))  g_optEdit = v != 0;
    if (regGet(REG_APP, L"Tool", v) && v < T_ERASER)           g_tool = (int)v;
    if (regGet(REG_APP, L"Size", v) && v < 3)                  g_size = (int)v;
    if (regGet(REG_APP, L"Color", v) && v < (DWORD)NCOLORS)       g_colorIx[0] = (int)v;
    if (regGet(REG_APP, L"MarkerColor", v) && v < (DWORD)NCOLORS) g_colorIx[1] = (int)v;
    if (regGet(REG_APP, L"SaveToFile", v))       g_optSave = v != 0;
    if (regGet(REG_APP, L"Autostart", v))        g_optAutostart = v != 0;
    if (regGet(REG_APP, L"HintsLeft", v))        g_hintsLeft = v;
}
static bool taskRegister(const std::wstring& exe, const std::wstring& sid, bool atLogon);
static void applyAutostart() {
    if (g_optAutostart && !g_admin) {         // in admin mode the scheduled task starts us instead
        std::wstring cmd = L"\"" + std::wstring(g_exe) + L"\" /run";
        RegSetKeyValueW(HKEY_CURRENT_USER, REG_RUN, APP, REG_SZ, cmd.c_str(), (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteKeyValueW(HKEY_CURRENT_USER, REG_RUN, APP);
    }
}
// Windows 11 has a "Print Screen opens Snipping Tool" switch. Turn it off while we run and
// remember what it was (0, 1, or 2 = "was not set") so Exit can put it back.
static void takePrintScreen() {
    DWORD cur, saved;
    bool has = regGet(REG_KBD, VAL_PRTSC, cur);
    if (has && cur == 0) return;
    if (!regGet(REG_APP, L"OriginalPrtScSetting", saved))
        regSet(REG_APP, L"OriginalPrtScSetting", has ? cur : 2);
    regSet(REG_KBD, VAL_PRTSC, 0);
}
static void givePrintScreenBack() {
    DWORD saved;
    if (!regGet(REG_APP, L"OriginalPrtScSetting", saved)) return;
    if (saved == 2) RegDeleteKeyValueW(HKEY_CURRENT_USER, REG_KBD, VAL_PRTSC);
    else regSet(REG_KBD, VAL_PRTSC, saved);
    RegDeleteKeyValueW(HKEY_CURRENT_USER, REG_APP, L"OriginalPrtScSetting");
}

// ---------------------------------------------------------------- shortcuts
// The two shortcuts are ordinary global hotkeys (RegisterHotKey). No keyboard hook, so a virus
// scanner sees nothing that reads your typing.

static bool isDown(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

// ---------------------------------------------------------------- small helpers

static RECT makeRect(POINT a, POINT b) {      // both corner pixels are included
    return RECT{ std::min(a.x, b.x), std::min(a.y, b.y), std::max(a.x, b.x) + 1, std::max(a.y, b.y) + 1 };
}
static RECT clampToShot(RECT r) {
    RECT all = { 0, 0, g_shot.w, g_shot.h }, out;
    IntersectRect(&out, &r, &all);
    return out;
}
static POINT cursorInOverlay() {
    POINT p; GetCursorPos(&p);
    return POINT{ p.x - g_vx, p.y - g_vy };
}
static RECT monitorRectAt(POINT client) {
    POINT p = { client.x + g_vx, client.y + g_vy };
    MONITORINFO mi = { sizeof(mi) };
    GetMonitorInfoW(MonitorFromPoint(p, MONITOR_DEFAULTTONEAREST), &mi);
    RECT r = mi.rcMonitor;
    OffsetRect(&r, -g_vx, -g_vy);
    return clampToShot(r);
}
static int dpiAt(POINT screen) {
    typedef HRESULT(WINAPI* Fn)(HMONITOR, int, UINT*, UINT*);
    static Fn fn = (Fn)(void*)GetProcAddress(LoadLibraryExW(L"shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32), "GetDpiForMonitor");
    UINT x = 96, y = 96;
    if (fn && SUCCEEDED(fn(MonitorFromPoint(screen, MONITOR_DEFAULTTONEAREST), 0, &x, &y)) && x >= 48) return (int)x;
    return 96;
}
static HFONT makeFont(int dpi) {
    return CreateFontW(-MulDiv(15, dpi, 96), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0,
                       CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
}

// ---------------------------------------------------------------- toast ("Copied 640 x 480")

static void hideToast() {
    KillTimer(g_main, TM_TOAST);
    if (IsWindowVisible(g_toast)) ShowWindow(g_toast, SW_HIDE);
}
static void showToast(const std::wstring& text, UINT ms) {
    g_toastText = text;
    POINT p; GetCursorPos(&p);
    MONITORINFO mi = { sizeof(mi) };
    GetMonitorInfoW(MonitorFromPoint(p, MONITOR_DEFAULTTONEAREST), &mi);
    int dpi = dpiAt(p);
    HFONT f = makeFont(dpi);
    HDC dc = GetDC(g_toast);
    HGDIOBJ of = SelectObject(dc, f);
    SIZE sz; GetTextExtentPoint32W(dc, text.c_str(), (int)text.size(), &sz);
    SelectObject(dc, of); ReleaseDC(g_toast, dc); DeleteObject(f);
    int w = sz.cx + MulDiv(36, dpi, 96), h = sz.cy + MulDiv(18, dpi, 96);
    int x = (mi.rcWork.left + mi.rcWork.right - w) / 2, y = mi.rcWork.bottom - h - MulDiv(40, dpi, 96);
    SetWindowRgn(g_toast, CreateRoundRectRgn(0, 0, w + 1, h + 1, h / 2, h / 2), FALSE);
    SetWindowPos(g_toast, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    InvalidateRect(g_toast, nullptr, FALSE);
    UpdateWindow(g_toast);
    SetTimer(g_main, TM_TOAST, ms, nullptr);
}
static LRESULT CALLBACK toastProc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    if (m == WM_PAINT) {
        PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps);
        RECT rc; GetClientRect(h, &rc);
        HBRUSH b = CreateSolidBrush(RGB(32, 32, 32)); FillRect(dc, &rc, b); DeleteObject(b);
        POINT p = { 0, 0 }; ClientToScreen(h, &p);
        HFONT f = makeFont(dpiAt(p)); HGDIOBJ of = SelectObject(dc, f);
        SetBkMode(dc, TRANSPARENT); SetTextColor(dc, RGB(255, 255, 255));
        DrawTextW(dc, g_toastText.c_str(), -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(dc, of); DeleteObject(f);
        EndPaint(h, &ps);
        return 0;
    }
    if (m == WM_DPICHANGED) return 0;
    return DefWindowProcW(h, m, wp, lp);
}

// ---------------------------------------------------------------- saving PNG files (optional)

static bool isFolder(const std::wstring& p) {
    const DWORD a = p.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}
// The folder you chose in the tray menu; Pictures\QuickSnip until you choose one, or if yours is gone (USB stick...).
static std::wstring snipFolder() {
    std::wstring dir = regGetStr(L"SaveFolder");
    if (isFolder(dir)) return dir;
    dir.clear();
    PWSTR p = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Pictures, KF_FLAG_CREATE, nullptr, &p))) dir = p;
    CoTaskMemFree(p);
    if (dir.empty()) return dir;
    dir += L"\\QuickSnip";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}
static std::wstring snipName() {
    SYSTEMTIME t; GetLocalTime(&t);
    wchar_t name[80];
    swprintf(name, 80, L"Snip %04d-%02d-%02d %02d-%02d-%02d-%03d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    return name;
}
static bool writeImage(std::vector<BYTE>& dib, const std::wstring& path) {     // .jpg / .jpeg, otherwise PNG
    static const CLSID png = { 0x557cf406, 0x1a04, 0x11d3, { 0x9a, 0x73, 0x00, 0x00, 0xf8, 0x1e, 0xf3, 0x2e } };
    static const CLSID jpg = { 0x557cf401, 0x1a04, 0x11d3, { 0x9a, 0x73, 0x00, 0x00, 0xf8, 0x1e, 0xf3, 0x2e } };
    static const GUID quality = { 0x1d5be4b5, 0xfa4a, 0x452d, { 0x9c, 0xdd, 0x5d, 0xb3, 0x51, 0x05, 0xe7, 0xeb } };
    const size_t dot = path.find_last_of(L'.');
    const std::wstring ext = dot == std::wstring::npos ? L"" : path.substr(dot);
    const bool isJpg = !_wcsicmp(ext.c_str(), L".jpg") || !_wcsicmp(ext.c_str(), L".jpeg");
    ULONG q = 95;
    Gdiplus::EncoderParameters ep; ep.Count = 1;
    ep.Parameter[0].Guid = quality; ep.Parameter[0].NumberOfValues = 1;
    ep.Parameter[0].Type = Gdiplus::EncoderParameterValueTypeLong; ep.Parameter[0].Value = &q;
    Gdiplus::Bitmap b((BITMAPINFO*)dib.data(), dib.data() + sizeof(BITMAPINFOHEADER));
    return b.GetLastStatus() == Gdiplus::Ok && b.Save(path.c_str(), isJpg ? &jpg : &png, isJpg ? &ep : nullptr) == Gdiplus::Ok;
}
// Helper threads may not touch windows of the main thread, so they mail it the text to show.
static void postToast(const std::wstring& t, UINT ms) {
    std::wstring* p = new std::wstring(t);
    if (!PostMessageW(g_main, WM_APP_TOAST, ms, (LPARAM)p)) delete p;
}
static std::wstring shortPath(const std::wstring& p) { return p.size() <= 70 ? p : p.substr(0, 25) + L"..." + p.substr(p.size() - 42); }

// Runs on its own thread so writing a big PNG never delays the next snip.
static void autoSave(std::vector<BYTE> dib) {
    const std::wstring dir = snipFolder();
    if (!dir.empty() && writeImage(dib, dir + L"\\" + snipName() + L".png")) postToast(L"Copied and saved to  " + shortPath(dir), 1800);
    else postToast(L"Copied, but the file could not be saved to  " + shortPath(dir), 4000);
}
// The normal Windows "Save as" / "Select folder" window. Returns "" when cancelled.
static std::wstring fileDialog(bool pickFolder, const std::wstring& startIn, bool& failed) {
    std::wstring result;
    failed = true;
    POINT c; GetCursorPos(&c);
    HWND owner = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"Static", APP, WS_POPUP | WS_VISIBLE, c.x, c.y, 0, 0, nullptr, nullptr, g_inst, nullptr);
    SetForegroundWindow(owner);               // so the dialog opens in front
    IFileDialog* d = nullptr;
    if (SUCCEEDED(CoCreateInstance(pickFolder ? CLSID_FileOpenDialog : CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&d)))) {
        DWORD o = 0; d->GetOptions(&o);
        o |= FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR | (pickFolder ? FOS_PICKFOLDERS : FOS_OVERWRITEPROMPT);
        d->SetOptions(o);
        IShellItem* dir = nullptr;
        if (SUCCEEDED(SHCreateItemFromParsingName(startIn.c_str(), nullptr, IID_PPV_ARGS(&dir)))) { d->SetFolder(dir); dir->Release(); }
        if (!pickFolder) {
            static const COMDLG_FILTERSPEC types[] = { { L"PNG image", L"*.png" }, { L"JPEG image", L"*.jpg;*.jpeg" } };
            d->SetFileTypes(2, types); d->SetFileTypeIndex(1); d->SetDefaultExtension(L"png");
            d->SetFileName(snipName().c_str());
        }
        d->SetTitle(pickFolder ? L"Choose where QuickSnip saves snips" : L"Save snip");
        const HRESULT hr = d->Show(owner);
        failed = FAILED(hr) && hr != HRESULT_FROM_WIN32(ERROR_CANCELLED);
        IShellItem* it = nullptr;
        if (SUCCEEDED(hr) && SUCCEEDED(d->GetResult(&it))) {
            PWSTR p = nullptr;
            if (SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &p))) result = p;
            CoTaskMemFree(p); it->Release();
        }
        d->Release();
    }
    DestroyWindow(owner);
    return result;
}
// Ctrl+S / the save button: ask where. Starts in the folder used last time.
static void saveAs(std::vector<BYTE> dib) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    std::wstring start = regGetStr(L"LastSaveAs");
    if (!isFolder(start)) start = snipFolder();
    bool failed;
    const std::wstring path = fileDialog(false, start, failed);
    if (failed) postToast(L"Copied, but Windows could not open the Save window", 4000);
    else if (path.empty()) postToast(L"Copied, not saved", 1500);
    else if (writeImage(dib, path)) {
        regSetStr(L"LastSaveAs", path.substr(0, path.find_last_of(L'\\') + 1));
        postToast(L"Saved  " + shortPath(path), 2200);
    } else postToast(L"Copied, but could not save  " + shortPath(path), 4000);
    CoUninitialize();
}
static void pickFolder() {                    // tray menu: the folder for "save every snip"
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    bool failed;
    const std::wstring dir = fileDialog(true, snipFolder(), failed);
    if (!dir.empty()) {
        regSetStr(L"SaveFolder", dir); regSetStr(L"LastSaveAs", dir);
        postToast(L"Snips will be saved to  " + shortPath(dir), 2500);
    }
    CoUninitialize();
}

// ---------------------------------------------------------------- finishing a snip

static void closeOverlay(bool keepFocus = false) {
    if (g_mode == Mode::Closed) return;
    const bool keep = g_copied || g_mode >= Mode::Edit || g_dragFromEdit;      // a snip that was only cancelled is not worth keeping
    g_mode = Mode::Closed;                    // first, so nothing below can re-enter
    UnregisterHotKey(g_main, HK_ESC);
    UnregisterHotKey(g_main, HK_COPY);        // give Ctrl+C back to everyone else
    KillTimer(g_overlay, TM_OVERLAY_IDLE);
    if (GetCapture() == g_overlay) ReleaseCapture();
    if (keepFocus) SetForegroundWindow(g_main);     // a Save window is about to open
    else if (GetForegroundWindow() == g_overlay && IsWindow(g_prevFg)) SetForegroundWindow(g_prevFg);
    ShowWindow(g_overlay, SW_HIDE);
    if (keep) {
        g_lastSnip.shot.destroy();
        g_lastSnip.shot = g_shot; g_shot = Surface();         // hand the picture over instead of copying it
        g_lastSnip.shapes.swap(g_shapes); g_lastSnip.past.swap(g_past); g_lastSnip.future.swap(g_future);
        g_lastSnip.sel = g_dragFromEdit ? g_grabSel : g_sel;
        g_lastSnip.vx = g_vx; g_lastSnip.vy = g_vy;
    }
    g_copied = false;
    g_shot.destroy(); g_dim.destroy(); g_back.destroy(); g_edit.destroy();
    g_windows.clear(); g_shapes.clear(); g_past.clear(); g_future.clear(); g_cur.pts.clear(); g_btns.clear();
    g_hot = g_pressed = -1; g_dragFromEdit = false;
    if (g_font) { DeleteObject(g_font); g_font = nullptr; }
    g_hasSel = false;
}

static bool putOnClipboard(HGLOBAL mem) {
    // Another program can hold the clipboard for a moment, so keep trying for about a second.
    for (int i = 0; i < 50; i++) {
        if (OpenClipboard(g_main)) {
            bool ok = EmptyClipboard() && SetClipboardData(CF_DIB, mem);
            CloseClipboard();
            if (ok) return true;              // the clipboard owns the memory now
        }
        Sleep(20);
    }
    return false;
}

static void setMode(Mode m);
static void setSel(const RECT& r);
static void commitShape();

static void finishSnip(RECT r, bool askWhere) {
    if (g_mode == Mode::Closed) return;
    if (g_mode == Mode::Draw) commitShape();  // Ctrl+C in the middle of a stroke keeps the stroke
    r = clampToShot(r);
    const int w = r.right - r.left, h = r.bottom - r.top;
    if (w < 1 || h < 1) { closeOverlay(); return; }
    GdiFlush();                               // make sure every drawing has really reached memory
    const Surface& from = g_edit.px ? g_edit : g_shot;

    // 24-bit bitmap: the format every program can paste, with no transparency surprises.
    const size_t stride = ((size_t)w * 3 + 3) & ~(size_t)3, total = sizeof(BITMAPINFOHEADER) + stride * h;
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, total);
    BYTE* p = mem ? (BYTE*)GlobalLock(mem) : nullptr;
    if (!p) { if (mem) GlobalFree(mem); showToast(L"Not enough memory for that snip", 2500); return; }
    BITMAPINFOHEADER* bh = (BITMAPINFOHEADER*)p;
    ZeroMemory(bh, sizeof(*bh));
    bh->biSize = sizeof(*bh); bh->biWidth = w; bh->biHeight = h; bh->biPlanes = 1;
    bh->biBitCount = 24; bh->biSizeImage = (DWORD)(stride * h);
    for (int y = 0; y < h; y++) {
        const BYTE* s = (const BYTE*)(from.px + (size_t)(r.bottom - 1 - y) * from.w + r.left);
        BYTE* d = p + sizeof(*bh) + stride * y;
        for (int x = 0; x < w; x++, s += 4, d += 3) { d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; }
        for (size_t x = (size_t)w * 3; x < stride; x++) *d++ = 0;
    }
    const bool save = g_optSave || askWhere;
    std::vector<BYTE> copy;
    if (save) copy.assign(p, p + total);
    GlobalUnlock(mem);

    // Close only after the clipboard has really accepted the picture, so a snip is never lost.
    if (!putOnClipboard(mem)) {
        GlobalFree(mem);
        if (GetCapture() == g_overlay) { g_mode = Mode::Edit; ReleaseCapture(); }
        setSel(r); setMode(Mode::Edit);
        showToast(L"Another program is blocking the clipboard. Press Ctrl+C again.", 4000);
        return;
    }
    g_sel = r; g_copied = true; g_dragFromEdit = false;
    closeOverlay(askWhere);
    showToast(L"Copied  " + std::to_wstring(w) + L" \u00D7 " + std::to_wstring(h), 1100);
    if (save) std::thread(askWhere ? saveAs : autoSave, std::move(copy)).detach();
}

// ---------------------------------------------------------------- shapes

static bool freehand(int tool) { return tool == T_PEN || tool == T_MARKER || tool == T_ERASER; }
static float headLen(float w) { return w * 3.4f + 10.0f; }
static float shapeWidth(int tool) { if (tool == T_ERASER) return (float)S(ERASER_SIZES[g_size]); return (float)S(SIZES[g_size]) * (tool == T_MARKER ? 4.0f : 1.0f); }
static COLORREF toolColor(int tool) { return COLORS[g_colorIx[tool == T_MARKER]]; }

typedef Gdiplus::PointF Pt;

// A small, precise painter. For every pixel it works out the exact distance to the shape and turns
// that into 0..255 "how much of this pixel is covered". That gives perfectly smooth, symmetric edges.
// One shape = begin(), any number of parts, blend(). Overlapping parts merge without seams.
struct Painter {
    RECT rc = {}; int w = 0;
    std::vector<BYTE> cov;
    static float seg(float px, float py, Pt a, Pt b) {          // distance from a point to a line segment
        const float dx = b.X - a.X, dy = b.Y - a.Y, l2 = dx * dx + dy * dy;
        const float t = l2 > 0 ? std::max(0.0f, std::min(1.0f, ((px - a.X) * dx + (py - a.Y) * dy) / l2)) : 0;
        const float ex = px - a.X - t * dx, ey = py - a.Y - t * dy;
        return std::sqrt(ex * ex + ey * ey);
    }
    bool begin(RECT bounds, RECT clip) {
        if (!IntersectRect(&rc, &bounds, &clip)) return false;
        w = rc.right - rc.left;
        cov.assign((size_t)w * (rc.bottom - rc.top), 0);
        return true;
    }
    void put(int x, int y, float dist) {                        // dist < 0 = inside
        const float c = 0.5f - dist;
        if (c <= 0) return;
        BYTE v = c >= 1 ? 255 : (BYTE)(c * 255 + 0.5f), &o = cov[(size_t)(y - rc.top) * w + (x - rc.left)];
        if (v > o) o = v;
    }
    template <class F> void area(float x0, float y0, float x1, float y1, F dist) {
        const int l = std::max((int)rc.left, (int)std::floor(x0)), t = std::max((int)rc.top, (int)std::floor(y0));
        const int r = std::min((int)rc.right - 1, (int)std::ceil(x1)), b = std::min((int)rc.bottom - 1, (int)std::ceil(y1));
        for (int y = t; y <= b; y++) for (int x = l; x <= r; x++) put(x, y, dist((float)x, (float)y));
    }
    void line(Pt a, Pt b, float width) {                        // round ends
        const float R = width / 2, m = R + 1;
        const int t = std::max((int)rc.top, (int)std::floor(std::min(a.Y, b.Y) - m)), e = std::min((int)rc.bottom - 1, (int)std::ceil(std::max(a.Y, b.Y) + m));
        const float x0 = std::min(a.X, b.X) - m, x1 = std::max(a.X, b.X) + m, dx = b.X - a.X, dy = b.Y - a.Y, len = std::sqrt(dx * dx + dy * dy);
        for (int y = t; y <= e; y++) {
            float l = x0, r = x1;
            if (std::fabs(dy) > 0.01f) {                        // only visit the pixels near the line in this row
                const float c = a.X + (y - a.Y) * dx / dy, h = m * len / std::fabs(dy) + 1;
                l = std::max(l, c - h); r = std::min(r, c + h);
            }
            for (int x = std::max((int)rc.left, (int)std::floor(l)), z = std::min((int)rc.right - 1, (int)std::ceil(r)); x <= z; x++)
                put(x, y, seg((float)x, (float)y, a, b) - R);
        }
    }
    void path(const Pt* p, size_t n, float width, bool closed = false) {
        for (size_t i = 0; i + 1 < n; i++) line(p[i], p[i + 1], width);
        if (closed && n > 2) line(p[n - 1], p[0], width);
    }
    void arc(Pt c, float rx, float ry, float a0, float a1, float width) {      // angles in degrees
        const int n = std::max(8, (int)(std::sqrt(std::max(rx, ry)) * 6 * std::fabs(a1 - a0) / 360) + 4);
        Pt q(c.X + rx * std::cos(a0 * 0.01745329f), c.Y + ry * std::sin(a0 * 0.01745329f));
        for (int i = 1; i <= n; i++) {
            const float a = (a0 + (a1 - a0) * i / n) * 0.01745329f;
            Pt k(c.X + rx * std::cos(a), c.Y + ry * std::sin(a));
            line(q, k, width); q = k;
        }
    }
    void polygon(const Pt* p, int n, float round = 0) {         // filled
        float l = 1e9f, t = 1e9f, r = -1e9f, b = -1e9f;
        for (int i = 0; i < n; i++) { l = std::min(l, p[i].X); r = std::max(r, p[i].X); t = std::min(t, p[i].Y); b = std::max(b, p[i].Y); }
        const float m = round + 1;
        area(l - m, t - m, r + m, b + m, [&](float x, float y) {
            float d = 1e9f; bool in = false;
            for (int i = 0, j = n - 1; i < n; j = i++) {
                d = std::min(d, seg(x, y, p[i], p[j]));
                if ((p[i].Y > y) != (p[j].Y > y) && x < (p[j].X - p[i].X) * (y - p[i].Y) / (p[j].Y - p[i].Y) + p[i].X) in = !in;
            }
            return (in ? -d : d) - round;
        });
    }
    void disc(Pt c, float R) { area(c.X - R - 1, c.Y - R - 1, c.X + R + 1, c.Y + R + 1, [&](float x, float y) { return std::sqrt((x - c.X) * (x - c.X) + (y - c.Y) * (y - c.Y)) - R; }); }
    void roundRect(RECT q, float rad) {                         // filled; q uses normal RECT edges
        const float cx = (q.left + q.right - 1) / 2.0f, cy = (q.top + q.bottom - 1) / 2.0f, hx = (q.right - q.left) / 2.0f - rad, hy = (q.bottom - q.top) / 2.0f - rad;
        area((float)q.left, (float)q.top, (float)q.right, (float)q.bottom, [&](float x, float y) {
            const float ax = std::fabs(x - cx) - hx, ay = std::fabs(y - cy) - hy, ox = std::max(ax, 0.0f), oy = std::max(ay, 0.0f);
            return std::sqrt(ox * ox + oy * oy) + std::min(std::max(ax, ay), 0.0f) - rad;
        });
    }
    // Eraser: brings the untouched screenshot back wherever the brush went. Returns whether anything changed.
    bool restore(Surface& dst, const Surface& original) {
        bool changed = false;
        for (int y = rc.top; y < rc.bottom; y++) {
            const BYTE* m = &cov[(size_t)(y - rc.top) * w];
            BYTE* d = (BYTE*)(dst.px + (size_t)y * dst.w + rc.left);
            const BYTE* o = (const BYTE*)(original.px + (size_t)y * original.w + rc.left);
            for (int x = 0; x < w; x++, d += 4, o += 4) if (m[x]) for (int i = 0; i < 3; i++) if (d[i] != o[i]) {
                d[i] = (BYTE)((d[i] * (255 - m[x]) + o[i] * m[x] + 127) / 255);
                changed = true;
            }
        }
        return changed;
    }
    void blend(Surface& dst, COLORREF c, int alpha = 255) {
        const int cr = GetRValue(c), cg = GetGValue(c), cb = GetBValue(c);
        for (int y = rc.top; y < rc.bottom; y++) {
            const BYTE* m = &cov[(size_t)(y - rc.top) * w];
            BYTE* d = (BYTE*)(dst.px + (size_t)y * dst.w + rc.left);
            for (int x = 0; x < w; x++, d += 4) if (m[x]) {
                const int a = m[x] * alpha;                     // 0..65025
                d[0] = (BYTE)((d[0] * (65025 - a) + cb * a + 32512) / 65025);
                d[1] = (BYTE)((d[1] * (65025 - a) + cg * a + 32512) / 65025);
                d[2] = (BYTE)((d[2] * (65025 - a) + cr * a + 32512) / 65025);
            }
        }
    }
};
static Painter g_paint;

static void arrowParts(Painter& p, Pt a, Pt b, float w) {
    float dx = b.X - a.X, dy = b.Y - a.Y, len = std::sqrt(dx * dx + dy * dy);
    if (len < 1) return;
    dx /= len; dy /= len;
    const float hl = std::min(headLen(w), len), hw = hl * 0.48f, rd = std::min(w * 0.3f, hl * 0.12f);   // rd = softened corners
    const Pt tip(b.X - dx * rd * 2, b.Y - dy * rd * 2), base(b.X - dx * (hl - rd), b.Y - dy * (hl - rd));
    const Pt head[3] = { tip, Pt(base.X - dy * (hw - rd), base.Y + dx * (hw - rd)), Pt(base.X + dy * (hw - rd), base.Y - dx * (hw - rd)) };
    p.polygon(head, 3, rd);
    if (len > hl) p.line(a, Pt(b.X - dx * hl * 0.7f, b.Y - dy * hl * 0.7f), w);
}
static RECT ptsBounds(const Shape& s, size_t first);
static bool drawShape(Surface& dst, const Shape& s, RECT clip) {
    if (s.pts.size() < 2) return false;
    GdiFlush();
    Painter& p = g_paint;
    if (!p.begin(ptsBounds(s, 0), clampToShot(clip))) return false;
    const Pt a = s.pts.front(), b = s.pts.back();
    const float w = s.width;
    switch (s.tool) {
    case T_ARROW: arrowParts(p, a, b, w); break;
    case T_LINE: p.line(a, b, w); break;
    case T_BOX: { const Pt q[4] = { a, Pt(b.X, a.Y), b, Pt(a.X, b.Y) }; p.path(q, 4, w, true); break; }
    case T_CIRCLE: p.arc(Pt((a.X + b.X) / 2, (a.Y + b.Y) / 2), std::fabs(b.X - a.X) / 2, std::fabs(b.Y - a.Y) / 2, 0, 360, w); break;
    default: {                                // pen, highlighter: a smooth curve through the mouse points
        const std::vector<Pt>& v = s.pts;
        auto mid = [](Pt x, Pt y) { return Pt((x.X + y.X) / 2, (x.Y + y.Y) / 2); };
        Pt from = mid(v[0], v[1]);
        p.line(v[0], from, w);
        for (size_t i = 1; i + 1 < v.size(); i++) {
            const Pt to = mid(v[i], v[i + 1]);
            const int n = std::max(2, std::min(24, (int)((std::fabs(to.X - from.X) + std::fabs(to.Y - from.Y)) / 4)));
            Pt q = from;
            for (int k = 1; k <= n; k++) {
                const float t = (float)k / n, u = 1 - t;
                Pt z(u * u * from.X + 2 * u * t * v[i].X + t * t * to.X, u * u * from.Y + 2 * u * t * v[i].Y + t * t * to.Y);
                p.line(q, z, w); q = z;
            }
            from = to;
        }
        p.line(from, v.back(), w);
    } }
    if (s.tool == T_ERASER) return p.restore(dst, g_shot);
    p.blend(dst, s.color, s.tool == T_MARKER ? 105 : 255);
    return true;
}
static RECT ptsBounds(const Shape& s, size_t first) {
    float l = 1e9f, t = 1e9f, r = -1e9f, b = -1e9f;
    for (size_t i = first; i < s.pts.size(); i++) {
        l = std::min(l, s.pts[i].X); r = std::max(r, s.pts[i].X);
        t = std::min(t, s.pts[i].Y); b = std::max(b, s.pts[i].Y);
    }
    if (l > r) return RECT{};
    float m = s.width + 3 + (s.tool == T_ARROW ? headLen(s.width) : 0);
    return RECT{ (LONG)(l - m), (LONG)(t - m), (LONG)(r + m), (LONG)(b + m) };
}
static void invalidateShape(const Shape& s, size_t first = 0) {
    RECT r = ptsBounds(s, first);
    if (!IsRectEmpty(&r)) InvalidateRect(g_overlay, &r, FALSE);
}
static void invalidateBar() { if (!g_btns.empty()) InvalidateRect(g_overlay, &g_bar, FALSE); }

static bool ensureEdit() {
    if (g_edit.px) return true;
    if (!g_edit.create(g_shot.w, g_shot.h)) { showToast(L"Not enough memory to draw on this snip", 2500); return false; }
    BitBlt(g_edit.dc, 0, 0, g_shot.w, g_shot.h, g_shot.dc, 0, 0, SRCCOPY);
    return true;
}
static bool bake(const Shape& s) { return drawShape(g_edit, s, RECT{ 0, 0, g_edit.w, g_edit.h }); }
static void remember() {                      // call before every change to the drawing
    g_past.push_back(g_shapes); g_future.clear();
    if (g_past.size() > 200) g_past.erase(g_past.begin());
}
static void redrawAll() {                     // rebuild the picture from the untouched screenshot
    if (!ensureEdit()) return;
    BitBlt(g_edit.dc, 0, 0, g_shot.w, g_shot.h, g_shot.dc, 0, 0, SRCCOPY);
    for (const Shape& s : g_shapes) bake(s);
    InvalidateRect(g_overlay, &g_sel, FALSE); invalidateBar();
}
static void commitShape() {
    Shape s = std::move(g_cur); g_cur.pts.clear();
    if (s.pts.size() < 2 || !ensureEdit()) { invalidateShape(s); return; }
    const bool changed = bake(s);
    invalidateShape(s);
    if (!changed) return;                     // the eraser touched no drawing: nothing to undo later
    remember(); invalidateBar();
    g_shapes.push_back(std::move(s));
}
static void undo() {
    if (g_past.empty()) return;
    g_future.push_back(std::move(g_shapes)); g_shapes = std::move(g_past.back()); g_past.pop_back();
    redrawAll();
}
static void redo() {
    if (g_future.empty()) return;
    g_past.push_back(std::move(g_shapes)); g_shapes = std::move(g_future.back()); g_future.pop_back();
    redrawAll();
}
static void extendShape(POINT p, bool shift) {
    if (g_cur.pts.empty()) return;
    Gdiplus::PointF a = g_cur.pts.front(), b((float)p.x, (float)p.y);
    if (shift) {                              // Shift = perfectly straight / square / round
        float dx = b.X - a.X, dy = b.Y - a.Y;
        if (g_cur.tool == T_BOX || g_cur.tool == T_CIRCLE) {
            float m = std::max(std::fabs(dx), std::fabs(dy));
            b = Gdiplus::PointF(a.X + (dx < 0 ? -m : m), a.Y + (dy < 0 ? -m : m));
        } else {
            const float step = 3.14159265f / 4, ang = std::round(std::atan2(dy, dx) / step) * step, len = std::sqrt(dx * dx + dy * dy);
            b = Gdiplus::PointF(a.X + std::cos(ang) * len, a.Y + std::sin(ang) * len);
        }
    }
    if (freehand(g_cur.tool) && !shift) {
        const Pt last = g_cur.pts.back();     // skip tiny steps: they only add jitter
        if (g_cur.pts.size() > 1 && std::fabs(b.X - last.X) + std::fabs(b.Y - last.Y) < 3) return;
        g_cur.pts.push_back(b);
        invalidateShape(g_cur, g_cur.pts.size() > 4 ? g_cur.pts.size() - 4 : 0);
    } else {
        invalidateShape(g_cur);
        g_cur.pts.resize(1); g_cur.pts.push_back(b);
        invalidateShape(g_cur);
    }
}

// ---------------------------------------------------------------- drawing the overlay

static std::wstring labelText() {
    std::wstring t = std::to_wstring(g_sel.right - g_sel.left) + L" \u00D7 " + std::to_wstring(g_sel.bottom - g_sel.top);
    if (g_mode >= Mode::Edit) t += L"    Ctrl+C = copy    Esc = cancel";
    return t;
}
static RECT textBox(const std::wstring& t) {  // size of a label, at 0,0
    SIZE sz; HGDIOBJ of = SelectObject(g_back.dc, g_font);
    GetTextExtentPoint32W(g_back.dc, t.c_str(), (int)t.size(), &sz);
    SelectObject(g_back.dc, of);
    return RECT{ 0, 0, sz.cx + S(16), sz.cy + S(8) };
}
static RECT labelRect() {
    RECT b = textBox(labelText()), mon = monitorRectAt(POINT{ g_sel.left, g_sel.top });
    int x = std::max(mon.left, std::min(g_sel.left, mon.right - b.right));
    int y = g_sel.top - b.bottom - S(8);
    if (y < mon.top) y = g_sel.top + S(8);
    OffsetRect(&b, x, y);
    return b;
}
static void fillRound(RECT r, float rad, COLORREF c) {      // on the screen buffer
    GdiFlush();
    if (g_paint.begin(r, RECT{ 0, 0, g_back.w, g_back.h })) { g_paint.roundRect(r, rad); g_paint.blend(g_back, c); }
}
static void fillDisc(Pt c, float R, COLORREF col) {
    GdiFlush();
    const RECT q = { (LONG)(c.X - R - 2), (LONG)(c.Y - R - 2), (LONG)(c.X + R + 3), (LONG)(c.Y + R + 3) };
    if (g_paint.begin(q, RECT{ 0, 0, g_back.w, g_back.h })) { g_paint.disc(c, R); g_paint.blend(g_back, col); }
}
static void drawLabel(RECT r, const std::wstring& t) {
    fillRound(r, (float)S(5), RGB(28, 28, 30));
    HGDIOBJ of = SelectObject(g_back.dc, g_font);
    SetBkMode(g_back.dc, TRANSPARENT); SetTextColor(g_back.dc, RGB(255, 255, 255));
    DrawTextW(g_back.dc, t.c_str(), -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(g_back.dc, of);
}
static const wchar_t* HINT = L"Drag = select    Click = whole window    Print Screen again = full screen    Esc = cancel";

// ---------------------------------------------------------------- toolbar

static bool barVisible() { return g_mode == Mode::Edit || g_mode == Mode::Draw || g_mode == Mode::Button; }

static void layoutBar() {
    g_btns.clear();
    if (!barVisible() || !g_hasSel) return;
    const RECT mon = monitorRectAt(POINT{ std::max(g_sel.left, g_sel.right - 1), std::max(g_sel.top, g_sel.bottom - 1) });
    // Widths in 1/10 of a button, so everything shrinks together on a narrow screen.
    struct Item { int id, w, gap; };
    std::vector<Item> items;
    for (int i = 0; i < T_COUNT; i++) items.push_back({ B_TOOL + i, 10, 0 });
    for (int i = 0; i < NCOLORS; i++) items.push_back({ B_COLOR + i, 7, i ? 0 : 3 });
    items.push_back({ B_SIZE, 10, 3 });
    items.push_back({ B_UNDO, 10, 3 }); items.push_back({ B_REDO, 10, 0 });
    items.push_back({ B_SAVE, 10, 3 }); items.push_back({ B_COPY, 20, 0 }); items.push_back({ B_CLOSE, 10, 0 });
    int units = 4; for (const Item& i : items) units += i.w + i.gap;
    const int b = std::min(S(36), (int)(mon.right - mon.left - S(8)) * 10 / units), pad = b / 5;
    const int w = units * b / 10, h = b + 2 * pad, gap = S(12);
    int x = g_sel.right - w, y = g_sel.bottom + gap;
    if (y + h > mon.bottom) y = g_sel.top - gap - h - S(32);         // no room below: go above the size label
    if (y < mon.top) y = std::min(g_sel.bottom, mon.bottom) - gap - h;    // no room there either: inside the box
    x = std::max((int)mon.left + S(4), std::min(x, (int)mon.right - S(4) - w));
    y = std::max((int)mon.top, std::min(y, (int)mon.bottom - h));
    g_bar = RECT{ x, y, x + w, y + h };
    int u = 2;
    for (const Item& i : items) {
        u += i.gap;
        g_btns.push_back({ i.id, RECT{ x + u * b / 10, y + pad, x + (u + i.w) * b / 10, y + pad + b } });
        u += i.w;
    }
}
static int buttonAt(POINT p) {                // -1 = not on the bar, -2 = on the bar between buttons
    if (g_btns.empty() || !PtInRect(&g_bar, p)) return -1;
    for (const Button& b : g_btns) if (PtInRect(&b.rc, p)) return b.id;
    return -2;
}
static const wchar_t* tipText(int id) {
    static const wchar_t* tools[] = { L"Move the box  (V)", L"Arrow  (A)", L"Box  (R)", L"Circle  (E)", L"Line  (L)", L"Pen  (P)", L"Highlighter  (H)", L"Eraser  (X)" };
    static const wchar_t* colors[] = { L"Red  (1)", L"Yellow  (2)", L"Green  (3)", L"Blue  (4)", L"Black  (5)", L"White  (6)" };
    if (id >= 0 && id < T_COUNT) return tools[id];
    if (id >= B_COLOR && id < B_COLOR + NCOLORS) return colors[id - B_COLOR];
    switch (id) {
    case B_SIZE: return L"Thickness  (mouse wheel)";
    case B_UNDO: return L"Undo  (Ctrl+Z)";
    case B_REDO: return L"Redo  (Ctrl+Y)";
    case B_SAVE: return L"Save as...  (Ctrl+S)";
    case B_COPY: return L"Copy  (Ctrl+C or Enter)";
    case B_CLOSE: return L"Cancel  (Esc)";
    }
    return L"";
}
static RECT tipRect() {
    for (const Button& b : g_btns) if (b.id == g_hot) {
        RECT r = textBox(tipText(g_hot)), mon = monitorRectAt(POINT{ b.rc.left, b.rc.top });
        int x = (b.rc.left + b.rc.right - r.right) / 2, y = g_bar.bottom + S(6);
        if (y + r.bottom > mon.bottom) y = g_bar.top - S(6) - r.bottom;
        x = std::max((int)mon.left, std::min(x, (int)(mon.right - r.right)));
        OffsetRect(&r, x, y);
        return r;
    }
    return RECT{};
}
static void setHot(int id) {
    if (id == g_hot) return;
    RECT r = tipRect(); if (!IsRectEmpty(&r)) InvalidateRect(g_overlay, &r, FALSE);
    g_hot = id;
    r = tipRect(); if (!IsRectEmpty(&r)) InvalidateRect(g_overlay, &r, FALSE);
    invalidateBar();
}
// Icons are designed on a 24 x 24 grid with 2-unit strokes, so at 100% scaling every edge sits exactly on a pixel.
static void drawIcon(int id, RECT rc, COLORREF c, COLORREF dim) {
    Painter& p = g_paint;
    const float k = (rc.bottom - rc.top) / 36.0f;
    const float ox = std::floor((rc.left + rc.right) / 2.0f - 12 * k + 0.5f) - 0.5f, oy = std::floor((rc.top + rc.bottom) / 2.0f - 12 * k + 0.5f) - 0.5f;
    const float w = 2 * k;
    bool flip = false;
    auto P = [&](float x, float y) { return Pt(ox + (flip ? 24 - x : x) * k, oy + y * k); };
    auto L = [&](std::initializer_list<Pt> v, bool closed = false) { p.path(v.begin(), v.size(), w, closed); };
    const RECT all = { 0, 0, g_back.w, g_back.h };
    if (!p.begin(rc, all)) return;
    switch (id) {
    case T_MOVE:
        L({ P(12, 3), P(12, 21) }); L({ P(3, 12), P(21, 12) });
        L({ P(9, 6), P(12, 3), P(15, 6) }); L({ P(9, 18), P(12, 21), P(15, 18) });
        L({ P(6, 9), P(3, 12), P(6, 15) }); L({ P(18, 9), P(21, 12), P(18, 15) });
        break;
    case T_ARROW: L({ P(5, 19), P(18, 6) }); L({ P(9, 5), P(19, 5), P(19, 15) }); break;
    case T_BOX: L({ P(4, 5), P(20, 5), P(20, 19), P(4, 19) }, true); break;
    case T_CIRCLE: p.arc(P(12, 12), 9 * k, 9 * k, 0, 360, w); break;
    case T_LINE: L({ P(5, 19), P(19, 5) }); break;
    case T_PEN:
        L({ P(3.5f, 20.5f), P(4.8f, 15.7f), P(16.2f, 4.3f), P(19.7f, 7.8f), P(8.3f, 19.2f) }, true);
        L({ P(13.4f, 7.1f), P(16.9f, 10.6f) });
        break;
    case T_MARKER: {
        L({ P(8.5f, 9.5f), P(15.0f, 3.0f), P(20.0f, 8.0f), P(13.5f, 14.5f) }, true);
        L({ P(8.5f, 9.5f), P(7.0f, 13.5f), P(9.5f, 16.0f), P(13.5f, 14.5f) });
        p.blend(g_back, c);
        p.begin(rc, all); p.line(P(4.5f, 21), P(19.5f, 21), 4 * k); p.blend(g_back, toolColor(T_MARKER));
        return;
    }
    case T_ERASER:
        L({ P(3.5f, 14.5f), P(13.5f, 4.5f), P(20, 11), P(11.5f, 19.5f), P(8.5f, 19.5f) }, true);
        L({ P(8.5f, 9.5f), P(15, 16) }); L({ P(11.5f, 20), P(20.5f, 20) });
        break;
    case B_SIZE: {                            // three line weights, the active one bright
        const float y[3] = { 4.5f, 11, 19 }, t[3] = { 1.5f, 3, 6 };
        for (int i = 0; i < 3; i++) {
            p.begin(rc, all); p.line(P(3 + t[i] / 2, y[i]), P(21 - t[i] / 2, y[i]), t[i] * k); p.blend(g_back, i == g_size ? c : dim);
        }
        return;
    }
    case B_REDO: flip = true; [[fallthrough]];
    case B_UNDO:
        L({ P(9, 4), P(4, 9), P(9, 14) }); L({ P(4, 9), P(14.5f, 9) });
        p.arc(P(14.5f, 14.5f), (flip ? -5.5f : 5.5f) * k, 5.5f * k, -90, 90, w);
        L({ P(14.5f, 20), P(10, 20) });
        break;
    case B_SAVE:
        L({ P(12, 3), P(12, 15) }); L({ P(7, 10), P(12, 15), P(17, 10) });
        L({ P(4, 16), P(4, 18.5f) }); p.arc(P(6, 19), 2 * k, 2 * k, 180, 90, w); L({ P(6, 21), P(18, 21) });
        p.arc(P(18, 19), 2 * k, 2 * k, 90, 0, w); L({ P(20, 18.5f), P(20, 16) });
        break;
    case B_CLOSE: L({ P(6, 6), P(18, 18) }); L({ P(18, 6), P(6, 18) }); break;
    }
    p.blend(g_back, c);
}
static void drawBar() {
    const COLORREF white = RGB(242, 242, 242), grey = RGB(104, 104, 110), accent = RGB(0, 120, 215), panel = RGB(36, 36, 39);
    const float rad = (float)S(9), rb = (float)S(6);
    RECT in = g_bar; InflateRect(&in, -1, -1);
    fillRound(g_bar, rad, RGB(82, 82, 88)); fillRound(in, rad - 1, panel);
    for (const Button& b : g_btns) {
        RECT q = b.rc; InflateRect(&q, -1, -1);
        const bool chosen = b.id == g_tool, hot = b.id == g_hot, swatch = b.id >= B_COLOR && b.id < B_COLOR + NCOLORS;
        if (chosen || b.id == B_COPY) fillRound(q, rb, hot && !chosen ? RGB(28, 142, 236) : accent);
        else if (hot) fillRound(q, rb, RGB(64, 64, 70));
        if (swatch) {
            const int i = b.id - B_COLOR; const bool on = g_colorIx[g_tool == T_MARKER] == i;
            const Pt c((b.rc.left + b.rc.right - 1) / 2.0f, (b.rc.top + b.rc.bottom - 1) / 2.0f);
            const float d = (b.rc.bottom - b.rc.top) / 36.0f;
            if (on) { fillDisc(c, 11 * d, white); fillDisc(c, 9 * d, panel); }
            else if (COLORS[i] == RGB(0, 0, 0)) fillDisc(c, 8 * d, grey);          // a rim, so black shows on dark
            fillDisc(c, 7 * d, COLORS[i]);
        } else if (b.id == B_COPY) {
            RECT t = b.rc; HGDIOBJ of = SelectObject(g_back.dc, g_font);
            SetBkMode(g_back.dc, TRANSPARENT); SetTextColor(g_back.dc, RGB(255, 255, 255));
            DrawTextW(g_back.dc, L"Copy", -1, &t, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            SelectObject(g_back.dc, of);
        } else {
            const bool off = (b.id == B_UNDO && g_past.empty()) || (b.id == B_REDO && g_future.empty());
            drawIcon(b.id, b.rc, off ? grey : white, grey);
        }
    }
    RECT t = tipRect();
    if (!IsRectEmpty(&t)) drawLabel(t, tipText(g_hot));
}

// Only changed pixels are redrawn: the border ring, the label, and whatever the box gained or lost.
static void invalidateSel() {
    if (!g_hasSel) return;
    const int k = S(8);
    HRGN ring = CreateRectRgn(g_sel.left - k, g_sel.top - k, g_sel.right + k, g_sel.bottom + k);
    if (g_sel.right - g_sel.left > 2 * k && g_sel.bottom - g_sel.top > 2 * k) {
        HRGN in = CreateRectRgn(g_sel.left + k, g_sel.top + k, g_sel.right - k, g_sel.bottom - k);
        CombineRgn(ring, ring, in, RGN_DIFF);
        DeleteObject(in);
    }
    InvalidateRgn(g_overlay, ring, FALSE);
    DeleteObject(ring);
    RECT l = labelRect(); InvalidateRect(g_overlay, &l, FALSE);
    invalidateBar();
    if (!IsRectEmpty(&(l = tipRect()))) InvalidateRect(g_overlay, &l, FALSE);
}
static void setSel(const RECT& r) {
    if (g_hasSel && EqualRect(&g_sel, &r)) return;
    invalidateSel();
    HRGN before = CreateRectRgnIndirect(&g_sel), after = CreateRectRgnIndirect(&r);
    CombineRgn(after, after, before, g_hasSel ? RGN_XOR : RGN_COPY);
    InvalidateRgn(g_overlay, after, FALSE);
    DeleteObject(before); DeleteObject(after);
    g_sel = r; g_hasSel = true;
    layoutBar();
    invalidateSel();
}
static void setMode(Mode m) {
    invalidateSel();
    g_mode = m; g_hot = -1;
    layoutBar();
    invalidateSel();
}
static void paintOverlay(HDC dc, RECT r) {
    r = clampToShot(r);
    if (IsRectEmpty(&r)) return;
    const int w = r.right - r.left, h = r.bottom - r.top;
    BitBlt(g_back.dc, r.left, r.top, w, h, g_dim.dc, r.left, r.top, SRCCOPY);
    if (g_hasSel) {
        RECT in;
        if (IntersectRect(&in, &r, &g_sel)) {
            BitBlt(g_back.dc, in.left, in.top, in.right - in.left, in.bottom - in.top, (g_edit.px ? g_edit : g_shot).dc, in.left, in.top, SRCCOPY);
            if (g_mode == Mode::Draw) {       // the unfinished shape, on top
                drawShape(g_back, g_cur, in);
            }
        }
        HBRUSH b = CreateSolidBrush(ACCENT);
        RECT f = g_sel;
        for (int i = 0; i < std::max(1, S(2)); i++) { InflateRect(&f, 1, 1); FrameRect(g_back.dc, &f, b); }
        if (g_mode >= Mode::Edit) {
            const int xs[3] = { (int)g_sel.left, (int)(g_sel.left + g_sel.right) / 2, (int)g_sel.right },
                      ys[3] = { (int)g_sel.top, (int)(g_sel.top + g_sel.bottom) / 2, (int)g_sel.bottom };
            for (int i = 0; i < 9; i++) if (i != 4) {
                const Pt c(xs[i % 3] - 0.5f, ys[i / 3] - 0.5f);
                fillDisc(c, (float)S(6), RGB(255, 255, 255));
                fillDisc(c, S(6) - S(3) / 2.0f, ACCENT);
            }
        }
        DeleteObject(b);
        drawLabel(labelRect(), labelText());
        RECT tip = tipRect(), u; UnionRect(&u, &g_bar, &tip);
        if (barVisible() && IntersectRect(&u, &u, &r)) drawBar();
    }
    if (g_showHint) drawLabel(g_hintRc, HINT);
    BitBlt(dc, r.left, r.top, w, h, g_back.dc, r.left, r.top, SRCCOPY);
}

// ---------------------------------------------------------------- opening the overlay

static BOOL CALLBACK collectWindow(HWND h, LPARAM) {
    if (h == g_overlay || h == g_toast || !IsWindowVisible(h) || IsIconic(h)) return TRUE;
    LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
    if (ex & WS_EX_TRANSPARENT) return TRUE;                    // click-through overlays
    DWORD cloaked = 0;
    DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
    if (cloaked) return TRUE;                                   // hidden store apps, other desktops
    wchar_t cls[64] = L""; GetClassNameW(h, cls, 64);
    if (!wcscmp(cls, L"Progman") || !wcscmp(cls, L"WorkerW")) return TRUE;  // the desktop itself
    RECT r;
    if (FAILED(DwmGetWindowAttribute(h, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof(r))) || IsRectEmpty(&r))
        if (!GetWindowRect(h, &r)) return TRUE;
    OffsetRect(&r, -g_vx, -g_vy);
    r = clampToShot(r);
    if (r.right - r.left >= 16 && r.bottom - r.top >= 16) g_windows.push_back(r);
    return TRUE;
}
static RECT windowAt(POINT p) {
    for (const RECT& r : g_windows) if (PtInRect(&r, p)) return r;
    return monitorRectAt(p);
}

static void openOverlay(bool last = false) {     // last = show the previous snip again instead of taking a new one
    if (IsWindowVisible(g_toast)) {
        hideToast();
        // Old Windows versions can't exclude the toast from captures: wait until it is really gone.
        if (!g_toastInvisibleToCapture) { DwmFlush(); Sleep(50); }
    }
    EndMenu();
    g_vx = GetSystemMetrics(SM_XVIRTUALSCREEN); g_vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int w = GetSystemMetrics(SM_CXVIRTUALSCREEN), h = GetSystemMetrics(SM_CYVIRTUALSCREEN);

    if (last) {
        if (!g_lastSnip.shot.px) { showToast(L"There is no earlier snip yet", 2000); return; }
        if (g_lastSnip.shot.w != w || g_lastSnip.shot.h != h || g_lastSnip.vx != g_vx || g_lastSnip.vy != g_vy) {
            showToast(L"Your monitors changed since the last snip, so it can't be shown again", 3500);
            return;
        }
        if (!g_dim.create(w, h) || !g_back.create(w, h)) {
            g_dim.destroy(); g_back.destroy();
            showToast(L"Not enough memory to reopen the last snip", 2500);
            return;
        }
        g_shot = g_lastSnip.shot; g_lastSnip.shot = Surface();
        g_shapes.swap(g_lastSnip.shapes); g_past.swap(g_lastSnip.past); g_future.swap(g_lastSnip.future);
        g_lastSnip.shapes.clear(); g_lastSnip.past.clear(); g_lastSnip.future.clear();
    }
    bool ok = last || (g_shot.create(w, h) && g_dim.create(w, h) && g_back.create(w, h));
    if (ok && !last) {
        HDC scr = GetDC(nullptr);
        ok = scr && BitBlt(g_shot.dc, 0, 0, w, h, scr, g_vx, g_vy, SRCCOPY);
        if (scr) ReleaseDC(nullptr, scr);
        GdiFlush();
    }
    if (!ok) {
        g_shot.destroy(); g_dim.destroy(); g_back.destroy();
        showToast(L"Windows refused the screenshot. Try again.", 2500);
        return;
    }
    // Darken: 1/2 + 1/8 of each colour channel, done on all three channels at once.
    const size_t n = (size_t)w * h;
    const DWORD* src = g_shot.px; DWORD* dst = g_dim.px;
    for (size_t i = 0; i < n; i++) dst[i] = ((src[i] >> 1) & 0x7F7F7F) + ((src[i] >> 3) & 0x1F1F1F);

    if (!last) EnumWindows(collectWindow, 0);
    POINT scrPt; GetCursorPos(&scrPt);
    g_scale = dpiAt(scrPt);
    g_font = makeFont(g_scale);
    g_prevFg = GetForegroundWindow();
    if (g_tool == T_ERASER) g_tool = g_toolBeforeEraser;
    g_mode = Mode::Hover; g_moved = false;
    POINT c = cursorInOverlay();
    g_sel = last ? g_lastSnip.sel : windowAt(c); g_hasSel = true;
    if (last) { g_mode = Mode::Edit; g_hot = -1; layoutBar(); if (!g_shapes.empty()) redrawAll(); }

    g_showHint = g_hintsLeft > 0 && !last;
    if (g_showHint) {
        regSet(REG_APP, L"HintsLeft", --g_hintsLeft);
        RECT m = monitorRectAt(c); g_hintRc = textBox(HINT);
        OffsetRect(&g_hintRc, (m.left + m.right - g_hintRc.right) / 2, m.top + S(48));
    }

    // System-wide only while the overlay is open: Esc and Ctrl+C work even if focus goes elsewhere.
    RegisterHotKey(g_main, HK_ESC, 0, VK_ESCAPE);
    RegisterHotKey(g_main, HK_COPY, MOD_CONTROL | MOD_NOREPEAT, 'C');

    // Show the window "cloaked" (invisible), paint it, then reveal it: no white flash.
    BOOL on = TRUE, off = FALSE;
    DwmSetWindowAttribute(g_overlay, DWMWA_CLOAK, &on, sizeof(on));
    SetWindowPos(g_overlay, HWND_TOPMOST, g_vx, g_vy, w, h, SWP_SHOWWINDOW | SWP_NOACTIVATE);
    ClipCursor(nullptr);                      // games like to trap the mouse
    INPUT nudge = {}; nudge.type = INPUT_MOUSE;
    SendInput(1, &nudge, sizeof(nudge));      // an empty input lets Windows give us the focus
    SetForegroundWindow(g_overlay);
    SetFocus(g_overlay);
    // Once more, now that we are active: stay above other always-on-top windows.
    SetWindowPos(g_overlay, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    BringWindowToTop(g_overlay);
    RedrawWindow(g_overlay, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
    DwmSetWindowAttribute(g_overlay, DWMWA_CLOAK, &off, sizeof(off));

    SetTimer(g_overlay, TM_OVERLAY_IDLE, last ? EDITOR_IDLE_MS : OVERLAY_IDLE_MS, nullptr);
}
static void reopenLast() {
    if (g_mode == Mode::Hover) closeOverlay();                // pressed Print Screen first? switch over
    if (g_mode == Mode::Closed) openOverlay(true);
}

static void onTrigger(bool fromKey) {
    if (fromKey) {                            // a held key repeats every ~30 ms: only the first one counts
        const DWORD now = (DWORD)GetMessageTime(), gap = now - g_lastTrigger;   // when the key was pressed, not when we got to it
        g_lastTrigger = now;
        if (gap < 120 && g_mode != Mode::Closed) return;
    }
    if (g_mode == Mode::Closed) { openOverlay(); return; }
    if (g_mode == Mode::Hover) finishSnip(monitorRectAt(cursorInOverlay()), false);
    else if (g_mode == Mode::Edit) finishSnip(g_sel, false);
}

// ---------------------------------------------------------------- overlay input

static int hitTest(POINT p) {
    const int t = S(8), in = g_tool == T_MOVE ? t : S(4);   // leave more room for drawing near the edges
    RECT o = g_sel; InflateRect(&o, t, t);
    if (!PtInRect(&o, p)) return HIT_NONE;
    int hit = 0;
    if (p.x <= g_sel.left + in) hit |= HIT_L; else if (p.x >= g_sel.right - in) hit |= HIT_R;
    if (p.y <= g_sel.top + in) hit |= HIT_T; else if (p.y >= g_sel.bottom - in) hit |= HIT_B;
    return hit ? hit : HIT_INSIDE;
}
static HCURSOR eraserCursor() {               // a circle as big as the brush; it inverts what is under it, so it shows on any colour
    static HCURSOR c = nullptr; static int made = 0;
    const int dia = (int)shapeWidth(T_ERASER);
    if (c && made == dia) return c;
    const int n = dia + 5, row = ((n + 15) / 16) * 2;
    std::vector<BYTE> bits((size_t)row * n * 2, 0);           // top half: keep the screen, bottom half: flip these pixels
    std::fill(bits.begin(), bits.begin() + (size_t)row * n, 0xFF);
    for (int y = 0; y < n; y++) for (int x = 0; x < n; x++) {
        const float dx = (float)(x - n / 2), dy = (float)(y - n / 2);
        if (std::fabs(std::sqrt(dx * dx + dy * dy) - dia / 2.0f) < 0.8f) bits[(size_t)(y + n) * row + x / 8] |= 0x80 >> (x % 8);
    }
    ICONINFO ii = {}; ii.fIcon = FALSE; ii.xHotspot = ii.yHotspot = n / 2;
    ii.hbmMask = CreateBitmap(n, n * 2, 1, 1, bits.data());
    HCURSOR fresh = ii.hbmMask ? (HCURSOR)CreateIconIndirect(&ii) : nullptr;
    if (ii.hbmMask) DeleteObject(ii.hbmMask);
    if (!fresh) return LoadCursorW(nullptr, IDC_CROSS);
    if (c) { SetCursor(fresh); DestroyCursor(c); }
    c = fresh; made = dia;
    return c;
}
static void updateCursor() {
    LPCWSTR id = IDC_CROSS;
    const POINT p = cursorInOverlay();
    int hit = 0;
    if (g_mode == Mode::Button || (g_mode == Mode::Edit && buttonAt(p) != -1)) { SetCursor(LoadCursorW(nullptr, IDC_HAND)); return; }
    if (g_mode == Mode::Edit) { hit = hitTest(p); if (hit == HIT_INSIDE && g_tool != T_MOVE) hit = 0; }
    else if (g_mode == Mode::Move || g_mode == Mode::Resize) hit = g_hit;
    if (hit == HIT_INSIDE) id = IDC_SIZEALL;
    else if (hit == (HIT_L | HIT_T) || hit == (HIT_R | HIT_B)) id = IDC_SIZENWSE;
    else if (hit == (HIT_R | HIT_T) || hit == (HIT_L | HIT_B)) id = IDC_SIZENESW;
    else if (hit & (HIT_L | HIT_R)) id = IDC_SIZEWE;
    else if (hit & (HIT_T | HIT_B)) id = IDC_SIZENS;
    if (id == IDC_CROSS && g_tool == T_ERASER && (g_mode == Mode::Edit || g_mode == Mode::Draw) && PtInRect(&g_sel, p)) { SetCursor(eraserCursor()); return; }
    SetCursor(LoadCursorW(nullptr, id));
}
static void moveSelBy(RECT from, int dx, int dy) {
    dx = std::max(-(int)from.left, std::min(dx, g_shot.w - (int)from.right));
    dy = std::max(-(int)from.top, std::min(dy, g_shot.h - (int)from.bottom));
    OffsetRect(&from, dx, dy);
    setSel(from);
}
static void dropHint() {
    if (g_showHint) { g_showHint = false; InvalidateRect(g_overlay, &g_hintRc, FALSE); }
}
static void enterEditor() {
    setMode(Mode::Edit); updateCursor();
    SetTimer(g_overlay, TM_OVERLAY_IDLE, EDITOR_IDLE_MS, nullptr);
}
static void selectionDone(const RECT& r, bool shift) {
    bool edit = g_dragFromEdit || g_optEdit != shift;   // Shift flips the tray setting for one snip
    g_dragFromEdit = false;
    if (!edit) { finishSnip(r, false); return; }
    setSel(r); enterEditor();
}

static void pickTool(int t)  {
    if (t == T_ERASER && g_tool != T_ERASER) g_toolBeforeEraser = g_tool;
    g_tool = t;
    if (t != T_ERASER) regSet(REG_APP, L"Tool", t);       // a new snip never starts with the eraser
    invalidateBar(); updateCursor();
}
static void pickSize(int i)  { g_size = std::max(0, std::min(2, i)); regSet(REG_APP, L"Size", g_size); invalidateBar(); updateCursor(); }
static void pickColor(int i) {
    if (g_tool == T_ERASER) pickTool(g_toolBeforeEraser);  // choosing a colour means you want to draw again
    const bool m = g_tool == T_MARKER;
    g_colorIx[m] = i; regSet(REG_APP, m ? L"MarkerColor" : L"Color", i); invalidateBar();
}
static void pressButton(int id) {
    if (id >= 0 && id < T_COUNT) pickTool(id);
    else if (id >= B_COLOR && id < B_COLOR + NCOLORS) pickColor(id - B_COLOR);
    else switch (id) {
    case B_SIZE:  pickSize((g_size + 1) % 3); break;
    case B_UNDO:  undo(); break;
    case B_REDO:  redo(); break;
    case B_SAVE:  finishSnip(g_sel, true); break;
    case B_COPY:  finishSnip(g_sel, false); break;
    case B_CLOSE: closeOverlay(); break;
    }
}

static void onMouseDown(POINT p) {
    dropHint();
    g_clickedBox = false;
    if (g_mode == Mode::Edit) {
        g_pressed = buttonAt(p);
        if (g_pressed != -1) { g_mode = Mode::Button; SetCapture(g_overlay); return; }
        g_hit = hitTest(p); g_grabSel = g_sel; g_grabPt = p;
        if (g_hit == HIT_INSIDE && g_tool != T_MOVE && !isDown(VK_SPACE)) {
            g_cur.tool = g_tool; g_cur.color = toolColor(g_tool); g_cur.width = shapeWidth(g_tool);
            g_cur.pts.assign(1, Gdiplus::PointF((float)p.x, (float)p.y));
            g_moved = false; g_mode = Mode::Draw;
            if (g_tool == T_ERASER) {         // a plain click already rubs out one spot
                g_cur.pts.push_back(Gdiplus::PointF((float)p.x, (float)p.y));
                g_moved = true; invalidateShape(g_cur);
            }
            SetCapture(g_overlay);
            return;
        }
        if (g_hit != HIT_NONE) {
            setMode(g_hit == HIT_INSIDE ? Mode::Move : Mode::Resize);
            SetCapture(g_overlay);
            return;
        }
        g_dragFromEdit = true;                // outside: maybe a new box (a plain click changes nothing)
    } else if (g_mode != Mode::Hover) return;
    setMode(Mode::Drag); g_anchor = g_last = p; g_moved = false;
    SetCapture(g_overlay);
}
static void onMouseMove(POINT p, bool shift) {
    switch (g_mode) {
    case Mode::Edit: { int b = buttonAt(p); setHot(b < 0 ? -1 : b); break; }
    case Mode::Draw:
        if (!g_moved && abs(p.x - g_grabPt.x) < S(3) && abs(p.y - g_grabPt.y) < S(3)) break;   // ignore jitter
        g_moved = true;
        extendShape(p, shift);
        break;
    case Mode::Hover: setSel(windowAt(p)); break;
    case Mode::Drag:
        if (!g_moved && abs(p.x - g_anchor.x) < S(4) && abs(p.y - g_anchor.y) < S(4)) break;
        g_moved = true;
        if (isDown(VK_SPACE)) { g_anchor.x += p.x - g_last.x; g_anchor.y += p.y - g_last.y; }  // Space = slide the box
        g_last = p;
        setSel(clampToShot(makeRect(g_anchor, p)));
        break;
    case Mode::Move: moveSelBy(g_grabSel, p.x - g_grabPt.x, p.y - g_grabPt.y); break;
    case Mode::Resize: {
        RECT r = g_grabSel; int dx = p.x - g_grabPt.x, dy = p.y - g_grabPt.y;
        if (g_hit & HIT_L) r.left = std::max(0L, std::min(r.left + dx, r.right - 1));
        if (g_hit & HIT_R) r.right = std::min((LONG)g_shot.w, std::max(r.right + dx, r.left + 1));
        if (g_hit & HIT_T) r.top = std::max(0L, std::min(r.top + dy, r.bottom - 1));
        if (g_hit & HIT_B) r.bottom = std::min((LONG)g_shot.h, std::max(r.bottom + dy, r.top + 1));
        setSel(r);
        break;
    }
    default: break;
    }
}
static void onMouseUp(POINT p, bool shift) {
    // The mode always changes BEFORE ReleaseCapture, so that call is not mistaken for an interruption.
    if (g_mode == Mode::Drag) {
        onMouseMove(p, shift);
        const RECT r = g_moved ? g_sel : g_dragFromEdit ? g_grabSel : windowAt(g_anchor);
        g_mode = Mode::Hover;
        ReleaseCapture();
        selectionDone(r, shift);
    } else if (g_mode == Mode::Draw) {
        onMouseMove(p, shift);
        if (g_moved) commitShape();
        g_cur.pts.clear();
        g_clickedBox = !g_moved;
        g_mode = Mode::Edit;
        ReleaseCapture();
    } else if (g_mode == Mode::Button) {
        const int id = g_pressed; g_pressed = -1;
        g_mode = Mode::Edit;
        ReleaseCapture();
        if (id >= 0 && buttonAt(p) == id) pressButton(id);
    } else if (g_mode == Mode::Move || g_mode == Mode::Resize) {
        onMouseMove(p, shift);                // end exactly where the button was let go
        g_clickedBox = p.x == g_grabPt.x && p.y == g_grabPt.y;
        g_mode = Mode::Edit;
        ReleaseCapture();
        setMode(Mode::Edit);
        updateCursor();
    }
}
static void copyNow() {                       // Ctrl+C: always means "give me what is in the box"
    if (g_hasSel) finishSnip(g_sel, false);
}
static void escape() {                        // Esc: first drop an unfinished stroke, then close
    if (g_mode == Mode::Draw) {
        invalidateShape(g_cur); g_cur.pts.clear();
        g_mode = Mode::Edit; ReleaseCapture();
    } else closeOverlay();
}
static void onKey(WPARAM vk) {
    const auto held = [](int k) { return (GetKeyState(k) & 0x8000) || isDown(k); };
    const bool ctrl = held(VK_CONTROL), shift = held(VK_SHIFT), edit = g_mode == Mode::Edit;
    if (vk == VK_ESCAPE) { escape(); return; }
    if (vk == VK_BACK && g_mode == Mode::Hover) { reopenLast(); return; }
    if (ctrl && (vk == 'C' || vk == VK_INSERT)) { copyNow(); return; }
    if (vk == VK_RETURN) {
        if (g_mode >= Mode::Edit) finishSnip(g_sel, false);
        else if (g_mode == Mode::Hover) finishSnip(monitorRectAt(cursorInOverlay()), false);
        return;
    }
    if (!edit) return;
    if (ctrl) {
        if (vk == 'S') finishSnip(g_sel, true);
        else if (vk == 'Y' || (vk == 'Z' && shift)) redo();
        else if (vk == 'Z') undo();
        return;
    }
    switch (vk) {
    case 'V': pickTool(T_MOVE); return;
    case 'A': pickTool(T_ARROW); return;
    case 'R': pickTool(T_BOX); return;
    case 'E': pickTool(T_CIRCLE); return;
    case 'L': pickTool(T_LINE); return;
    case 'P': pickTool(T_PEN); return;
    case 'H': pickTool(T_MARKER); return;
    case 'X': pickTool(T_ERASER); return;
    }
    if (vk >= '1' && vk < (WPARAM)('1' + NCOLORS)) { pickColor((int)vk - '1'); return; }
    int dx = (vk == VK_RIGHT) - (vk == VK_LEFT), dy = (vk == VK_DOWN) - (vk == VK_UP);
    if (!dx && !dy) return;
    if (shift) {                              // Shift+arrows = resize by one pixel
        RECT r = g_sel;
        r.right = std::min((LONG)g_shot.w, std::max(r.left + 1, r.right + dx));
        r.bottom = std::min((LONG)g_shot.h, std::max(r.top + 1, r.bottom + dy));
        setSel(r);
    } else moveSelBy(g_sel, dx, dy);
}

static LRESULT CALLBACK overlayProc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    const bool open = g_mode != Mode::Closed;
    const POINT p = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
    if (open && ((m >= WM_MOUSEFIRST && m <= WM_MOUSELAST) || m == WM_KEYDOWN))
        SetTimer(h, TM_OVERLAY_IDLE, g_mode >= Mode::Edit ? EDITOR_IDLE_MS : OVERLAY_IDLE_MS, nullptr);
    const bool shift = (m >= WM_MOUSEFIRST && m <= WM_MOUSELAST) && ((wp & MK_SHIFT) || isDown(VK_SHIFT));
    switch (m) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        // Ask for the exact list of changed rectangles (must happen before BeginPaint clears it).
        HRGN rgn = CreateRectRgn(0, 0, 0, 0);
        GetUpdateRgn(h, rgn, FALSE);
        DWORD cb = GetRegionData(rgn, 0, nullptr);
        std::vector<BYTE> buf(cb);
        RGNDATA* rd = cb ? (RGNDATA*)buf.data() : nullptr;
        if (rd && !GetRegionData(rgn, cb, rd)) rd = nullptr;
        DeleteObject(rgn);
        PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps);
        if (open) {
            if (rd && rd->rdh.nCount > 0 && rd->rdh.nCount <= 32)
                for (DWORD i = 0; i < rd->rdh.nCount; i++) paintOverlay(dc, ((RECT*)rd->Buffer)[i]);
            else paintOverlay(dc, ps.rcPaint);
        }
        EndPaint(h, &ps);
        return 0;
    }
    case WM_SETCURSOR:     if (open) updateCursor(); return TRUE;
    case WM_LBUTTONDBLCLK:
        if (g_mode == Mode::Edit && g_clickedBox && buttonAt(p) == -1 && hitTest(p) != HIT_NONE) { finishSnip(g_sel, false); return 0; }
        [[fallthrough]];                      // otherwise treat it as a normal press
    case WM_LBUTTONDOWN:   if (open) onMouseDown(p); return 0;
    case WM_MOUSEMOVE:     if (open) onMouseMove(p, shift); return 0;
    case WM_LBUTTONUP:     if (open) onMouseUp(p, shift); return 0;
    case WM_RBUTTONUP:     if (g_shapes.empty() && g_past.empty() && g_mode != Mode::Draw) closeOverlay(); return 0;   // never throw drawings away by accident
    case WM_MOUSEWHEEL:    if (g_mode == Mode::Edit) pickSize(g_size + (GET_WHEEL_DELTA_WPARAM(wp) > 0 ? 1 : -1)); return 0;
    case WM_KEYDOWN:       if (open) onKey(wp); return 0;
    case WM_SYSKEYDOWN:    if (wp == VK_F4) { closeOverlay(); return 0; } break;
    case WM_CLOSE:         closeOverlay(); return 0;
    case WM_TIMER:         if (wp == TM_OVERLAY_IDLE) closeOverlay(); return 0;
    case WM_CAPTURECHANGED:                   // something interrupted the drag: go back a step
        if (g_mode == Mode::Drag) { setMode(g_dragFromEdit ? Mode::Edit : Mode::Hover); g_dragFromEdit = false; }
        else if (g_mode == Mode::Draw) { if (g_moved) commitShape(); g_cur.pts.clear(); setMode(Mode::Edit); }
        else if (g_mode > Mode::Edit) setMode(Mode::Edit);
        return 0;
    case WM_DISPLAYCHANGE: closeOverlay(); return 0;    // monitor plugged in or resolution changed
    case WM_DPICHANGED:    return 0;
    }
    return DefWindowProcW(h, m, wp, lp);
}

// ---------------------------------------------------------------- admin mode (optional)
// Windows does not let a normal program see key presses while an admin window (Task Manager, installers...)
// has the focus. The only honest way around that is to run with admin rights too. If you tick the option:
//   - Windows asks for your permission once (the UAC window)
//   - the exe is copied to Program Files, where other programs cannot swap it for something nasty
//   - a scheduled task named "QuickSnip" starts it at sign-in with admin rights
// Unticking it removes the task again.

static bool isElevated() {
    HANDLE t; TOKEN_ELEVATION e = {}; DWORD cb = 0;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t)) return false;
    GetTokenInformation(t, TokenElevation, &e, sizeof(e), &cb);
    CloseHandle(t);
    return e.TokenIsElevated != 0;
}
static std::wstring mySid() {
    HANDLE t; std::wstring s; BYTE buf[256]; DWORD cb = 0; PWSTR p = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t)) return s;
    if (GetTokenInformation(t, TokenUser, buf, sizeof(buf), &cb) && ConvertSidToStringSidW(((TOKEN_USER*)buf)->User.Sid, &p)) { s = p; LocalFree(p); }
    CloseHandle(t);
    return s;
}
static std::wstring adminExe(bool create = false) {
    PWSTR p = nullptr; std::wstring s;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramFiles, 0, nullptr, &p))) s = p;
    CoTaskMemFree(p);
    if (s.empty()) return s;
    s += L"\\QuickSnip";
    if (create) CreateDirectoryW(s.c_str(), nullptr);
    return s + L"\\QuickSnip.exe";
}
static HRESULT g_taskError = S_OK;            // last answer from the Task Scheduler, shown if something fails
static std::wstring hex(HRESULT h) { wchar_t b[16]; swprintf(b, 16, L"%08lX", (unsigned long)h); return b; }
template <class F> static bool withTasks(F f) {               // opens the Task Scheduler's main folder
    const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    bool ok = false;
    ITaskService* sv = nullptr; ITaskFolder* root = nullptr;
    VARIANT none; VariantInit(&none);
    if (SUCCEEDED(CoCreateInstance(CLSID_TaskScheduler, nullptr, CLSCTX_INPROC_SERVER, IID_ITaskService, (void**)&sv)) &&
        SUCCEEDED(sv->Connect(none, none, none, none))) {
        BSTR path = SysAllocString(L"\\");
        if (SUCCEEDED(sv->GetFolder(path, &root))) { ok = f(root); root->Release(); }
        SysFreeString(path);
    }
    if (sv) sv->Release();
    if (SUCCEEDED(init)) CoUninitialize();
    return ok;
}
static bool taskRegister(const std::wstring& exe, const std::wstring& sid, bool atLogon) {
    std::wstring x; for (wchar_t c : exe) { if (c == L'&') x += L"&amp;"; else x += c; }
    const std::wstring xml =
        L"<?xml version=\"1.0\"?><Task version=\"1.2\" xmlns=\"http://schemas.microsoft.com/windows/2004/02/mit/task\">"
        L"<RegistrationInfo><Description>Starts the QuickSnip screenshot tool with admin rights, so Print Screen also works over Task Manager.</Description></RegistrationInfo>"
        L"<Triggers><LogonTrigger><Enabled>" + std::wstring(atLogon ? L"true" : L"false") + L"</Enabled><UserId>" + sid + L"</UserId></LogonTrigger></Triggers>"
        L"<Principals><Principal id=\"Author\"><UserId>" + sid + L"</UserId><LogonType>InteractiveToken</LogonType><RunLevel>HighestAvailable</RunLevel></Principal></Principals>"
        L"<Settings><MultipleInstancesPolicy>Parallel</MultipleInstancesPolicy><DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>"
        L"<StopIfGoingOnBatteries>false</StopIfGoingOnBatteries><AllowStartOnDemand>true</AllowStartOnDemand><Enabled>true</Enabled>"
        L"<ExecutionTimeLimit>PT0S</ExecutionTimeLimit><Priority>4</Priority></Settings>"
        L"<Actions Context=\"Author\"><Exec><Command>" + x + L"</Command><Arguments>/run</Arguments></Exec></Actions></Task>";
    return withTasks([&](ITaskFolder* root) {
        VARIANT none; VariantInit(&none);
        BSTR n = SysAllocString(APP), b = SysAllocString(xml.c_str());
        IRegisteredTask* t = nullptr;
        const HRESULT hr = root->RegisterTask(n, b, TASK_CREATE_OR_UPDATE, none, none, TASK_LOGON_INTERACTIVE_TOKEN, none, &t);
        if (t) t->Release();
        SysFreeString(n); SysFreeString(b);
        g_taskError = hr;
        return SUCCEEDED(hr);
    });
}
static bool taskRun() {
    return withTasks([](ITaskFolder* root) {
        VARIANT none; VariantInit(&none);
        BSTR n = SysAllocString(APP);
        IRegisteredTask* t = nullptr; IRunningTask* rt = nullptr; bool ok = false;
        if (SUCCEEDED(root->GetTask(n, &t))) { g_taskError = t->Run(none, &rt); ok = SUCCEEDED(g_taskError); if (rt) rt->Release(); t->Release(); }
        SysFreeString(n);
        return ok;
    });
}
static bool taskDelete() {
    return withTasks([](ITaskFolder* root) {
        BSTR n = SysAllocString(APP);
        const HRESULT hr = root->DeleteTask(n, 0);
        SysFreeString(n);
        return SUCCEEDED(hr);
    });
}
// Ask a running copy to quit and wait until it has. false = it is still there.
static bool closeRunning() {
    HWND old = FindWindowW(MAIN_CLASS, nullptr);
    if (!old) return true;
    DWORD pid = 0; GetWindowThreadProcessId(old, &pid);
    HANDLE pr = OpenProcess(SYNCHRONIZE, FALSE, pid);
    bool gone = false;
    if (PostMessageW(old, WM_CLOSE, 0, 0)) gone = pr ? WaitForSingleObject(pr, 5000) == WAIT_OBJECT_0 : (Sleep(1500), !IsWindow(old));
    if (pr) CloseHandle(pr);
    return gone;
}
static std::wstring runningExe() {
    std::wstring s; DWORD pid = 0;
    if (HWND w = FindWindowW(MAIN_CLASS, nullptr)) GetWindowThreadProcessId(w, &pid);
    if (HANDLE pr = pid ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid) : nullptr) {
        wchar_t b[MAX_PATH]; DWORD n = MAX_PATH;
        if (QueryFullProcessImageNameW(pr, 0, b, &n)) s = b;
        CloseHandle(pr);
    }
    return s;
}
static bool askForAdmin() {                   // shows the Windows permission window; the new process does adminSetup()
    const std::wstring args = L"/admin-on " + mySid();
    SHELLEXECUTEINFOW si = {}; si.cbSize = sizeof(si);
    si.lpVerb = L"runas"; si.lpFile = g_exe; si.lpParameters = args.c_str(); si.nShow = SW_SHOWNORMAL;
    return ShellExecuteExW(&si) != FALSE;
}
static int adminSetup(const std::wstring& sid) {              // runs elevated, only after you clicked Yes
    const std::wstring target = adminExe(true);
    const wchar_t* err = nullptr;
    DWORD v = 1; regGet(REG_APP, L"Autostart", v);
    if (!isElevated() || sid.compare(0, 2, L"S-") || sid.find_first_not_of(L"S-0123456789") != std::wstring::npos || target.empty()) err = L"Admin rights are needed for this.";
    else if (!closeRunning()) err = L"The running QuickSnip did not close. Exit it from the tray icon and try again.";
    else {
        BOOL ok = !_wcsicmp(target.c_str(), g_exe);
        for (int i = 0; i < 20 && !ok; i++) if (!(ok = CopyFileW(g_exe, target.c_str(), FALSE))) Sleep(150);
        if (!ok) err = L"Could not copy QuickSnip to Program Files.";
        else if (regSet(REG_APP, L"AdminJustEnabled", 1), !taskRegister(target, sid, v != 0)) err = L"Could not create the scheduled task.";
        else if (!taskRun()) err = L"The scheduled task was created but did not start. Sign out and back in.";
    }
    if (err) MessageBoxW(nullptr, (std::wstring(err) + L"\n\nError code: " + hex(g_taskError)).c_str(), APP, MB_ICONERROR | MB_SETFOREGROUND | MB_TOPMOST);
    return err ? 1 : 0;
}

// ---------------------------------------------------------------- tray icon and main window

static void trayAdd() {
    NOTIFYICONDATAW n = { sizeof(n) };
    n.hWnd = g_main; n.uID = 1; n.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    n.uCallbackMessage = WM_APP_TRAY; n.hIcon = g_icon;
    lstrcpynW(n.szTip, L"QuickSnip - press Print Screen", ARRAYSIZE(n.szTip));
    g_trayOk = Shell_NotifyIconW(NIM_ADD, &n) || Shell_NotifyIconW(NIM_MODIFY, &n);
}
static void trayRemove() {
    NOTIFYICONDATAW n = { sizeof(n) }; n.hWnd = g_main; n.uID = 1;
    Shell_NotifyIconW(NIM_DELETE, &n);
}
static void trayMenu() {
    HMENU m = CreatePopupMenu();
    auto item = [&](UINT id, const wchar_t* t, bool chk = false) { AppendMenuW(m, MF_STRING | (chk ? MF_CHECKED : 0), id, t); };
    if (!g_prtscOk) AppendMenuW(m, MF_STRING | MF_GRAYED, 0, L"Print Screen is taken by another program!");
    item(ID_SNIP, L"Snip now\tPrint Screen");
    AppendMenuW(m, MF_STRING | (g_lastSnip.shot.px ? 0 : MF_GRAYED), ID_LAST, L"Reopen last snip\tShift+Print Screen");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    item(ID_ADJUST, L"Show drawing tools after selecting", g_optEdit);
    item(ID_SAVE, L"Also save every snip as PNG", g_optSave);
    std::wstring dir = shortPath(snipFolder()), shown;
    for (wchar_t c : dir) { shown += c; if (c == L'&') shown += c; }       // menus treat a single & specially
    item(ID_PICKFOLDER, (L"Choose save folder...  (" + shown + L")").c_str());
    item(ID_FOLDER, L"Open save folder");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    item(ID_ADMIN, L"Work over Task Manager and admin apps", g_admin);
    item(ID_AUTOSTART, L"Start with Windows", g_optAutostart);
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    item(ID_EXIT, L"Exit (Windows gets Print Screen back)");
    item(ID_UNINSTALL, L"Uninstall");
    SetMenuDefaultItem(m, ID_SNIP, FALSE);
    POINT p; GetCursorPos(&p);
    SetForegroundWindow(g_main);
    TrackPopupMenu(m, TPM_RIGHTBUTTON, p.x, p.y, 0, g_main, nullptr);
    PostMessageW(g_main, WM_NULL, 0, 0);
    DestroyMenu(m);
}
static void offerAdmin() {
    if (MessageBoxW(g_main, L"Should Print Screen also work while Task Manager or another admin program is selected?\n\n"
                            L"Windows only allows that for programs with admin rights. If you click Yes, Windows asks for your permission, "
                            L"QuickSnip is copied to Program Files, and a scheduled task starts it with admin rights.\n\n"
                            L"You can change this later in the tray menu.", APP, MB_YESNO | MB_ICONQUESTION | MB_SETFOREGROUND | MB_TOPMOST) == IDYES && !askForAdmin())
        showToast(L"Windows permission was not given, so nothing was changed", 3500);
}
static void onCommand(UINT id) {
    switch (id) {
    case ID_LAST: reopenLast(); break;
    case ID_SNIP: SetTimer(g_main, TM_TRAYSNIP, 200, nullptr); break;   // let the menu fade first
    case ID_ADJUST: g_optEdit = !g_optEdit; regSet(REG_APP, L"EditAfterSelect", g_optEdit); break;
    case ID_SAVE:   g_optSave = !g_optSave; regSet(REG_APP, L"SaveToFile", g_optSave); break;
    case ID_FOLDER: ShellExecuteW(nullptr, L"open", snipFolder().c_str(), nullptr, nullptr, SW_SHOWNORMAL); break;
    case ID_AUTOSTART: g_optAutostart = !g_optAutostart; regSet(REG_APP, L"Autostart", g_optAutostart); applyAutostart();
        if (g_admin && !taskRegister(g_exe, mySid(), g_optAutostart)) showToast(L"Windows refused to change the startup setting", 3000);
        break;
    case ID_PICKFOLDER: std::thread(pickFolder).detach(); break;
    case ID_ADMIN:
        if (!g_admin) offerAdmin(); else if (taskDelete()) {
            g_admin = false; applyAutostart();
            g_relaunchNormal = true; DestroyWindow(g_main);
        } else showToast(L"Windows refused to remove the scheduled task", 3000);
        break;
    case ID_EXIT: givePrintScreenBack(); DestroyWindow(g_main); break;
    case ID_UNINSTALL:
        if (MessageBoxW(g_main, L"Remove QuickSnip and give Print Screen back to Windows?", APP, MB_YESNO | MB_ICONQUESTION) != IDYES) break;
        givePrintScreenBack();
        RegDeleteKeyValueW(HKEY_CURRENT_USER, REG_RUN, APP);
        RegDeleteTreeW(HKEY_CURRENT_USER, REG_APP);
        if (g_admin) taskDelete();
        MessageBoxW(g_main, (L"Done. The only thing left is this file, which you can delete:\n\n" + std::wstring(g_exe)).c_str(), APP, MB_ICONINFORMATION);
        DestroyWindow(g_main);
        break;
    }
}
static void healthCheck() {                   // every 10 s: repair whatever is missing
    static bool told = false;
    if (!g_prtscOk) {
        g_prtscOk = RegisterHotKey(g_main, HK_PRTSC, MOD_NOREPEAT, VK_SNAPSHOT);
        if (!g_prtscOk && !told) { told = true; showToast(L"Print Screen is taken by another program. Close it, or sign out of Windows and back in.", 9000); }
        else if (g_prtscOk && told) { told = false; showToast(L"Print Screen works now", 2500); }
    }
    static bool lastOk = false;
    if (!lastOk) lastOk = RegisterHotKey(g_main, HK_LAST, MOD_SHIFT | MOD_NOREPEAT, VK_SNAPSHOT);
    if (!g_trayOk) trayAdd();
}
// Windows delivers hotkeys ahead of waiting mouse messages. Without this, a quick "let go, Ctrl+C" on a busy PC
// could be handled as "Ctrl+C, let go" and copy the wrong area.
static void finishMouseInput() {
    MSG m;
    for (int i = 0; i < 500 && g_mode != Mode::Closed && PeekMessageW(&m, g_overlay, WM_MOUSEFIRST, WM_MOUSELAST, PM_REMOVE); i++) DispatchMessageW(&m);
}
static LRESULT CALLBACK mainProc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    if (m == g_taskbarCreated && m) { trayAdd(); return 0; }            // Explorer restarted
    switch (m) {
    case WM_APP_SNIP: onTrigger(false); return 0;
    case WM_HOTKEY:
        finishMouseInput();
        if (wp == HK_PRTSC) onTrigger(true);
        else if (wp == HK_ESC) { if (g_mode != Mode::Closed) escape(); }
        else if (wp == HK_COPY) copyNow();
        else if (wp == HK_LAST) reopenLast();
        return 0;
    case WM_APP_TRAY:
        if (LOWORD(lp) == WM_LBUTTONUP) onCommand(ID_SNIP);
        else if (LOWORD(lp) == WM_RBUTTONUP) trayMenu();
        return 0;
    case WM_APP_TOAST: {
        std::wstring* t = (std::wstring*)lp;
        if (g_mode == Mode::Closed) showToast(*t, (UINT)wp);           // not on top of the next snip
        delete t;
        return 0;
    }
    case WM_COMMAND: onCommand(LOWORD(wp)); return 0;
    case WM_TIMER:
        if (wp == TM_HEALTH) healthCheck();
        else if (wp == TM_TOAST) hideToast();
        else if (wp == TM_ASKADMIN) {
            if (g_mode != Mode::Closed) return 0;              // not in the middle of a snip: try again next tick
            KillTimer(h, TM_ASKADMIN); regSet(REG_APP, L"AskedAdmin", 1); offerAdmin();
        }
        else if (wp == TM_TRAYSNIP) { KillTimer(h, TM_TRAYSNIP); if (g_mode == Mode::Closed) onTrigger(false); }
        return 0;
    case WM_DESTROY:
        closeOverlay(); trayRemove();
        UnregisterHotKey(h, HK_PRTSC); UnregisterHotKey(h, HK_LAST);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, m, wp, lp);
}

// ---------------------------------------------------------------- start-up


int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR args, int) {
    g_inst = inst;
    GetModuleFileNameW(nullptr, g_exe, MAX_PATH);          // QuickSnip runs from wherever you keep it
    const bool silent = wcsstr(args, L"/run") != nullptr;  // /run = started by Windows at login

    if (const wchar_t* a = wcsstr(args, L"/admin-on ")) return adminSetup(a + 10);

    const std::wstring adminPath = adminExe();
    const bool isAdminCopy = !_wcsicmp(adminPath.c_str(), g_exe);
    g_admin = isAdminCopy && isElevated();

    // Another copy is running? Same file: take a snip. Different file (you opened a newer download): replace it.
    const std::wstring other = runningExe();
    if (!other.empty() && !_wcsicmp(other.c_str(), g_exe)) {
        if (!silent) { AllowSetForegroundWindow(ASFW_ANY); PostMessageW(FindWindowW(MAIN_CLASS, nullptr), WM_APP_SNIP, 0, 0); }
        return 0;
    }
    if (!other.empty() && !silent && !_wcsicmp(other.c_str(), adminPath.c_str()) && !isElevated()) {
        askForAdmin();                                     // updating the admin copy needs your permission
        return 0;
    }
    if (!other.empty() && (silent || !closeRunning())) return 0;
    if (isAdminCopy && !g_admin && taskRun()) return 0;    // opened by hand: let the task start it with its rights

    HANDLE mutex = CreateMutexW(nullptr, FALSE, MUTEX_NAME);
    if (!mutex || WaitForSingleObject(mutex, 5000) == WAIT_TIMEOUT) return 0;   // no access = an admin copy is running
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);

    Gdiplus::GdiplusStartupInput gsi; ULONG_PTR gtok = 0;
    Gdiplus::GdiplusStartup(&gtok, &gsi, nullptr);

    loadSettings();
    g_icon = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
    if (!g_icon) g_icon = LoadIconW(nullptr, IDI_APPLICATION);
    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    WNDCLASSEXW wc = { sizeof(wc) };
    wc.hInstance = inst; wc.hIcon = g_icon; wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpfnWndProc = mainProc; wc.lpszClassName = MAIN_CLASS; RegisterClassExW(&wc);
    wc.lpfnWndProc = toastProc; wc.lpszClassName = L"QuickSnipToast"; RegisterClassExW(&wc);
    wc.lpfnWndProc = overlayProc; wc.lpszClassName = L"QuickSnipOverlay"; wc.style = CS_DBLCLKS; wc.hCursor = nullptr; RegisterClassExW(&wc);

    g_main = CreateWindowExW(WS_EX_TOOLWINDOW, MAIN_CLASS, APP, WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, inst, nullptr);
    g_toast = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT,
                              L"QuickSnipToast", APP, WS_POPUP, 0, 0, 10, 10, nullptr, nullptr, inst, nullptr);
    g_overlay = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"QuickSnipOverlay", APP, WS_POPUP, 0, 0, 10, 10, nullptr, nullptr, inst, nullptr);
    if (!g_main || !g_toast || !g_overlay) { MessageBoxW(nullptr, L"QuickSnip could not start.", APP, MB_ICONERROR); return 1; }
    if (g_admin)                                           // let normal programs (Explorer) still reach us with these three only
        for (UINT msg : { (UINT)WM_APP_SNIP, (UINT)WM_APP_TRAY, g_taskbarCreated }) ChangeWindowMessageFilterEx(g_main, msg, MSGFLT_ALLOW, nullptr);
    SetLayeredWindowAttributes(g_toast, 0, 235, LWA_ALPHA);
    g_toastInvisibleToCapture = SetWindowDisplayAffinity(g_toast, WDA_EXCLUDEFROMCAPTURE);   // never appears in your snips
    BOOL noAnim = TRUE;
    DwmSetWindowAttribute(g_overlay, DWMWA_TRANSITIONS_FORCEDISABLED, &noAnim, sizeof(noAnim));

    takePrintScreen();
    applyAutostart();
    // Windows keeps showing the old picture of a replaced exe. After an update, ask it once to load icons again.
    static const DWORD ICON_VERSION = 160;
    DWORD seen = 0;
    if (!regGet(REG_APP, L"IconVersion", seen) || seen != ICON_VERSION) {
        SHChangeNotify(SHCNE_UPDATEITEM, SHCNF_PATHW, g_exe, nullptr);
        SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
        regSet(REG_APP, L"IconVersion", ICON_VERSION);
    }
    healthCheck();
    SetTimer(g_main, TM_HEALTH, 10 * 1000, nullptr);
    DWORD flag = 0;
    if (g_admin && regGet(REG_APP, L"AdminJustEnabled", flag)) {
        RegDeleteKeyValueW(HKEY_CURRENT_USER, REG_APP, L"AdminJustEnabled");
        if (g_prtscOk) showToast(L"Done. Print Screen now works over Task Manager too.", 5000);
    } else if (g_prtscOk && !silent) showToast(L"QuickSnip is ready. Press Print Screen.", 3500);
    if (!g_admin && !silent && !regGet(REG_APP, L"AskedAdmin", flag)) SetTimer(g_main, TM_ASKADMIN, 1200, nullptr);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageW(&msg); }

    ReleaseMutex(mutex);
    if (g_relaunchNormal) {                                // admin mode was switched off: Explorer starts us with normal rights
        const std::wstring q = L"\"" + std::wstring(g_exe) + L"\"";
        ShellExecuteW(nullptr, L"open", L"explorer.exe", q.c_str(), nullptr, SW_SHOWNORMAL);
    }
    ExitProcess(0);
}
