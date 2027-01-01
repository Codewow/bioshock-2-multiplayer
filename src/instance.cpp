#include "instance.h"

#include <windows.h>
#include <intrin.h>
#include <string>
#include "config.h"
#include "iat_hook.h"
#include "log.h"
#include "menu.h"

namespace coop {
bool NoFocusCopy();  // below: a background test copy (-coopap or -coopnofocus)
namespace {
// Bioshock2HD.exe creates two single-instance mutexes at startup (exe+0x323800) and shows
// "GameAlreadyRunning" if either exists: the window-named one and a fixed key.
constexpr wchar_t kMutexTagW[] = L"BioshockHD_Bioshock2_IsRunning";
constexpr char kMutexTagA[] = "BioshockHD_Bioshock2_IsRunning";
constexpr wchar_t kMutexKeyW[] = L"this_is_a_uniq_key_id_for_bioshock_2";
constexpr char kMutexKeyA[] = "this_is_a_uniq_key_id_for_bioshock_2";

using CreateMutexW_t = HANDLE(WINAPI*)(LPSECURITY_ATTRIBUTES, BOOL, LPCWSTR);
using CreateMutexA_t = HANDLE(WINAPI*)(LPSECURITY_ATTRIBUTES, BOOL, LPCSTR);
CreateMutexW_t g_origW = nullptr;
CreateMutexA_t g_origA = nullptr;

HANDLE WINAPI HookCreateMutexW(LPSECURITY_ATTRIBUTES sa, BOOL owner, LPCWSTR name) {
    if (name && (wcsstr(name, kMutexTagW) || wcsstr(name, kMutexKeyW))) {
        std::wstring unique = std::wstring(name) + L"_" + std::to_wstring(GetCurrentProcessId());
        Log("single-instance mutex renamed for testing (W)");
        return g_origW(sa, owner, unique.c_str());
    }
    return g_origW(sa, owner, name);
}

HANDLE WINAPI HookCreateMutexA(LPSECURITY_ATTRIBUTES sa, BOOL owner, LPCSTR name) {
    if (name && (strstr(name, kMutexTagA) || strstr(name, kMutexKeyA))) {
        std::string unique = std::string(name) + "_" + std::to_string(GetCurrentProcessId());
        Log("single-instance mutex renamed for testing (A)");
        return g_origA(sa, owner, unique.c_str());
    }
    return g_origA(sa, owner, name);
}

// Unreal's startup scans for existing "<Game>Unreal<Window>" windows and quits if it finds
// another instance's window. Skip windows owned by other processes so each copy sees only its own.
using FindWindowExW_t = HWND(WINAPI*)(HWND, HWND, LPCWSTR, LPCWSTR);
using FindWindowExA_t = HWND(WINAPI*)(HWND, HWND, LPCSTR, LPCSTR);
FindWindowExW_t g_origFindW = nullptr;
FindWindowExA_t g_origFindA = nullptr;

bool IsForeign(HWND h) {
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    return pid != GetCurrentProcessId();
}

bool IsStringArg(const void* p) { return p && !IS_INTRESOURCE(p); }

HWND WINAPI HookFindWindowExW(HWND parent, HWND after, LPCWSTR cls, LPCWSTR title) {
    HWND h = g_origFindW(parent, after, cls, title);
    if (!IsStringArg(cls) || !wcsstr(cls, L"Unreal")) return h;
    while (h && IsForeign(h)) h = g_origFindW(parent, h, cls, title);
    return h;
}

HWND WINAPI HookFindWindowExA(HWND parent, HWND after, LPCSTR cls, LPCSTR title) {
    HWND h = g_origFindA(parent, after, cls, title);
    if (!IsStringArg(cls) || !strstr(cls, "Unreal")) return h;
    while (h && IsForeign(h)) h = g_origFindA(parent, h, cls, title);
    return h;
}

// Bioshock2HD's WinMain (exe+0x328D70): if the global atom "this_is_a_uniq_key_id_for_bioshock_2" exists, it
// walks the top-level windows and, when one carries that window property, focuses it and returns (the new
// copy quits). Windows of other processes are hidden from that property check so each copy sees only its own.
using GetPropW_t = HANDLE(WINAPI*)(HWND, LPCWSTR);
GetPropW_t g_origGetPropW = nullptr;
HANDLE WINAPI HookGetPropW(HWND hwnd, LPCWSTR key) {
    if (IsStringArg(key) && wcscmp(key, kMutexKeyW) == 0 && IsForeign(hwnd)) return nullptr;
    return g_origGetPropW(hwnd, key);
}

BOOL CALLBACK FindOurWindow(HWND hwnd, LPARAM out) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == GetCurrentProcessId() && IsWindowVisible(hwnd) && !GetWindow(hwnd, GW_OWNER)) {
        *reinterpret_cast<HWND*>(out) = hwnd;
        return FALSE;
    }
    return TRUE;
}

