// Achievement / stat guard (2026-12-24, rule from the coordinator after a BS1 cheat fallback awarded a real Steam
// achievement): while this copy is a test copy, or after any cheat or autopilot ran in it, nothing reaches Steam's
// achievements or stats.
//
// How: the exe asks steam_api for its interfaces through its own import SteamInternal_FindOrCreateUserInterface. That
// import (in the exe's IAT, in memory) is redirected; for STEAMUSERSTATS_INTERFACE_VERSION* the game gets a wrapper
// object. Every wrapper vtable slot is a small thunk that loads the real object into ECX and jumps to the real method,
// except the write slots, which return "true" and log while blocked. steam_api.dll is not touched.
// Also, while blocked, every ActionAwardAchievement in the level gets bIsEnabled = 0 (the level-script path).
#include "achievements.h"

#include <windows.h>

#include <cstdint>
#include <cstring>
#include <string>

#include "autopilot.h"
#include "config.h"
#include "engine.h"
#include "iat_hook.h"
#include "log.h"

namespace coop {
namespace {
volatile bool g_cheated = false;  // sticky: a cheat, a debug command or the autopilot ran in this process
bool g_cfgTesting = false;
std::string g_cfgWhy;

bool Blocked(const char** why) {
    if (g_cfgTesting) return *why = g_cfgWhy.c_str(), true;
    if (AutopilotOn()) g_cheated = true;
    if (g_cheated) return *why = "a cheat / debug command / autopilot ran in this copy", true;
    return false;
}

// ISteamUserStats (v011) write slots. MSVC puts the two SetStat overloads in slots 3-4 (both blocked, so their order
// does not matter). Each stub is __fastcall with an unused EDX: the same stack layout and callee cleanup as the
// thiscall method.
void* g_real = nullptr;        // the real ISteamUserStats
void** g_realVtbl = nullptr;
using SetStatI_t = bool(__fastcall*)(void*, void*, const char*, int32_t);
using SetStatF_t = bool(__fastcall*)(void*, void*, const char*, float);
using UpdAvg_t = bool(__fastcall*)(void*, void*, const char*, float, double);
using Ach_t = bool(__fastcall*)(void*, void*, const char*);
using Store_t = bool(__fastcall*)(void*, void*);
using Indicate_t = bool(__fastcall*)(void*, void*, const char*, uint32_t, uint32_t);

void Note(const char* what, const char* name) {
    const char* why = "";
    Blocked(&why);
    static int n = 0;
    if (n++ < 200) Log("achievements: BLOCKED %s(%s) (%s)", what, name ? name : "", why);
}
bool __fastcall SetStat3(void* self, void* edx, const char* n, int32_t v) {
    const char* why;
    if (Blocked(&why)) return Note("SetStat", n), true;
    return reinterpret_cast<SetStatI_t>(g_realVtbl[3])(g_real, edx, n, v);
}
bool __fastcall SetStat4(void* self, void* edx, const char* n, float v) {
    const char* why;
    if (Blocked(&why)) return Note("SetStat", n), true;
    return reinterpret_cast<SetStatF_t>(g_realVtbl[4])(g_real, edx, n, v);
}
bool __fastcall UpdateAvgRateStat5(void* self, void* edx, const char* n, float c, double s) {
    const char* why;
    if (Blocked(&why)) return Note("UpdateAvgRateStat", n), true;
    return reinterpret_cast<UpdAvg_t>(g_realVtbl[5])(g_real, edx, n, c, s);
}
bool __fastcall SetAchievement7(void* self, void* edx, const char* n) {
    const char* why;
    if (Blocked(&why)) return Note("SetAchievement", n), true;
    Log("achievements: SetAchievement(%s) passed to Steam", n ? n : "");
    return reinterpret_cast<Ach_t>(g_realVtbl[7])(g_real, edx, n);
}
bool __fastcall ClearAchievement8(void* self, void* edx, const char* n) {
    const char* why;
    if (Blocked(&why)) return Note("ClearAchievement", n), true;
    return reinterpret_cast<Ach_t>(g_realVtbl[8])(g_real, edx, n);
}
bool __fastcall StoreStats10(void* self, void* edx) {
    const char* why;
    if (Blocked(&why)) return Note("StoreStats", nullptr), true;
    return reinterpret_cast<Store_t>(g_realVtbl[10])(g_real, edx);
}
bool __fastcall Indicate13(void* self, void* edx, const char* n, uint32_t c, uint32_t m) {
    const char* why;
    if (Blocked(&why)) return Note("IndicateAchievementProgress", n), true;
    return reinterpret_cast<Indicate_t>(g_realVtbl[13])(g_real, edx, n, c, m);
}

constexpr int kSlots = 64;  // ISteamUserStats v011 has fewer; spare thunks forward too
struct Wrapper {
    void** vtbl;
};
Wrapper g_wrapper{};
void* g_wrapVtbl[kSlots] = {};

void* MakeWrapper(void* real) {
    if (g_real == real && g_wrapper.vtbl) return &g_wrapper;
    g_real = real;
    g_realVtbl = *reinterpret_cast<void***>(real);
    // Forwarding thunks: mov ecx, <real>; jmp dword ptr [<&realVtbl[i]>] (11 bytes each).
    auto* code = static_cast<uint8_t*>(VirtualAlloc(nullptr, kSlots * 16, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!code) return real;
    for (int i = 0; i < kSlots; ++i) {
        uint8_t* t = code + i * 16;
        t[0] = 0xB9;
        const uint32_t self = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(real));
        memcpy(t + 1, &self, 4);
        t[5] = 0xFF;
        t[6] = 0x25;
        const uint32_t slot = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(&g_realVtbl[i]));
        memcpy(t + 7, &slot, 4);
        g_wrapVtbl[i] = t;
    }
    DWORD old = 0;
    VirtualProtect(code, kSlots * 16, PAGE_EXECUTE_READ, &old);
    g_wrapVtbl[3] = reinterpret_cast<void*>(&SetStat3);
    g_wrapVtbl[4] = reinterpret_cast<void*>(&SetStat4);
    g_wrapVtbl[5] = reinterpret_cast<void*>(&UpdateAvgRateStat5);
    g_wrapVtbl[7] = reinterpret_cast<void*>(&SetAchievement7);
    g_wrapVtbl[8] = reinterpret_cast<void*>(&ClearAchievement8);
    g_wrapVtbl[10] = reinterpret_cast<void*>(&StoreStats10);
    g_wrapVtbl[13] = reinterpret_cast<void*>(&Indicate13);
    g_wrapper.vtbl = g_wrapVtbl;
    Log("achievements: ISteamUserStats wrapped (write slots 3 4 5 7 8 10 13 guarded)");
    return &g_wrapper;
}

using FindOrCreate_t = void*(__cdecl*)(int32_t hUser, const char* version);
FindOrCreate_t g_origFind = nullptr;
void* __cdecl HookFindOrCreate(int32_t hUser, const char* version) {
    void* r = g_origFind ? g_origFind(hUser, version) : nullptr;
    static int said = 0;
    if (said++ < 16) Log("achievements: game asked for %s -> %s", version ? version : "?", r ? "ok" : "null");
    if (r && version && strncmp(version, "STEAMUSERSTATS_INTERFACE_VERSION", 32) == 0) {
        if (strcmp(version, "STEAMUSERSTATS_INTERFACE_VERSION011") != 0) {
            Log("achievements: unexpected %s: not wrapped, every stat call is blocked by returning no interface", version);
            return nullptr;
        }
        return MakeWrapper(r);
    }
    return r;
}
}  // namespace

