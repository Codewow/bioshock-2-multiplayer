// Input isolation: when several copies run on one PC, only the copy whose window is in the
// foreground sees keyboard, mouse and gamepad input. The game reads input through DirectInput
// (our proxy creates it), raw input, GetAsyncKeyState/GetKeyState and XInput; each path is
// filtered while this process is in the background.
#include "input_isolation.h"

#include <windows.h>
#include <deque>
#include <set>
#include <string>
#include <cwctype>
#define DIRECTINPUT_VERSION 0x0800
#include <dinput.h>
#include <Xinput.h>
#include <MinHook.h>

#include "config.h"
#include "iat_hook.h"
#include "input_standin.h"
#include "log.h"

namespace coop {
namespace {
bool g_enabled = false;
bool g_hooksWanted = false;          // isolation or UI capture needs the hooks
volatile LONG g_uiCapture = 0;        // multiplayer menu open: the game gets no input

bool InBackground() {
    if (!g_enabled) return false;
    DWORD pid = 0;
    HWND fg = GetForegroundWindow();
    if (!fg) return true;
    GetWindowThreadProcessId(fg, &pid);
    return pid != GetCurrentProcessId();
}

// Mouse input seen while the UI has captured input (feeds the menu's cursor; the game's DirectInput
// mouse is usually exclusive, so Windows sends no WM_MOUSEMOVE).
CRITICAL_SECTION g_uiLock;
bool g_uiLockReady = false;
UiMouseInput g_uiMouse;
bool g_diMouseSeen = false;
const GUID kSysMouse = {0x6F1D2B60, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
void* g_mouseDev = nullptr;
void* g_kbdDev = nullptr;
// Synthetic key (autopilot): a DIK scan code held down for a while, seen through the keyboard device even
// in the background (a posted WM_KEYDOWN never reaches the game's DirectInput keyboard).
volatile LONG g_synthScan = 0;
volatile DWORD g_synthUntil = 0;
volatile LONG g_synthPhase = 0;  // buffered events: 0 none sent, 1 down sent, 2 up sent

void UiMouseAdd(long dx, long dy, long wheel, int button, int down) {
    if (!g_uiLockReady) return;
    EnterCriticalSection(&g_uiLock);
    g_uiMouse.dx += dx;
    g_uiMouse.dy += dy;
    g_uiMouse.wheel += wheel;
    if (button >= 0 && button < 3) {
        g_uiMouse.buttons[button] = down != 0;
        g_uiMouse.buttonsKnown = true;
    }
    g_uiMouse.valid = true;
    LeaveCriticalSection(&g_uiLock);
}

bool ShouldBlock() { return g_uiCapture != 0 || InBackground(); }
// Debug bisect (!iso <mask>): a set bit turns that path's isolation off. 1 key state, 2 raw input,
// 4 XInput, 8 DI GetDeviceState, 16 DI GetDeviceData, 32 cursor.
volatile LONG g_isoOff = 0;
bool Off(int bit) { return (g_isoOff & bit) != 0; }
// DirectInput devices other than the system mouse/keyboard (game controllers, HID joysticks).
std::set<void*> g_joysticks;
CRITICAL_SECTION g_joyLock;
bool g_joyLockReady = false;
bool IsJoystick(void* dev) {
    if (!g_joyLockReady) return false;
    EnterCriticalSection(&g_joyLock);
    const bool j = g_joysticks.count(dev) != 0;
    LeaveCriticalSection(&g_joyLock);
    return j;
}
std::set<void*> g_blockedDevs;  // controllers whose input is always dropped (ClassifyController)
bool IsBlockedDev(void* dev) {
    if (!g_joyLockReady) return false;
    EnterCriticalSection(&g_joyLock);
    const bool b = g_blockedDevs.count(dev) != 0;
    LeaveCriticalSection(&g_joyLock);
    return b;
}
// Controller input is dropped for devices that are not real gamepads/joysticks (a Rock Band guitar's
// whammy and tilt axes rest off-centre: the camera turned and looked up by itself), for every
// controller with [Testing] DisableJoysticks=1, and with the debug bit 64.
bool BlockJoystick(void* dev) {
    if (!IsJoystick(dev)) return false;
    return Cfg().disableJoysticks || Off(64) || IsBlockedDev(dev);
}

bool NameHas(const std::wstring& n, const wchar_t* sub) {
    std::wstring a = n, b = sub;
    for (auto& c : a) c = towlower(c);
    for (auto& c : b) c = towlower(c);
    return a.find(b) != std::wstring::npos;
}
// Decides whether a game controller's input is kept; logs the device and the reason.
bool ClassifyController(IDirectInputDevice8W* dev) {
    DIDEVICEINSTANCEW inst{};
    inst.dwSize = sizeof(inst);
    std::wstring name = L"?";
    DWORD type = 0;
    if (SUCCEEDED(dev->GetDeviceInfo(&inst))) {
        name = inst.tszProductName;
        type = inst.dwDevType;
    }
    const BYTE t = LOBYTE(type), sub = HIBYTE(LOWORD(type));
    const char* why = nullptr;
    for (const wchar_t* w : {L"guitar", L"rock band", L"harmonix", L"drum", L"turntable", L"dj hero", L"guitar hero"})
        if (NameHas(name, w)) why = "music controller (name)";
    if (!why && t != DI8DEVTYPE_GAMEPAD && t != DI8DEVTYPE_JOYSTICK && t != DI8DEVTYPE_1STPERSON)
        why = "not a gamepad/joystick (type)";
    if (!why && Cfg().disableJoysticks) why = "[Testing] DisableJoysticks=1";
    std::string n8(name.begin(), name.end());
    for (auto& c : n8) if (static_cast<unsigned char>(c) >= 0x80) c = '?';
    Log("input: controller '%s' type %#x/%#x: %s%s", n8.c_str(), t, sub, why ? "input dropped: " : "kept", why ? why : "");
    return why != nullptr;
}

// --- user32 key state -----------------------------------------------------------------------------
using GetKeyState_t = SHORT(WINAPI*)(int);
GetKeyState_t g_origAsync = nullptr, g_origKey = nullptr;
volatile LONG g_synthVk = 0;
volatile DWORD g_synthVkUntil = 0;
bool SynthVkDown(int vk) { return vk == g_synthVk && static_cast<LONG>(GetTickCount() - g_synthVkUntil) < 0; }
SHORT WINAPI HookGetAsyncKeyState(int vk) {
    {
        static int n = 0;
        if (vk == 'F' && n++ < 3) Log("input-diag: GetAsyncKeyState('F') called");
    }
    if (SynthVkDown(vk)) return static_cast<SHORT>(0x8000);
    SHORT r = g_origAsync(vk);
    return ShouldBlock() ? 0 : r;
}
SHORT WINAPI HookGetKeyState(int vk) {
    if (SynthVkDown(vk)) return static_cast<SHORT>(0x8000);
    SHORT r = g_origKey(vk);
    return ShouldBlock() ? 0 : r;
}

// --- cursor ---------------------------------------------------------------------------------------
// BS2 in a window turns the camera from cursor motion: it warps the cursor to its window centre
// (SetCursorPos) and reads it back (GetCursorPos). Two copies kept running unfocused (RunUnfocused)
// both did this, each reading the other's warp as mouse motion: both cameras spun. In the
// background a copy's warps are not applied and it reads back the position it last set.
using SetCursorPos_t = BOOL(WINAPI*)(int, int);
using GetCursorPos_t = BOOL(WINAPI*)(LPPOINT);
using ClipCursor_t = BOOL(WINAPI*)(const RECT*);
SetCursorPos_t g_origSetCursor = nullptr;
GetCursorPos_t g_origGetCursor = nullptr;
ClipCursor_t g_origClip = nullptr;
POINT g_fakeCursor{};
bool g_fakeCursorValid = false;
bool g_wasBackground = false;
BOOL WINAPI HookSetCursorPos(int x, int y) {
    if (g_uiCapture) return TRUE;  // co-op menu open: the game must not re-center the cursor under it
    if (g_enabled && !Off(32) && InBackground()) {
        g_fakeCursor = POINT{x, y};
        g_fakeCursorValid = true;
        return TRUE;
    }
    return g_origSetCursor(x, y);
}
BOOL WINAPI HookGetCursorPos(LPPOINT pt) {
    const bool bg = g_enabled && !Off(32) && InBackground();
    if (bg) {
        g_wasBackground = true;
        if (g_fakeCursorValid && pt) {
            *pt = g_fakeCursor;
            return TRUE;
        }
    } else if (g_wasBackground) {
        // Back in front: the first read must not see the whole distance the real cursor moved meanwhile.
        g_wasBackground = false;
        if (g_fakeCursorValid) {
            g_origSetCursor(g_fakeCursor.x, g_fakeCursor.y);
            if (pt) *pt = g_fakeCursor;
            return TRUE;
        }
    }
    const BOOL r = g_origGetCursor(pt);
    if (r && pt && !bg) {
        g_fakeCursor = *pt;
        g_fakeCursorValid = true;
    }
    return r;
}
BOOL WINAPI HookClipCursor(const RECT* r) {
    if (g_uiCapture && r) return TRUE;  // menu open: the cursor stays free
    if (g_enabled && InBackground() && r) return TRUE;  // never trap the cursor for another window
    return g_origClip(r);
}

// --- raw input ------------------------------------------------------------------------------------
using GetRawInputData_t = UINT(WINAPI*)(HRAWINPUT, UINT, LPVOID, PUINT, UINT);
GetRawInputData_t g_origRaw = nullptr;
UINT WINAPI HookGetRawInputData(HRAWINPUT h, UINT cmd, LPVOID data, PUINT size, UINT header) {
    UINT r = g_origRaw(h, cmd, data, size, header);
    {
        static int n = 0;
        if (cmd == RID_INPUT && data && r != static_cast<UINT>(-1) && r >= sizeof(RAWINPUTHEADER) &&
            static_cast<RAWINPUT*>(data)->header.dwType == RIM_TYPEKEYBOARD && n < 20) {
            ++n;
            const auto& k = static_cast<RAWINPUT*>(data)->data.keyboard;
            Log("input-diag: raw keyboard vk %#x make %#x flags %#x msg %#x", k.VKey, k.MakeCode, k.Flags, k.Message);
        }
    }
    if (cmd == RID_INPUT && data && r != static_cast<UINT>(-1) && r >= sizeof(RAWINPUTHEADER) && !Off(2) && ShouldBlock()) {
        auto* ri = static_cast<RAWINPUT*>(data);
        if (ri->header.dwType == RIM_TYPEMOUSE && g_uiCapture && !g_diMouseSeen) {
            const RAWMOUSE& m = ri->data.mouse;
            if (!(m.usFlags & MOUSE_MOVE_ABSOLUTE)) UiMouseAdd(m.lLastX, m.lLastY, 0, -1, 0);
            if (m.usButtonFlags & RI_MOUSE_WHEEL) UiMouseAdd(0, 0, static_cast<SHORT>(m.usButtonData), -1, 0);
            const USHORT f = m.usButtonFlags;
            if (f & RI_MOUSE_LEFT_BUTTON_DOWN) UiMouseAdd(0, 0, 0, 0, 1);
            if (f & RI_MOUSE_LEFT_BUTTON_UP) UiMouseAdd(0, 0, 0, 0, 0);
            if (f & RI_MOUSE_RIGHT_BUTTON_DOWN) UiMouseAdd(0, 0, 0, 1, 1);
            if (f & RI_MOUSE_RIGHT_BUTTON_UP) UiMouseAdd(0, 0, 0, 1, 0);
        }
        if (ri->header.dwType == RIM_TYPEMOUSE) {
            ri->data.mouse.lLastX = 0;
            ri->data.mouse.lLastY = 0;
            ri->data.mouse.usButtonFlags = 0;
            ri->data.mouse.usButtonData = 0;
        } else if (ri->header.dwType == RIM_TYPEKEYBOARD) {
            ri->data.keyboard.VKey = 0xFF;  // "no key": discarded by keyboard handlers
            ri->data.keyboard.MakeCode = 0;
        }
    }
    return r;
}

// --- XInput (imported by ordinal, so hook the export itself) ---------------------------------------
using XInputGetState_t = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
XInputGetState_t g_origXState = nullptr;
// XInput pads that are not gamepads (a Rock Band / Guitar Hero guitar is an XInput device whose whammy
// and tilt sit on the right stick, off-centre at rest: the camera turned and looked up on its own)
// are reported as not connected. Subtype from XInputGetCapabilities, re-checked every 5 s (hot plug).
using XInputGetCaps_t = DWORD(WINAPI*)(DWORD, DWORD, XINPUT_CAPABILITIES*);
XInputGetCaps_t g_xGetCaps = nullptr;
struct PadInfo { DWORD checkedMs = 0; bool drop = false; BYTE sub = 0xFF; };
PadInfo g_pads[4];
bool DropPad(DWORD user) {
    if (user >= 4 || !g_xGetCaps) return false;
    PadInfo& p = g_pads[user];
    const DWORD now = GetTickCount();
    if (p.checkedMs && now - p.checkedMs < 5000) return p.drop;
    p.checkedMs = now;
    XINPUT_CAPABILITIES caps{};
    if (g_xGetCaps(user, 0, &caps) != ERROR_SUCCESS) return p.drop = false;
    const BYTE sub = caps.SubType;
    // 1 gamepad, 2 wheel, 3 arcade stick, 4 flight stick, 0x13 arcade pad; guitars 6/7/0x0B, drums 8, dance pad 5.
    const bool drop = !(sub == XINPUT_DEVSUBTYPE_GAMEPAD || sub == XINPUT_DEVSUBTYPE_ARCADE_STICK ||
                        sub == XINPUT_DEVSUBTYPE_FLIGHT_STICK || sub == 0x13);
    if (sub != p.sub)
        Log("input: XInput pad %lu subtype %#x: %s", user, sub, drop ? "input dropped (not a gamepad: guitar, drums, ...)" : "kept");
    p.sub = sub;
    return p.drop = drop;
}
// Test injection: a synthetic pad 0 holding these buttons until the time given (in-process, no OS input).
volatile LONG g_synthPadButtons = 0;
volatile DWORD g_synthPadUntil = 0;  // connected until then (500 ms after the release, so the release is seen)
volatile DWORD g_synthPadDownUntil = 0;
DWORD WINAPI HookXInputGetState(DWORD user, XINPUT_STATE* st) {
    // Once used the pad stays connected (a pad that goes away brings up "Controller ... disconnected", 19:18 test).
    if (user == 0 && st && g_synthPadUntil) {
        static DWORD packet = 1;
        ZeroMemory(st, sizeof(*st));
        st->dwPacketNumber = ++packet;
        if (static_cast<LONG>(GetTickCount() - g_synthPadDownUntil) < 0) st->Gamepad.wButtons = static_cast<WORD>(g_synthPadButtons);
        return ERROR_SUCCESS;
    }
    if (Cfg().disableGamepad) return ERROR_DEVICE_NOT_CONNECTED;
    if (DropPad(user)) return ERROR_DEVICE_NOT_CONNECTED;
    // 04:33 (guest, main menu, twice in ~450 launches): execution at 0 right after the game's XInputGetState call.
    if (!g_origXState) return ERROR_DEVICE_NOT_CONNECTED;
    DWORD r = g_origXState(user, st);
    if (r == ERROR_SUCCESS && st && !Off(4) && ShouldBlock()) ZeroMemory(&st->Gamepad, sizeof(st->Gamepad));
    return r;
}

// --- DirectInput devices --------------------------------------------------------------------------
using GetDeviceState_t = HRESULT(STDMETHODCALLTYPE*)(IDirectInputDevice8W*, DWORD, LPVOID);
using GetDeviceData_t = HRESULT(STDMETHODCALLTYPE*)(IDirectInputDevice8W*, DWORD, LPDIDEVICEOBJECTDATA, LPDWORD, DWORD);
using CreateDevice_t = HRESULT(STDMETHODCALLTYPE*)(IDirectInput8W*, REFGUID, LPDIRECTINPUTDEVICE8W*, LPUNKNOWN);
GetDeviceState_t g_origState = nullptr;
GetDeviceData_t g_origData = nullptr;
CreateDevice_t g_origCreate = nullptr;

// Test injection (BioShock 1 903d732): queued DirectInput events, each handed out on the game's next buffered read
// of that device once due, also in the background when the read fails (device not acquired). No OS input, no focus.
struct InjEvent {
    int dev;  // 0 mouse, 1 keyboard
    DWORD ofs, data, due;
};
CRITICAL_SECTION g_injLock;
bool g_injLockReady = false;
std::deque<InjEvent> g_injQueue;
void QueueEvent(int devKind, DWORD ofs, DWORD data, DWORD delayMs) {
    if (!g_injLockReady) return;
    EnterCriticalSection(&g_injLock);
    g_injQueue.push_back({devKind, ofs, data, GetTickCount() + delayMs});
    LeaveCriticalSection(&g_injLock);
}
bool PopDueEvent(void* dev, InjEvent& out) {
    if (!g_injLockReady) return false;
    const int kind = dev == g_mouseDev ? 0 : dev == g_kbdDev ? 1 : -1;
    if (kind < 0) return false;
    bool got = false;
    EnterCriticalSection(&g_injLock);
    for (auto it = g_injQueue.begin(); it != g_injQueue.end(); ++it)
        if (it->dev == kind) {  // in order per device
            if (static_cast<LONG>(GetTickCount() - it->due) >= 0) {
                out = *it;
                g_injQueue.erase(it);
                got = true;
            }
            break;
        }
    LeaveCriticalSection(&g_injLock);
    return got;
}
// The game may read other device objects than the ones CreateDevice returned for GUID_SysMouse / GUID_SysKeyboard
// (BS1, 2026-12-24): each read device's type is learnt once (GetDeviceInfo, DI8DEVTYPE_MOUSE / KEYBOARD).
void LearnDevice(IDirectInputDevice8W* dev) {
    if (dev == g_mouseDev || dev == g_kbdDev || IsJoystick(dev)) return;
    static void* known[8] = {};
    for (void* k : known)
        if (k == dev) return;
    for (auto& k : known)
        if (!k) {
            k = dev;
            break;
        }
    DIDEVICEINSTANCEW di{};
    di.dwSize = sizeof(di);
    if (FAILED(dev->GetDeviceInfo(&di))) return;
    const BYTE type = static_cast<BYTE>(di.dwDevType & 0xFF);
    if (type == DI8DEVTYPE_MOUSE) {
        Log("input: the game reads mouse device %p (was %p)", dev, g_mouseDev);
        g_mouseDev = dev;
    } else if (type == DI8DEVTYPE_KEYBOARD) {
        Log("input: the game reads keyboard device %p (was %p)", dev, g_kbdDev);
        g_kbdDev = dev;
    }
}

// Stand-in mice (input_standin.h): the game made two and reads one of them. A real device is learned on its first
// read (LearnDevice); a stand-in's read never passes the device hooks, so the read one is learned here (test
// injection goes to g_mouseDev: live 12-30, `!input inject newgame` went to the unread stand-in, the menu never moved).
void* g_standInMice[4] = {};
void LearnStandIn(void* dev) {
    if (dev == g_mouseDev || !IsStandInDevice(dev)) return;
    for (void* m : g_standInMice)
        if (m == dev) {
            Log("input: the game reads stand-in mouse %p (was %p)", dev, g_mouseDev);
            g_mouseDev = dev;
            return;
        }
}
HRESULT AfterGetDeviceState(void* dev, DWORD cb, LPVOID data, HRESULT hr);
HRESULT STDMETHODCALLTYPE HookGetDeviceState(IDirectInputDevice8W* dev, DWORD cb, LPVOID data) {
    if (BlockJoystick(dev)) return DIERR_INPUTLOST;
    LearnDevice(dev);
    if (cb == 256 && g_synthScan) {
        static int said = 0;
        if (said++ < 4) Log("input-diag: keyboard GetDeviceState called with a synthetic key pending (dev %p, kbd %p)", dev, g_kbdDev);
    }
    return AfterGetDeviceState(dev, cb, data, g_origState(dev, cb, data));
}
// After a state read, real device or stand-in (input_standin.h): background blocking, UI mouse, synthetic keys.
HRESULT AfterGetDeviceState(void* dev, DWORD cb, LPVOID data, HRESULT hr) {
    LearnStandIn(dev);
    // A stand-in mouse never moves: leave the UI cursor to raw input (remote input arrives there).
    if (SUCCEEDED(hr) && data && g_uiCapture && dev == g_mouseDev && !IsStandInDevice(dev) &&
        (cb == sizeof(DIMOUSESTATE) || cb == sizeof(DIMOUSESTATE2))) {
        const auto* ms = static_cast<const DIMOUSESTATE*>(data);
        g_diMouseSeen = true;
        UiMouseAdd(ms->lX, ms->lY, ms->lZ, -1, 0);
        for (int b = 0; b < 3; ++b) UiMouseAdd(0, 0, 0, b, (ms->rgbButtons[b] & 0x80) != 0);
    }
    if (SUCCEEDED(hr) && data && !Off(8) && ShouldBlock()) {
        ZeroMemory(data, cb);
        if (cb == sizeof(DIJOYSTATE) || cb == sizeof(DIJOYSTATE2)) {
            // Centre POV hats (-1 = centred); axes report 0 which games treat as a range edge only
            // if they use unsigned ranges, BioShock uses XInput for pads so this is a fallback.
            auto* js = static_cast<DIJOYSTATE*>(data);
            for (auto& pov : js->rgdwPOV) pov = static_cast<DWORD>(-1);
        }
    }
    // In the background the keyboard is not acquired (foreground cooperative level) and the call fails: a
    // synthetic key still reports success with only that key down.
    if (data && cb == 256 && g_synthScan && static_cast<LONG>(GetTickCount() - g_synthUntil) < 0) {
        if (FAILED(hr)) ZeroMemory(data, cb), hr = DI_OK;
        static_cast<BYTE*>(data)[g_synthScan & 0xFF] = 0x80;
    }
    return hr;
}

HRESULT AfterGetDeviceData(void* dev, DWORD cb, void* buf, DWORD* inOut, DWORD flags, DWORD cap, HRESULT hr);
HRESULT STDMETHODCALLTYPE HookGetDeviceData(IDirectInputDevice8W* dev, DWORD cb, LPDIDEVICEOBJECTDATA buf,
                                            LPDWORD inOut, DWORD flags) {
    const DWORD cap = inOut ? *inOut : 0;  // the caller's buffer capacity (events)
    if (dev == g_kbdDev && g_synthScan) {  // is the keyboard read at all while a synthetic key is pending?
        static int said = 0;
        if (said++ < 4) Log("input-diag: keyboard GetDeviceData called with a synthetic key pending (cap %lu)", cap);
    }
    if (BlockJoystick(dev)) {
        if (inOut) *inOut = 0;
        return DIERR_INPUTLOST;
    }
    LearnDevice(dev);
    return AfterGetDeviceData(dev, cb, buf, inOut, flags, cap, g_origData(dev, cb, buf, inOut, flags));
}
// After a buffered read, real device or stand-in: as AfterGetDeviceState (plus test injection).
HRESULT AfterGetDeviceData(void* dev, DWORD cb, void* buf_, DWORD* inOut, DWORD flags, DWORD cap, HRESULT hr) {
    auto* buf = static_cast<LPDIDEVICEOBJECTDATA>(buf_);
    LearnStandIn(dev);
    if (SUCCEEDED(hr) && inOut && buf && g_uiCapture && dev == g_mouseDev && !IsStandInDevice(dev) && cb >= 16) {
        // Buffered mouse events: dwOfs = DIMOFS_X/Y/Z/BUTTONn, dwData = delta or 0x80 when pressed.
        g_diMouseSeen = true;
        for (DWORD i = 0; i < *inOut; ++i) {
            const auto* e = reinterpret_cast<const DIDEVICEOBJECTDATA*>(reinterpret_cast<const BYTE*>(buf) + i * cb);
            const long v = static_cast<long>(e->dwData);
            switch (e->dwOfs) {
                case 0:  /* DIMOFS_X */ UiMouseAdd(v, 0, 0, -1, 0); break;
                case 4:  /* DIMOFS_Y */ UiMouseAdd(0, v, 0, -1, 0); break;
                case 8:  /* DIMOFS_Z */ UiMouseAdd(0, 0, v, -1, 0); break;
                case 12: /* DIMOFS_BUTTON0 */ UiMouseAdd(0, 0, 0, 0, (v & 0x80) != 0); break;
                case 13: /* DIMOFS_BUTTON1 */ UiMouseAdd(0, 0, 0, 1, (v & 0x80) != 0); break;
                case 14: /* DIMOFS_BUTTON2 */ UiMouseAdd(0, 0, 0, 2, (v & 0x80) != 0); break;
                default: break;
            }
        }
    }
    // Drain the buffer as usual but report no events while in the background / UI capture.
    if (SUCCEEDED(hr) && inOut && !Off(16) && ShouldBlock() && !(flags & DIGDD_PEEK)) *inOut = 0;
    // Synthetic key as buffered events on the keyboard device: one press, then one release when it ends.
    if (FAILED(hr) && inOut && buf && dev == g_kbdDev && g_synthScan && cb >= sizeof(DIDEVICEOBJECTDATA) && !(flags & DIGDD_PEEK)) {
        static int said = 0;
        if (said++ < 3) Log("input: keyboard GetDeviceData failed (%#lx) in the background; synthetic key reported anyway", hr);
        *inOut = 0;
        hr = DI_OK;
    }
    if (SUCCEEDED(hr) && inOut && buf && dev == g_kbdDev && g_synthScan && cb >= sizeof(DIDEVICEOBJECTDATA) && !(flags & DIGDD_PEEK)) {
        const bool held = static_cast<LONG>(GetTickCount() - g_synthUntil) < 0;
        const LONG phase = g_synthPhase;
        if (((phase == 0 && held) || (phase == 1 && !held)) && *inOut < cap) {
            // Room for one more event: the caller's capacity was *inOut before the call; append if it was not filled.
            auto* e = reinterpret_cast<DIDEVICEOBJECTDATA*>(reinterpret_cast<BYTE*>(buf) + (*inOut) * cb);
            ZeroMemory(e, cb);
            e->dwOfs = static_cast<DWORD>(g_synthScan & 0xFF);
            e->dwData = phase == 0 ? 0x80 : 0;
            e->dwTimeStamp = GetTickCount();
            ++*inOut;
            g_synthPhase = phase + 1;
            if (phase == 1) g_synthScan = 0;
        }
    }
    // Queued test events (!input inject): one per read, when due.
    if (inOut && buf && cb >= 16 && cap > 0 && !(flags & DIGDD_PEEK)) {
        InjEvent ev{};
        if (PopDueEvent(dev, ev)) {
            if (FAILED(hr)) *inOut = 0, hr = DI_OK;
            if (*inOut < cap) {
                auto* e = reinterpret_cast<DIDEVICEOBJECTDATA*>(reinterpret_cast<BYTE*>(buf) + (*inOut) * cb);
                ZeroMemory(e, cb);
                e->dwOfs = ev.ofs;
                e->dwData = ev.data;
                e->dwTimeStamp = GetTickCount();
                ++*inOut;
            }
        }
    }
    return hr;
}

bool g_deviceHooked = false;
bool g_diWide = true;  // the hooked IDirectInput8 is the W version (its devices are IDirectInputDevice8W)
HRESULT STDMETHODCALLTYPE HookCreateDevice(IDirectInput8W* di, REFGUID guid, LPDIRECTINPUTDEVICE8W* out,
                                           LPUNKNOWN outer) {
    HRESULT hr = g_origCreate(di, guid, out, outer);
    const bool sys = guid.Data1 >= 0x6F1D2B60 && guid.Data1 <= 0x6F1D2B83 && guid.Data2 == 0xD5A0;  // GUID_Sys*
    Log("input: CreateDevice {%08lX-%04X-%04X} -> %#lx %p%s", guid.Data1, guid.Data2, guid.Data3, hr, out ? *out : nullptr,
        sys ? "" : " (game controller)");
    // No mouse (or keyboard) attached: the game's startup uses the system mouse without checking the result and
    // crashes, so hand it a stand-in that never has input (a controller and raw input still work).
    static const GUID kSysKeyboard = {0x6F1D2B61, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
    const bool sysMouse = IsEqualGUID(guid, kSysMouse) != 0, sysKbd = IsEqualGUID(guid, kSysKeyboard) != 0;
    if (FAILED(hr) && out && !outer && (sysMouse || sysKbd)) {
        if (void* s = CreateStandInDevice(sysMouse ? StandInKind::Mouse : StandInKind::Keyboard, g_diWide)) {
            *out = static_cast<LPDIRECTINPUTDEVICE8W>(s);
            if (sysMouse)
                for (void*& m : g_standInMice)
                    if (!m) {
                        m = s;
                        break;
                    }
            static LONG saidMouse = 0, saidKbd = 0;
            if (InterlockedExchange(sysMouse ? &saidMouse : &saidKbd, 1) == 0)
                Log(sysMouse ? "input: no system mouse, using a stand-in" : "input: no system keyboard, using a stand-in");
            hr = DI_OK;
        }
    }
    if (SUCCEEDED(hr) && out && *out && !sys && g_joyLockReady) {
        const bool block = ClassifyController(*out);
        EnterCriticalSection(&g_joyLock);
        g_joysticks.insert(*out);
        if (block) g_blockedDevs.insert(*out);
        LeaveCriticalSection(&g_joyLock);
    }
    if (SUCCEEDED(hr) && out && *out && guid.Data1 == 0x6F1D2B61 && guid.Data2 == 0xD5A0) {  // GUID_SysKeyboard
        g_kbdDev = *out;
        Log("input: system keyboard device %p", g_kbdDev);
    }
    if (SUCCEEDED(hr) && out && *out && IsEqualGUID(guid, kSysMouse)) {
        g_mouseDev = *out;
        Log("input: system mouse device %p", g_mouseDev);
    }
    // Device hooks go on a real device's vtable (the stand-in calls the same filters itself).
    if (SUCCEEDED(hr) && out && *out && !g_deviceHooked && g_hooksWanted && !IsStandInDevice(*out)) {
        g_deviceHooked = true;
        void** vt = *reinterpret_cast<void***>(*out);
        // IDirectInputDevice8: 9 = GetDeviceState, 10 = GetDeviceData (shared by all devices).
        bool ok = MH_CreateHook(vt[9], reinterpret_cast<void*>(&HookGetDeviceState),
                                reinterpret_cast<void**>(&g_origState)) == MH_OK &&
                  MH_CreateHook(vt[10], reinterpret_cast<void*>(&HookGetDeviceData),
                                reinterpret_cast<void**>(&g_origData)) == MH_OK &&
                  MH_EnableHook(vt[9]) == MH_OK && MH_EnableHook(vt[10]) == MH_OK;
        Log("input: DirectInput device hooks %s", ok ? "installed" : "FAILED");
    }
    return hr;
}
}  // namespace

BOOL CALLBACK OwnWindowProc(HWND h, LPARAM lp) {
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid == GetCurrentProcessId() && IsWindowVisible(h) && !GetWindow(h, GW_OWNER)) {
        *reinterpret_cast<HWND*>(lp) = h;
        return FALSE;
    }
    return TRUE;
}
HWND OwnMainWindow() {
    HWND w = nullptr;
    EnumWindows(&OwnWindowProc, reinterpret_cast<LPARAM>(&w));
    return w;
}
// A key as the window would get it, posted in-process to this copy's own window (no OS-level input, no focus).
void PostOwnKey(HWND w, unsigned vk) {
    if (!w) return;
    const UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    const bool ext = vk == VK_UP || vk == VK_DOWN || vk == VK_LEFT || vk == VK_RIGHT;
    const LPARAM down = 1 | (static_cast<LPARAM>(sc) << 16) | (ext ? (1 << 24) : 0);
    PostMessageW(w, WM_KEYDOWN, vk, down);
    if (vk == VK_RETURN || vk == VK_SPACE) PostMessageW(w, WM_CHAR, vk == VK_RETURN ? '\r' : ' ', down);
    PostMessageW(w, WM_KEYUP, vk, down | 0xC0000000);
}

void InjectKey(int dikScan, int ms, int vk) {
    g_synthVk = vk;
    g_synthVkUntil = GetTickCount() + static_cast<DWORD>(ms);
    g_synthPhase = 0;
    g_synthUntil = GetTickCount() + static_cast<DWORD>(ms);
    g_synthScan = dikScan;
}

void InputInjectCommand(const char* a) {
    // mouse<0-2> [holdMs] | move dx dy | key <scancodeHex> [holdMs]; moves in steps of at most 40 counts, 10 ms apart
    while (*a == ' ') ++a;
    int hold = 120;
    if (!strncmp(a, "mouse", 5)) {
        const int b = a[5] >= '0' && a[5] <= '2' ? a[5] - '0' : 0;
        if (a[5] && a[6]) sscanf_s(a + 6, "%d", &hold);
        QueueEvent(0, 12 + b, 0x80, 0);
        QueueEvent(0, 12 + b, 0, static_cast<DWORD>(hold));
        Log("input: TEST inject mouse button %d, held %d ms (mouse device %p)", b, hold, g_mouseDev);
    } else if (!strncmp(a, "move ", 5)) {
        long dx = 0, dy = 0;
        sscanf_s(a + 5, "%ld %ld", &dx, &dy);
        DWORD t = 0;
        Log("input: TEST inject mouse move %ld %ld (mouse device %p)", dx, dy, g_mouseDev);
        while (dx || dy) {
            const long sx = dx > 40 ? 40 : dx < -40 ? -40 : dx, sy = dy > 40 ? 40 : dy < -40 ? -40 : dy;
            if (sx) QueueEvent(0, 0, static_cast<DWORD>(sx), t);
            if (sy) QueueEvent(0, 4, static_cast<DWORD>(sy), t);
            dx -= sx, dy -= sy, t += 10;
        }
    } else if (!strncmp(a, "key ", 4)) {
        unsigned sc = 0;
        sscanf_s(a + 4, "%x %d", &sc, &hold);
        QueueEvent(1, sc & 0xFF, 0x80, 0);
        QueueEvent(1, sc & 0xFF, 0, static_cast<DWORD>(hold));
        // The keyboard is also read through GetAsyncKeyState / GetKeyState (17:24: a queued SPACE alone did not close
        // the death popup; the game read no keyboard device): the same key's VK is reported down for the hold time.
        const UINT vk = MapVirtualKeyW(sc & 0xFF, MAPVK_VSC_TO_VK);
        g_synthVk = static_cast<LONG>(vk);
        g_synthVkUntil = GetTickCount() + static_cast<DWORD>(hold);
        Log("input: TEST inject key scancode 0x%02x (VK %#x), held %d ms (keyboard device %p)", sc & 0xFF, vk, hold, g_kbdDev);
    } else if (!strncmp(a, "post ", 5)) {  // post <VK hex>: WM_KEYDOWN/WM_CHAR/WM_KEYUP to this copy's own window
        unsigned vk = 0;
        sscanf_s(a + 5, "%x", &vk);
        HWND w = OwnMainWindow();
        PostOwnKey(w, vk);
        Log("input: TEST posted key VK %#x to the own window %p", vk, static_cast<void*>(w));
    } else if (!strncmp(a, "newgame", 7)) {
        // newgame [1|2|3]: the main menu's New Game and a difficulty (2 = medium), the way a player clicks them: the
        // game's own cursor (DirectInput mouse, queued to this copy only) is pushed to the top-left corner, then moved
        // onto the items. Posted window clicks do nothing here (the Flash menu reads the DirectInput mouse; 17:58).
        int diff = 2;
        if (a[7] == ' ') sscanf_s(a + 8, "%d", &diff);
        if (diff < 1 || diff > 3) diff = 2;
        RECT rc{};
        HWND w = OwnMainWindow();
        if (w) GetClientRect(w, &rc);
        const float h = rc.bottom > 0 ? static_cast<float>(rc.bottom) : 540.f, wd = rc.right > 0 ? static_cast<float>(rc.right) : 960.f;
        const float perUnit = 1.89f * h / 540.f;  // cursor pixels per mouse unit, linear from the corner (measured at 960x540, 18:05)
        DWORD t = 0;
        auto move = [&](float dxPx, float dyPx) {
            long dx = static_cast<long>(dxPx / perUnit), dy = static_cast<long>(dyPx / perUnit);
            while (dx || dy) {
                const long sx = dx > 40 ? 40 : dx < -40 ? -40 : dx, sy = dy > 40 ? 40 : dy < -40 ? -40 : dy;
                if (sx) QueueEvent(0, 0, static_cast<DWORD>(sx), t);
                if (sy) QueueEvent(0, 4, static_cast<DWORD>(sy), t);
                dx -= sx, dy -= sy, t += 10;
            }
        };
        auto click = [&]() {
            t += 250;
            QueueEvent(0, 12, 0x80, t);
            QueueEvent(0, 12, 0, t + 120);
            t += 400;
        };
        move(-2.f * wd, -2.f * h);  // the corner
        t += 200;
        const float x = 0.498f * wd, newGameY = 0.593f * h, diffY = (0.676f + 0.041f * (diff - 1)) * h;
        move(x, newGameY);
        click();
        t += 2500;  // the difficulty list
        move(0.f, diffY - newGameY);
        click();
        Log("input: menu New Game, difficulty %d: cursor moves and clicks queued over %lu ms (window %ldx%ld)", diff, t, rc.right, rc.bottom);
    } else if (!strncmp(a, "click ", 6)) {  // click <x> <y>: a posted left click at client x,y of this copy's own window
        int x = 0, y = 0;
        sscanf_s(a + 6, "%d %d", &x, &y);
        HWND w = OwnMainWindow();
        if (w) {
            const LPARAM at = MAKELPARAM(x, y);
            PostMessageW(w, WM_MOUSEMOVE, 0, at);
            PostMessageW(w, WM_LBUTTONDOWN, MK_LBUTTON, at);
            PostMessageW(w, WM_LBUTTONUP, 0, at);
        }
        Log("input: TEST posted click at %d,%d to the own window %p", x, y, static_cast<void*>(w));
    } else if (!strcmp(a, "pad on")) {  // a synthetic pad 0, connected with nothing pressed (before the first press)
        if (!g_synthPadUntil) g_synthPadUntil = 1;
        Log("input: TEST synthetic pad 0 connected");
    } else if (!strncmp(a, "pad ", 4)) {  // pad <XINPUT buttons hex> [holdMs]: e.g. 1000 = A
        unsigned b = 0;
        sscanf_s(a + 4, "%x %d", &b, &hold);
        g_synthPadButtons = static_cast<LONG>(b & 0xFFFF);
        g_synthPadDownUntil = GetTickCount() + static_cast<DWORD>(hold);
        g_synthPadUntil = g_synthPadDownUntil + 500;
        Log("input: TEST inject pad buttons %#x, held %d ms (synthetic pad 0)", b & 0xFFFF, hold);
    } else {
        Log("input: inject mouse<0-2> [holdMs] | move dx dy | key <scanHex> [holdMs] | pad <buttonsHex> [holdMs]");
    }
}

void InstallInputIsolation() {
    InitializeCriticalSection(&g_injLock);
    g_injLockReady = true;
    InitializeCriticalSection(&g_uiLock);
    g_uiLockReady = true;
    InitializeCriticalSection(&g_joyLock);
    g_joyLockReady = true;
    g_enabled = Cfg().allowMultipleInstances && !Cfg().backgroundInput;
    // The overlay's multiplayer menu also needs the hooks (to keep input away from the game while
    // it is open); they pass everything through otherwise.
    g_hooksWanted = g_enabled || Cfg().overlayEnabled;
    if (!g_hooksWanted) return;
    MH_STATUS s = MH_Initialize();
    if (s != MH_OK && s != MH_ERROR_ALREADY_INITIALIZED) {
        Log("input: MH_Initialize failed (%d)", s);
        g_enabled = false;
        g_hooksWanted = false;
        return;
    }
    HMODULE exe = GetModuleHandleW(nullptr);
    g_origAsync = reinterpret_cast<GetKeyState_t>(
        HookIat(exe, "USER32.dll", "GetAsyncKeyState", reinterpret_cast<void*>(&HookGetAsyncKeyState)));
    g_origKey = reinterpret_cast<GetKeyState_t>(
        HookIat(exe, "USER32.dll", "GetKeyState", reinterpret_cast<void*>(&HookGetKeyState)));
    g_origRaw = reinterpret_cast<GetRawInputData_t>(
        HookIat(exe, "USER32.dll", "GetRawInputData", reinterpret_cast<void*>(&HookGetRawInputData)));
    if (g_enabled) {
        g_origSetCursor = reinterpret_cast<SetCursorPos_t>(
            HookIat(exe, "USER32.dll", "SetCursorPos", reinterpret_cast<void*>(&HookSetCursorPos)));
        g_origGetCursor = reinterpret_cast<GetCursorPos_t>(
            HookIat(exe, "USER32.dll", "GetCursorPos", reinterpret_cast<void*>(&HookGetCursorPos)));
        g_origClip = reinterpret_cast<ClipCursor_t>(
            HookIat(exe, "USER32.dll", "ClipCursor", reinterpret_cast<void*>(&HookClipCursor)));
    }
    Log("input: hooks on, isolation=%d (async=%d key=%d raw=%d cursor=%d/%d/%d)", g_enabled, g_origAsync != nullptr,
        g_origKey != nullptr, g_origRaw != nullptr, g_origSetCursor != nullptr, g_origGetCursor != nullptr,
        g_origClip != nullptr);
}

void InstallXInputIsolation() {
    static bool done = false;
    if (done) return;
    done = true;
    MH_STATUS st = MH_Initialize();
    if (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED) return;
    // Not in DllMain: loading a DLL under the loader lock can deadlock.
    HMODULE x = GetModuleHandleW(L"xinput1_3.dll");
    if (!x) x = LoadLibraryW(L"xinput1_3.dll");
    void* fn = x ? reinterpret_cast<void*>(GetProcAddress(x, "XInputGetState")) : nullptr;
    g_xGetCaps = x ? reinterpret_cast<XInputGetCaps_t>(GetProcAddress(x, "XInputGetCapabilities")) : nullptr;
    bool ok = fn && MH_CreateHook(fn, reinterpret_cast<void*>(&HookXInputGetState),
                                  reinterpret_cast<void**>(&g_origXState)) == MH_OK &&
              MH_EnableHook(fn) == MH_OK;
    Log("input: XInput isolation %s", ok ? "on" : "FAILED");
}

void OnDirectInputCreated(void* directInput8, bool wide) {
    // Hooked even with isolation and the overlay off: the no-mouse stand-in needs CreateDevice.
    if (!directInput8 || g_origCreate) return;
    MH_STATUS s = MH_Initialize();
    if (s != MH_OK && s != MH_ERROR_ALREADY_INITIALIZED) {
        Log("input: MH_Initialize failed (%d)", s);
        return;
    }
    g_diWide = wide;
    if (g_hooksWanted) SetStandInReadHooks(&AfterGetDeviceState, &AfterGetDeviceData);
    void** vt = *reinterpret_cast<void***>(directInput8);
    // IDirectInput8: 3 = CreateDevice.
    if (MH_CreateHook(vt[3], reinterpret_cast<void*>(&HookCreateDevice), reinterpret_cast<void**>(&g_origCreate)) ==
            MH_OK &&
        MH_EnableHook(vt[3]) == MH_OK)
        Log("input: hooked IDirectInput8::CreateDevice");
    else
        Log("input: could not hook CreateDevice");
}

void SetIsolationOffMask(int mask) {
    InterlockedExchange(&g_isoOff, mask);
    Log("input: isolation off-mask %#x", mask);
}

void SetUiInputCapture(bool on) {
    if ((g_uiCapture != 0) == on) return;
    InterlockedExchange(&g_uiCapture, on ? 1 : 0);
    if (g_uiLockReady) {
        EnterCriticalSection(&g_uiLock);
        g_uiMouse = UiMouseInput{};
        LeaveCriticalSection(&g_uiLock);
    }
    Log("input: UI capture %s (hooks %s)", on ? "on" : "off", g_hooksWanted ? "installed" : "NOT installed");
}

bool UiInputCaptured() { return g_uiCapture != 0; }

UiMouseInput TakeUiMouseInput() {
    UiMouseInput r;
    if (!g_uiLockReady) return r;
    EnterCriticalSection(&g_uiLock);
    r = g_uiMouse;
    g_uiMouse.dx = g_uiMouse.dy = g_uiMouse.wheel = 0;
    g_uiMouse.valid = false;  // buttons keep their last state
    LeaveCriticalSection(&g_uiLock);
    return r;
}
}  // namespace coop