// RunUnfocused: the engine pauses (no ticks, movies stop) when it hears it lost focus. Hide those
// notices so a co-op copy keeps running in the background (BioShock 1 mod: overlay.cpp).
WNDPROC g_origWndProc = nullptr;
LRESULT CALLBACK FocusWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    {  // diagnostics: how the game gets keys (first 40)
        static int n = 0;
        if ((msg == WM_KEYDOWN || msg == WM_KEYUP || msg == WM_INPUT || msg == WM_CHAR) && n < 40) {
            ++n;
            Log("input-diag: wndproc msg %#x wp %#x lp %#lx", msg, static_cast<unsigned>(wp), static_cast<long>(lp));
        }
    }
    LRESULT menuResult = 0;
    if (MenuWndProc(hwnd, msg, wp, lp, &menuResult)) return menuResult;  // co-op menu (F10)
    const bool deactivate = Cfg().runUnfocused &&
                            ((msg == WM_ACTIVATEAPP && !wp) || (msg == WM_ACTIVATE && LOWORD(wp) == WA_INACTIVE) ||
                             msg == WM_KILLFOCUS || (msg == WM_NCACTIVATE && !wp));
    if (deactivate) {
        ClipCursor(nullptr);  // never keep the cursor trapped for another window
        if (msg == WM_NCACTIVATE) return DefWindowProcW(hwnd, msg, wp, lp);
        return 0;
    }
    return CallWindowProcW(g_origWndProc, hwnd, msg, wp, lp);
}

CRITICAL_SECTION g_statusLock;
std::wstring g_windowStatus;

// The game rewrites its title after startup, so keep re-applying the tag for the process lifetime.
DWORD WINAPI TaggerThread(LPVOID) {
    bool logged = false;
    for (;;) {
        HWND hwnd = nullptr;
        EnumWindows(FindOurWindow, reinterpret_cast<LPARAM>(&hwnd));
        static HWND hooked = nullptr;
        if (hwnd && hwnd != hooked &&
            GetWindowLongPtrW(hwnd, GWLP_WNDPROC) != reinterpret_cast<LONG_PTR>(&FocusWndProc)) {
            // One game window at a time (a replaced window gets the filter again).
            g_origWndProc = reinterpret_cast<WNDPROC>(
                SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&FocusWndProc)));
            hooked = hwnd;
            Log("window: filter (menu, run-unfocused %d) %s on %p", Cfg().runUnfocused, g_origWndProc ? "installed" : "FAILED", hwnd);
        }
        if (hwnd && NoFocusCopy()) {  // who put a background test copy in front (logged, not undone)
            static bool front = false;
            const bool now = GetForegroundWindow() == hwnd;
            if (now != front) {
                front = now;
                Log("window: this background test copy is %s the foreground window", now ? "now" : "no longer");
            }
        }
        if (hwnd) {
            wchar_t title[256] = {};
            GetWindowTextW(hwnd, title, 256);
            std::wstring cur(title);
            static std::wstring base;
            const size_t tag = cur.find(L" [coop");
            if (!cur.empty()) base = tag == std::wstring::npos ? cur : cur.substr(0, tag);
            std::wstring status;
            EnterCriticalSection(&g_statusLock);
            status = g_windowStatus;
            LeaveCriticalSection(&g_statusLock);
            std::wstring want = base + L" [coop pid " + std::to_wstring(GetCurrentProcessId()) +
                                (status.empty() ? L"" : L" | " + status) + L"]";
            if (!base.empty() && cur != want) {
                SetWindowTextW(hwnd, want.c_str());
                if (!logged) { Log("window tagged"); logged = true; }
            }
        }
        Sleep(1000);
    }
}

