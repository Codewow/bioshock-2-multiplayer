// Auto-continue past the "Press SPACE to continue" screen that BS2 shows after every load.
//
// The loading screen is a native object (vtable RVA 0x152ee34, size 0x8c; see docs/architecture.md):
//   +0x68 input object; its vtbl[3]() returns true when the player pressed continue
//   +0x6c continue flag: set by Tick when input says pressed and +0x70 is set; IsDone (vtbl[11])
//         returns true when it is set, and the game then leaves the loading screen
//   +0x70 ready flag: set by ReadyToStartLevel (vtbl[12], which also shows CONTINUE in the Flash UI)
// Tick (vtbl[5], exe+0x90e3d0, thiscall, 2 dword args) is hooked only to learn `this`. After the
// original Tick, when the screen is ready and auto-continue is wanted, we set the same +0x6c flag the
// key handler sets. No key press is faked.
#include "loadscreen.h"

#include <windows.h>
#include <MinHook.h>

#include <cstdint>

#include "config.h"
#include "log.h"
#include "sigscan.h"

namespace coop {
namespace {
// Tick body: "cmp [esi+70h],0 / je +7 / mov [esi+6Ch],1"; Tick starts 0x156 bytes before it.
constexpr char kSigTickContinue[] = "83 7E 70 00 74 07 C7 46 6C 01 00 00 00";
constexpr int kTickToSig = 0x156;
constexpr uint32_t kOffContinue = 0x6c, kOffReady = 0x70;

using Tick_t = void(__thiscall*)(void* self, uint32_t a, uint32_t b);
Tick_t g_origTick = nullptr;
volatile LONG g_armedOnce = 0;  // co-op: continue the next load even when AutoContinue is off
void* g_lastScreen = nullptr;
DWORD g_readySinceMs = 0;
DWORD g_loadStartMs = 0;

bool Wanted() { return Cfg().autoContinue || g_armedOnce; }

void __fastcall HookTick(void* self, void* /*edx*/, uint32_t a, uint32_t b) {
    if (self != g_lastScreen) {
        g_lastScreen = self;
        g_readySinceMs = 0;
        g_loadStartMs = GetTickCount();
    }
    g_origTick(self, a, b);
    auto* p = static_cast<uint8_t*>(self);
    volatile uint32_t& ready = *reinterpret_cast<uint32_t*>(p + kOffReady);
    volatile uint32_t& cont = *reinterpret_cast<uint32_t*>(p + kOffContinue);
    if (!ready || cont) return;
    const DWORD now = GetTickCount();
    if (!g_readySinceMs) {
        g_readySinceMs = now;
        Log("load: press-to-continue screen up after %.1f s (auto-continue %s)", (now - g_loadStartMs) / 1000.0,
            Wanted() ? "on" : "off");
    }
    if (!Wanted() || now - g_readySinceMs < 300) return;  // let the UI show CONTINUE first
    cont = 1;
    const bool armed = InterlockedExchange(&g_armedOnce, 0) != 0;
    Log("load: continued past the press-to-continue screen after %.1f s%s", (now - g_readySinceMs) / 1000.0,
        armed && !Cfg().autoContinue ? " (co-op load)" : "");
}
}  // namespace

void InstallLoadScreenHook() {
    int count = 0;
    const uintptr_t sig = FindPattern(kSigTickContinue, &count);
    if (!sig || count != 1) {
        Log("load: loading-screen Tick signature found %d times; auto-continue off", count);
        return;
    }
    const uintptr_t tick = sig - kTickToSig;
    const auto* b = reinterpret_cast<const uint8_t*>(tick);
    if (b[0] != 0x55 || b[1] != 0x8B || b[2] != 0xEC) {
        Log("load: no prologue at loading-screen Tick %p; auto-continue off", reinterpret_cast<void*>(tick));
        return;
    }
    const MH_STATUS st = MH_Initialize();
    const bool ok = (st == MH_OK || st == MH_ERROR_ALREADY_INITIALIZED) &&
                    MH_CreateHook(reinterpret_cast<void*>(tick), reinterpret_cast<void*>(&HookTick),
                                  reinterpret_cast<void**>(&g_origTick)) == MH_OK &&
                    MH_EnableHook(reinterpret_cast<void*>(tick)) == MH_OK;
    Log("load: loading-screen Tick hook at exe+%#x %s (AutoContinue=%d)",
        static_cast<unsigned>(tick - reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr))), ok ? "installed" : "FAILED",
        Cfg().autoContinue ? 1 : 0);
}

void ArmAutoContinueOnce() { InterlockedExchange(&g_armedOnce, 1); }
}  // namespace coop
