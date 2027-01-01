// See scripthook.h. Slot 6 is read from the local pawn and controller at runtime and hooked only when
// both hold the same function (BS1: exe+0x55D7C0; BS2's address is logged).
#include "scripthook.h"

#include <windows.h>
#include <MinHook.h>

#include <vector>

#include "engine.h"
#include "log.h"

namespace coop {
namespace {
constexpr int kSlotProcessRemoteFunction = 6;
using PRF_t = int(__thiscall*)(void* self, void* func, void* parms, void* stack);
PRF_t g_orig = nullptr;
struct Entry {
    void* func;
    ScriptHookFn fn;
    bool always = false;  // called inside ScopedNoScriptHooks too
};
std::vector<Entry> g_entries;
int g_suppress = 0;
int g_cbDepth = 0;  // inside a callback (ScriptHookCallbackDepth)
DWORD g_gameThread = 0;
uint32_t g_seen = 0;

int __fastcall Hook(void* self, void* /*edx*/, void* func, void* parms, void* stack) {
    ++g_seen;
    if (func && !g_entries.empty() && GetCurrentThreadId() == g_gameThread) {
        bool block = false;
        for (size_t i = 0; i < g_entries.size(); ++i) {
            if (g_entries[i].func != func || (g_suppress != 0 && !g_entries[i].always)) continue;
            const int depth = g_suppress, cbDepth = g_cbDepth;
            __try {
                ++g_cbDepth;
                block |= g_entries[i].fn(self, func, parms);
                g_cbDepth = cbDepth;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                g_cbDepth = cbDepth;
                g_suppress = depth;  // a ScopedNoScriptHooks the fault skipped must not leave the hooks off
                static DWORD lastLog = 0;
                static unsigned faults = 0;
                ++faults;
                const DWORD now = GetTickCount();
                if (!lastLog || now - lastLog >= 5000) lastLog = now, Log("scripthook: exception in callback for %p (%u so far)", func, faults);
            }
        }
        if (block) return 1;
    }
    return g_orig(self, func, parms, stack);
}
}  // namespace

ScopedNoScriptHooks::ScopedNoScriptHooks() { ++g_suppress; }
ScopedNoScriptHooks::~ScopedNoScriptHooks() { --g_suppress; }
int ScriptHookSuppressDepth() { return g_suppress; }
int ScriptHookCallbackDepth() { return g_cbDepth; }
void RestoreScriptHookSuppress(int depth) { g_suppress = depth; }

void HookScriptFunction(void* ufunction, ScriptHookFn fn) {
    if (!ufunction || !fn) return;
    for (auto& e : g_entries)
        if (e.func == ufunction && e.fn == fn) return;
    g_entries.push_back({ufunction, fn, false});
}
void HookScriptFunctionAlways(void* ufunction, ScriptHookFn fn) {
    if (!ufunction || !fn) return;
    for (auto& e : g_entries)
        if (e.func == ufunction && e.fn == fn) {
            e.always = true;
            return;
        }
    g_entries.push_back({ufunction, fn, true});
}

bool EnsureScriptHook() {
    if (g_orig) {
        static DWORD reported = 0;
        if (!reported && g_seen) {
            reported = 1;
            Log("scripthook: ProcessRemoteFunction is being called (%u calls so far)", g_seen);
        }
        return true;
    }
    static bool failed = false;
    if (failed) return false;
    LocalPlayer p = ReadLocalPlayer();
    if (!p.controller || !p.pawn) return false;
    g_gameThread = GetCurrentThreadId();
    void* slotPawn = (*reinterpret_cast<void***>(p.pawn))[kSlotProcessRemoteFunction];
    void* slotPc = (*reinterpret_cast<void***>(p.controller))[kSlotProcessRemoteFunction];
    failed = true;
    if (slotPawn != slotPc) {
        Log("scripthook: not hooking (pawn slot6=exe+%#x, pc slot6=exe+%#x differ)",
            static_cast<unsigned>(reinterpret_cast<uintptr_t>(slotPawn) - ExeBase()),
            static_cast<unsigned>(reinterpret_cast<uintptr_t>(slotPc) - ExeBase()));
        return false;
    }
    MH_STATUS st = MH_Initialize();
    if ((st == MH_OK || st == MH_ERROR_ALREADY_INITIALIZED) &&
        MH_CreateHook(slotPawn, reinterpret_cast<void*>(&Hook), reinterpret_cast<void**>(&g_orig)) == MH_OK &&
        MH_EnableHook(slotPawn) == MH_OK) {
        Log("scripthook: installed on ProcessRemoteFunction exe+%#x",
            static_cast<unsigned>(reinterpret_cast<uintptr_t>(slotPawn) - ExeBase()));
        failed = false;
        return true;
    }
    g_orig = nullptr;
    Log("scripthook: could not install");
    return false;
}
}  // namespace coop