// Diagnostics only (no behaviour change): log the result of the game's own SteamAPI_Init call and
// who calls ExitProcess, to explain early exits of extra copies.
using SteamInit_t = bool(__cdecl*)();
SteamInit_t g_origSteamInit = nullptr;
bool __cdecl HookSteamInit() {
    const bool ok = g_origSteamInit();
    Log("diag: SteamAPI_Init -> %d", ok);
    return ok;
}
using ExitProcess_t = void(WINAPI*)(UINT);
ExitProcess_t g_origExit = nullptr;
void WINAPI HookExitProcess(UINT code) {
    Log("diag: ExitProcess(%u) called from exe+%#x", code,
        static_cast<unsigned>(reinterpret_cast<uintptr_t>(_ReturnAddress()) -
                              reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr))));
    LogFlush();
    g_origExit(code);
}
using exit_t = void(__cdecl*)(int);
exit_t g_origExitCrt = nullptr, g_origExitUnderscore = nullptr;
void __cdecl HookExitCrt(int code) {
    Log("diag: exit(%d) called from exe+%#x", code,
        static_cast<unsigned>(reinterpret_cast<uintptr_t>(_ReturnAddress()) -
                              reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr))));
    LogFlush();
    g_origExitCrt(code);
}
void __cdecl HookExitUnderscore(int code) {
    Log("diag: _exit(%d) called from exe+%#x", code,
        static_cast<unsigned>(reinterpret_cast<uintptr_t>(_ReturnAddress()) -
                              reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr))));
    LogFlush();
    g_origExitUnderscore(code);
}
}  // namespace

void InstallStartupDiagnostics() {
    g_origExitCrt = reinterpret_cast<exit_t>(HookIat(GetModuleHandleW(nullptr), "api-ms-win-crt-runtime-l1-1-0.dll",
                                                     "exit", reinterpret_cast<void*>(&HookExitCrt)));
    g_origExitUnderscore = reinterpret_cast<exit_t>(HookIat(GetModuleHandleW(nullptr), "api-ms-win-crt-runtime-l1-1-0.dll",
                                                            "_exit", reinterpret_cast<void*>(&HookExitUnderscore)));
    HMODULE exe = GetModuleHandleW(nullptr);
    g_origSteamInit = reinterpret_cast<SteamInit_t>(
        HookIat(exe, "steam_api.dll", "SteamAPI_Init", reinterpret_cast<void*>(&HookSteamInit)));
    g_origExit = reinterpret_cast<ExitProcess_t>(
        HookIat(exe, "KERNEL32.dll", "ExitProcess", reinterpret_cast<void*>(&HookExitProcess)));
}
namespace {
}  // namespace