// The exe's import slot for dll!func as it is now (after HookIat), or null.
static void* ReadImportSlot(HMODULE m, const char* dll, const char* func) {
    auto* base = reinterpret_cast<uint8_t*>(m);
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return nullptr;
    for (auto* d = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); d->Name; ++d) {
        if (_stricmp(reinterpret_cast<char*>(base + d->Name), dll) != 0) continue;
        auto* names = reinterpret_cast<IMAGE_THUNK_DATA*>(base + (d->OriginalFirstThunk ? d->OriginalFirstThunk : d->FirstThunk));
        auto* slots = reinterpret_cast<IMAGE_THUNK_DATA*>(base + d->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++slots) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            auto* ibn = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData);
            if (strcmp(reinterpret_cast<char*>(ibn->Name), func) == 0) return reinterpret_cast<void*>(slots->u1.Function);
        }
    }
    return nullptr;
}

// !achtest: the game's own path to the stats interface, then one achievement write with a name that does not exist
// (Steam rejects unknown names, so nothing could change even if the guard failed). Only run while blocked.
void AchievementSelfTest() {
    const char* why = "";
    if (!Blocked(&why)) return Log("achievements: self-test refused: not blocked in this copy");
    void* slot = ReadImportSlot(GetModuleHandleW(nullptr), "steam_api.dll", "SteamInternal_FindOrCreateUserInterface");
    Log("achievements: self-test: exe import slot -> %s", slot == reinterpret_cast<void*>(&HookFindOrCreate) ? "the guard" : "NOT the guard");
    HMODULE sa = GetModuleHandleW(L"steam_api.dll");
    using GetUser_t = int32_t(__cdecl*)();
    auto getUser = sa ? reinterpret_cast<GetUser_t>(GetProcAddress(sa, "SteamAPI_GetHSteamUser")) : nullptr;
    if (!slot || !getUser) return Log("achievements: self-test: no import slot or no SteamAPI_GetHSteamUser");
    void* stats = reinterpret_cast<FindOrCreate_t>(slot)(getUser(), "STEAMUSERSTATS_INTERFACE_VERSION011");
    Log("achievements: self-test: stats interface %s", stats == &g_wrapper ? "is the wrapper" : stats ? "is NOT the wrapper" : "null");
    if (stats != &g_wrapper) return;
    auto set = reinterpret_cast<bool(__thiscall*)(void*, const char*)>((*reinterpret_cast<void***>(stats))[7]);
    const bool r = set(stats, "COOP_GUARD_SELFTEST_NOT_A_REAL_ACHIEVEMENT");
    Log("achievements: self-test: SetAchievement through the game's interface -> %d (a BLOCKED line above = guarded)", r);
}