// Background test copies (-coopap or -coopnofocus) never bring themselves to the front (2026-12-24 20:44: a guest
// test copy was the foreground window for 30 s right after its own LOADGAME, with nobody at the keyboard). The game's
// own activation calls are made non-activating here, and each one is logged with its caller.
bool NoFocusCopy() {
    static const bool on = wcsstr(GetCommandLineW(), L"-coopap") != nullptr || wcsstr(GetCommandLineW(), L"-coopnofocus") != nullptr;
    return on;
}
unsigned ExeOff(void* ret) {
    return static_cast<unsigned>(reinterpret_cast<uintptr_t>(ret) - reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)));
}
void LogFocusCall(const char* what, void* ret) {
    static int n = 0;
    if (n++ < 40) Log("window: %s from exe+%#x on a background test copy: made non-activating", what, ExeOff(ret));
}
using SetFg_t = BOOL(WINAPI*)(HWND);
using SetAct_t = HWND(WINAPI*)(HWND);
using SetPos_t = BOOL(WINAPI*)(HWND, HWND, int, int, int, int, UINT);
using ShowWin_t = BOOL(WINAPI*)(HWND, int);
SetFg_t g_origSetFg = nullptr, g_origBringTop = nullptr;
SetAct_t g_origSetActive = nullptr;
SetPos_t g_origSetPos = nullptr;
ShowWin_t g_origShow = nullptr;
BOOL WINAPI HookSetForegroundWindow(HWND) {
    LogFocusCall("SetForegroundWindow", _ReturnAddress());
    return TRUE;
}
BOOL WINAPI HookBringWindowToTop(HWND) {
    LogFocusCall("BringWindowToTop", _ReturnAddress());
    return TRUE;
}
HWND WINAPI HookSetActiveWindow(HWND h) {
    if (GetForegroundWindow() != h) {
        LogFocusCall("SetActiveWindow", _ReturnAddress());
        return GetActiveWindow();
    }
    return g_origSetActive(h);
}
BOOL WINAPI HookSetWindowPos(HWND h, HWND after, int x, int y, int cx, int cy, UINT flags) {
    if (!(flags & SWP_NOACTIVATE) || ((after == HWND_TOP || after == HWND_TOPMOST) && !(flags & SWP_NOZORDER))) {
        LogFocusCall("SetWindowPos", _ReturnAddress());
        flags |= SWP_NOACTIVATE;
        if (after == HWND_TOP || after == HWND_TOPMOST) flags |= SWP_NOZORDER;
    }
    return g_origSetPos(h, after, x, y, cx, cy, flags);
}
BOOL WINAPI HookShowWindow(HWND h, int cmd) {
    int nc = cmd;
    if (cmd == SW_SHOW) nc = SW_SHOWNA;
    else if (cmd == SW_SHOWNORMAL || cmd == SW_RESTORE || cmd == SW_SHOWDEFAULT) nc = SW_SHOWNOACTIVATE;
    else if (cmd == SW_SHOWMAXIMIZED) nc = SW_SHOWNOACTIVATE;
    if (nc != cmd) LogFocusCall("ShowWindow", _ReturnAddress());
    return g_origShow(h, nc);
}
// The focus-loss filter (FocusWndProc, RunUnfocused) on the first top-level window from its creation, not a second later
// from the tagger thread: a copy whose foreground was handed back before the filter was in place stopped ticking (BS1).
void EarlyFilter(HWND h, HWND parent, DWORD style) {
    if (!h || parent || (style & WS_CHILD) || g_origWndProc || !Cfg().runUnfocused) return;
    wchar_t cls[64] = {};
    GetClassNameW(h, cls, 64);
    if (!wcsstr(cls, L"Unreal")) return;  // the game's own window only
    g_origWndProc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(h, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&FocusWndProc)));
    Log("window: focus-loss filter on %p from its creation", h);
}
// A new window created visible is activated (a just-launched process may take the foreground): created hidden here
// and shown without activation.
using CreateWinW_t = HWND(WINAPI*)(DWORD, LPCWSTR, LPCWSTR, DWORD, int, int, int, int, HWND, HMENU, HINSTANCE, LPVOID);
using CreateWinA_t = HWND(WINAPI*)(DWORD, LPCSTR, LPCSTR, DWORD, int, int, int, int, HWND, HMENU, HINSTANCE, LPVOID);
CreateWinW_t g_origCreateW = nullptr;
CreateWinA_t g_origCreateA = nullptr;
HWND WINAPI HookCreateWindowExW(DWORD ex, LPCWSTR cls, LPCWSTR name, DWORD style, int x, int y, int w, int h, HWND parent,
                                HMENU menu, HINSTANCE inst, LPVOID param) {
    const bool vis = (style & WS_VISIBLE) && !(style & WS_CHILD);
    HWND r = g_origCreateW(ex, cls, name, vis ? style & ~WS_VISIBLE : style, x, y, w, h, parent, menu, inst, param);
    EarlyFilter(r, parent, style);
    if (r && vis) LogFocusCall("CreateWindowExW (visible)", _ReturnAddress()), ShowWindow(r, SW_SHOWNOACTIVATE);
    return r;
}
HWND WINAPI HookCreateWindowExA(DWORD ex, LPCSTR cls, LPCSTR name, DWORD style, int x, int y, int w, int h, HWND parent,
                                HMENU menu, HINSTANCE inst, LPVOID param) {
    const bool vis = (style & WS_VISIBLE) && !(style & WS_CHILD);
    HWND r = g_origCreateA(ex, cls, name, vis ? style & ~WS_VISIBLE : style, x, y, w, h, parent, menu, inst, param);
    EarlyFilter(r, parent, style);
    if (r && vis) LogFocusCall("CreateWindowExA (visible)", _ReturnAddress()), ShowWindow(r, SW_SHOWNOACTIVATE);
    return r;
}
// SetFocus on a window whose top-level window is not active activates it (BS1 2e77684): only while this copy already
// has the foreground.
using SetFocus_t = HWND(WINAPI*)(HWND);
SetFocus_t g_origFocus = nullptr;
bool OwnWindow(HWND h) {
    DWORD pid = 0;
    if (h) GetWindowThreadProcessId(h, &pid);
    return pid == GetCurrentProcessId();
}
HWND WINAPI HookSetFocus(HWND h) {
    if (OwnWindow(GetForegroundWindow())) return g_origFocus(h);
    LogFocusCall("SetFocus (in the background)", _ReturnAddress());
    return GetFocus();
}
using SetPlace_t = BOOL(WINAPI*)(HWND, const WINDOWPLACEMENT*);
SetPlace_t g_origPlace = nullptr;
BOOL WINAPI HookSetWindowPlacement(HWND h, const WINDOWPLACEMENT* wp) {
    if (!wp) return g_origPlace(h, wp);
    WINDOWPLACEMENT c = *wp;
    if (c.showCmd == SW_SHOW) c.showCmd = SW_SHOWNA;
    else if (c.showCmd == SW_SHOWNORMAL || c.showCmd == SW_RESTORE || c.showCmd == SW_SHOWMAXIMIZED) c.showCmd = SW_SHOWNOACTIVATE;
    if (c.showCmd != wp->showCmd) LogFocusCall("SetWindowPlacement", _ReturnAddress());
    return g_origPlace(h, &c);
}
// Foreground hand-back guard (BS1 2e77684): a path outside the exe's imports can still activate the copy. When this
// copy finds itself in front without any user input in the last 1.5 s (a click or key on it is the user's choice and
// is left alone), the foreground goes back to the window that had it before (the foreground process may set it).
// For the copy's whole life: the 12-24 cases came 1.5 min (20:44) and about 20 min (22:31) after the start.
HWND g_userFg = nullptr;
DWORD WINAPI ForegroundGuardThread(LPVOID) {
    const ULONGLONG start = GetTickCount64();
    int handed = 0;
    for (;;) {
        Sleep(100);
        HWND fg = GetForegroundWindow();
        if (fg && !OwnWindow(fg)) {
            g_userFg = fg;
            continue;
        }
        if (!fg || !g_userFg || !IsWindow(g_userFg)) continue;
        LASTINPUTINFO li{sizeof(li), 0};
        // Not in the first 3 minutes: the startup grab came while the user was typing elsewhere and was left in front
        // (23:19:42).
        if (GetTickCount64() - start > 180000 && GetLastInputInfo(&li) && GetTickCount() - li.dwTime < 1500) {
            static HWND said = nullptr;
            if (said != fg) Log("window: this copy is in front right after user input: left there (the user's choice)"), said = fg;
            g_userFg = nullptr;  // learned again once the user moves on
            continue;
        }
        const BOOL ok = SetForegroundWindow(g_userFg);  // the real one (the IAT hook is the exe's only)
        if (handed++ < 20)
            Log("window: this background test copy took the foreground at %.1f s with no user input: handed back to the "
                "previous window -> %d", (GetTickCount64() - start) / 1000.0, ok);
        Sleep(500);
    }
}
void InstallNoFocusHooks() {
    if (!NoFocusCopy()) return;
    HMODULE exe = GetModuleHandleW(nullptr);
    g_origSetFg = reinterpret_cast<SetFg_t>(HookIat(exe, "USER32.dll", "SetForegroundWindow", reinterpret_cast<void*>(&HookSetForegroundWindow)));
    g_origBringTop = reinterpret_cast<SetFg_t>(HookIat(exe, "USER32.dll", "BringWindowToTop", reinterpret_cast<void*>(&HookBringWindowToTop)));
    g_origSetActive = reinterpret_cast<SetAct_t>(HookIat(exe, "USER32.dll", "SetActiveWindow", reinterpret_cast<void*>(&HookSetActiveWindow)));
    g_origSetPos = reinterpret_cast<SetPos_t>(HookIat(exe, "USER32.dll", "SetWindowPos", reinterpret_cast<void*>(&HookSetWindowPos)));
    g_origShow = reinterpret_cast<ShowWin_t>(HookIat(exe, "USER32.dll", "ShowWindow", reinterpret_cast<void*>(&HookShowWindow)));
    const bool hookedAct = g_origSetActive != nullptr, hookedPos = g_origSetPos != nullptr, hookedShow = g_origShow != nullptr;
    g_origCreateW = reinterpret_cast<CreateWinW_t>(HookIat(exe, "USER32.dll", "CreateWindowExW", reinterpret_cast<void*>(&HookCreateWindowExW)));
    g_origCreateA = reinterpret_cast<CreateWinA_t>(HookIat(exe, "USER32.dll", "CreateWindowExA", reinterpret_cast<void*>(&HookCreateWindowExA)));
    g_origFocus = reinterpret_cast<SetFocus_t>(HookIat(exe, "USER32.dll", "SetFocus", reinterpret_cast<void*>(&HookSetFocus)));
    g_origPlace = reinterpret_cast<SetPlace_t>(HookIat(exe, "USER32.dll", "SetWindowPlacement", reinterpret_cast<void*>(&HookSetWindowPlacement)));
    if (!g_origFocus) g_origFocus = &SetFocus;
    if (!g_origPlace) g_origPlace = &SetWindowPlacement;
    g_userFg = GetForegroundWindow();
    if (OwnWindow(g_userFg)) g_userFg = nullptr;
    if (HANDLE t = CreateThread(nullptr, 0, ForegroundGuardThread, nullptr, 0, nullptr)) CloseHandle(t);
    if (!g_origSetActive) g_origSetActive = &SetActiveWindow;
    if (!g_origSetPos) g_origSetPos = &SetWindowPos;
    if (!g_origShow) g_origShow = &ShowWindow;
    Log("window: background test copy: no-activate hooks SetForegroundWindow %d BringWindowToTop %d SetActiveWindow %d "
        "SetWindowPos %d ShowWindow %d CreateWindowEx %d/%d", g_origSetFg != nullptr, g_origBringTop != nullptr, hookedAct,
        hookedPos, hookedShow, g_origCreateW != nullptr, g_origCreateA != nullptr);
}