void MarkCheated(const char* what) {
    if (!g_cheated) Log("achievements: blocked for the rest of this process (%s)", what ? what : "cheat");
    g_cheated = true;
}

bool AchievementsBlocked() {
    const char* why;
    return Blocked(&why);
}

void InstallAchievementGuard() {
    const Config& c = Cfg();
    if (GetPrivateProfileIntW(L"Testing", L"BlockAchievements", 0, ConfigPath().c_str()) != 0) g_cfgWhy = "[Testing] BlockAchievements=1";
    else if (c.allowMultipleInstances) g_cfgWhy = "[Testing] AllowMultipleInstances=1";
    else if (c.backgroundInput) g_cfgWhy = "[Testing] BackgroundInput=1";
    else if (wcsstr(GetCommandLineW(), L"-coopap")) g_cfgWhy = "-coopap";
    g_cfgTesting = !g_cfgWhy.empty();
    HMODULE exe = GetModuleHandleW(nullptr);
    g_origFind = reinterpret_cast<FindOrCreate_t>(
        HookIat(exe, "steam_api.dll", "SteamInternal_FindOrCreateUserInterface", reinterpret_cast<void*>(&HookFindOrCreate)));
    Log("achievements: guard %s; stats %s", g_origFind ? "installed (exe import redirected)" : "NOT installed (import not found)",
        g_cfgTesting ? ("blocked: " + g_cfgWhy).c_str() : "allowed until a cheat or the autopilot runs");
}

// Level scripts: ActionAwardAchievement objects get bIsEnabled = 0 while blocked (checked every 5 s, per level).
void AchievementGuardTick() {
    static float acc = 0.f;
    static DWORD last = 0;
    const DWORD now = GetTickCount();
    if (now - last < 5000) return;
    last = now;
    if (!AchievementsBlocked()) return;
    static std::string doneKey;
    const std::string map = CurrentMapName(), key = LevelKey();
    if (key.empty() || key == doneKey) return;
    int n = 0, total = 0;
    for (void* a : FindObjectsOfClass("ActionAwardAchievement", "", 500)) {
        ++total;
        if (SetBoolProp(a, "bIsEnabled", false)) ++n;
    }
    if (total == 0) return;  // not loaded yet: try again in 5 s
    doneKey = key;
    Log("achievements: %d of %d ActionAwardAchievement disabled on %s", n, total, map.c_str());
    (void)acc;
}
}  // namespace coop