void InstallMultiInstanceHooks() {
    InstallNoFocusHooks();
    if (!Cfg().allowMultipleInstances) return;
    HMODULE exe = GetModuleHandleW(nullptr);
    g_origW = reinterpret_cast<CreateMutexW_t>(
        HookIat(exe, "KERNEL32.dll", "CreateMutexW", reinterpret_cast<void*>(&HookCreateMutexW)));
    g_origA = reinterpret_cast<CreateMutexA_t>(
        HookIat(exe, "KERNEL32.dll", "CreateMutexA", reinterpret_cast<void*>(&HookCreateMutexA)));
    if (!g_origW) g_origW = &CreateMutexW;
    if (!g_origA) g_origA = &CreateMutexA;
    g_origFindW = reinterpret_cast<FindWindowExW_t>(
        HookIat(exe, "USER32.dll", "FindWindowExW", reinterpret_cast<void*>(&HookFindWindowExW)));
    g_origFindA = reinterpret_cast<FindWindowExA_t>(
        HookIat(exe, "USER32.dll", "FindWindowExA", reinterpret_cast<void*>(&HookFindWindowExA)));
    if (!g_origFindW) g_origFindW = &FindWindowExW;
    if (!g_origFindA) g_origFindA = &FindWindowExA;
    g_origGetPropW = reinterpret_cast<GetPropW_t>(
        HookIat(exe, "USER32.dll", "GetPropW", reinterpret_cast<void*>(&HookGetPropW)));
    if (!g_origGetPropW) g_origGetPropW = &GetPropW;
}

void SetWindowStatus(const std::string& s) {
    std::wstring w(s.begin(), s.end());
    EnterCriticalSection(&g_statusLock);
    g_windowStatus = w;
    LeaveCriticalSection(&g_statusLock);
}

void StartWindowTagger() {
    InitializeCriticalSection(&g_statusLock);
    if (!Cfg().tagWindowTitle) return;
    HANDLE t = CreateThread(nullptr, 0, TaggerThread, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
}
}  // namespace coop
