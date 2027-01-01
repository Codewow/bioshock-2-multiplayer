#include <intrin.h>
// Engine access layer for Bioshock2HD.exe (ChangeNumber 29853).
// Signatures and offsets: re/engine_core.md + re/engine/signatures.json (verify_signatures.py).
// Design: a few signatures for the globals and the tick hook, everything else through reflection
// (properties and functions looked up by name on the live class chain). Hard-coded field offsets
// are only used where the identify step has checked them against reflection.
#include "engine.h"
#include "wire_policy.h"
#include "perf.h"
#include "achievements.h"
#include "puppets.h"

#include <windows.h>
#include <tlhelp32.h>
#include <MinHook.h>
#include <algorithm>
#include <set>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "scripthook.h"
#include "log.h"
#include "sigscan.h"

namespace coop {
void StartHangWatch();  // hang watchdog (end of file)
std::string ObjectPathOf(const void* o);
namespace {
// --- Signatures (re/engine/signatures.json) ---------------------------------------------------
constexpr char kSigGEngine[] = "89 35 ?? ?? ?? ?? 8B 16 FF 75 08 8B CE";                    // abs32 @ +2
constexpr char kSigGNames[] = "A1 ?? ?? ?? ?? 8B 76 04 8B 3C 90 A1 ?? ?? ?? ??";              // abs32 @ +1
constexpr char kSigGObjects[] = "A1 ?? ?? ?? ?? FF 75 FC 8B 0C B0 8B 01";                     // abs32 @ +1
constexpr char kSigGameEngineTick[] =
    "55 8B EC 64 A1 00 00 00 00 6A FF 68 ?? ?? ?? ?? 50 64 89 25 00 00 00 00 81 EC 24 01 00 00 A1 ?? ?? ?? ??";
constexpr char kSigProcessEvent[] =
    "55 8B EC 64 A1 00 00 00 00 6A FF 68 ?? ?? ?? ?? 50 64 89 25 00 00 00 00 83 EC 24 83 3D ?? ?? ?? ?? 00";
constexpr char kSigFNameLocked[] =
    "55 8B EC 6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 51 A1 ?? ?? ?? ?? 56 57 8B F9 89 45 "
    "F0 8D 70 04 56 FF 15 ?? ?? ?? ?? C7 45 FC 00 00 00 00 83 3D ?? ?? ?? ?? 00";
constexpr char kSigStaticFindObject[] = "55 8B EC 81 EC 0C 08 00 00 53 33 C0";

// --- Offsets (BS2; BS1 values in brackets where they differ) ------------------------------------
constexpr int kTickVtblSlot = 61;          // UGameEngine::Tick [58]
constexpr int kProcessEventSlot = 3;       // UObject::ProcessEvent
constexpr uintptr_t kObjOuter = 0x1C;
constexpr uintptr_t kObjFlagsHi = 0x24;
constexpr uintptr_t kObjName = 0x28;
constexpr uintptr_t kObjClass = 0x30;
constexpr uintptr_t kStructSuper = 0x40;
constexpr uintptr_t kFieldNext = 0x44;
uintptr_t g_kStructChildren = 0x5C;        // checked at runtime (identify)
constexpr uintptr_t kPropOffset = 0x74;
constexpr uintptr_t kFuncFlags = 0xA0;     // [0xB0]
constexpr uintptr_t kFuncParmsSize = 0xAA; // [0xBA]
constexpr uintptr_t kPlayerExec = 0x44;    // FExec subobject of UPlayer; Exec = vtable slot 1

using Tick_t = void(__thiscall*)(void* self, float dt);
using Exec_t = int(__thiscall*)(void* exec, const wchar_t* cmd, void* outputDevice);
using ProcessEvent_t = void(__thiscall*)(void* obj, void* func, void* parms, void* result);
// --- ProcessEvent hook: trace (!trace <s>) and script-event callbacks ------------------------------
ProcessEvent_t g_origPE = nullptr;
volatile DWORD g_traceUntil = 0;
std::set<void*> g_traceSeen;
using EventCb = void (*)(void* obj, void* parms);
struct EventHook {
    std::string path;
    EventCb cb;
    bool before;
};
std::vector<EventHook> g_eventHooks;
std::map<void*, std::vector<int>> g_eventFuncs;  // function object -> indexes in g_eventHooks (empty: none)
thread_local int g_peDepth = 0;
volatile DWORD g_gameThreadId = 0;  // set by the engine Tick hook
const std::vector<int>& HooksFor(void* func) {
    auto it = g_eventFuncs.find(func);
    if (it != g_eventFuncs.end()) return it->second;
    std::vector<int> v;
    const std::string path = ObjectPathOf(func);
    for (size_t i = 0; i < g_eventHooks.size(); ++i)
        if (_stricmp(path.c_str(), g_eventHooks[i].path.c_str()) == 0) v.push_back(static_cast<int>(i));
    if (!v.empty()) Log("event hook: %s matched (thread %lu)", path.c_str(), GetCurrentThreadId());
    return g_eventFuncs.emplace(func, std::move(v)).first->second;
}
// ---- hang breadcrumbs (2026-12-24, Gallery host hang at exe+0x350c56 under ProcessEvent, no mod frame) ---------------
// The game thread's ProcessEvent nesting (object, function) and the last function the mod called; read by the hang
// watchdog thread while the game thread is suspended.
constexpr int kPeStackMax = 24;
void* volatile g_peStackObj[kPeStackMax] = {};
void* volatile g_peStackFunc[kPeStackMax] = {};
volatile int g_peTop = 0;
void* volatile g_lastCallObj = nullptr;
void* volatile g_lastCallFunc = nullptr;
volatile LONG g_frameCount = 0;
void OrigPETracked(void* obj, void* func, void* parms, void* result) {
    const bool game = GetCurrentThreadId() == g_gameThreadId;
    int at = -1;
    if (game) {
        at = g_peTop;
        if (at < kPeStackMax) g_peStackObj[at] = obj, g_peStackFunc[at] = func;
        g_peTop = at + 1;
    }
    g_origPE(obj, func, parms, result);
    if (game) g_peTop = at;  // not "--": an exception unwinding past here would leave it high
}
// Event watch (2026-12-27): the last events run on a few watched objects (player bodies), with the two outer
// ProcessEvent frames, so a body the game destroys says who did it (Education/Gulag: bodies freed 60 ms after spawn).
constexpr int kWatchSlots = 8, kWatchRing = 24;
struct WatchRec { DWORD ms; void* func; void* outFunc1; void* outObj1; void* outFunc2; const char* section; };
void* volatile g_watchObj[kWatchSlots] = {};
WatchRec g_watchRing[kWatchSlots][kWatchRing] = {};
int g_watchPos[kWatchSlots] = {};
volatile int g_watchCount = 0;
inline void WatchNote(void* obj, void* func) {
    for (int i = 0; i < kWatchSlots; ++i) {
        if (g_watchObj[i] != obj) continue;
        int& pos = g_watchPos[i];
        WatchRec& last = g_watchRing[i][(pos + kWatchRing - 1) % kWatchRing];
        if (last.func == func && pos > 0) { last.ms = GetTickCount(); return; }  // repeats (Tick-like) kept once
        // two events taking turns every frame (a corpse's ZoneChange / ModifyVelocity, RedLight 12-26) are kept once too,
        // so the ring still holds what came before them
        WatchRec& prev = g_watchRing[i][(pos + kWatchRing - 2) % kWatchRing];
        if (pos > 1 && prev.func == func) { prev.ms = GetTickCount(); return; }
        const int top = g_peTop;
        WatchRec& r = g_watchRing[i][pos % kWatchRing];
        r.ms = GetTickCount();
        r.func = func;
        r.outFunc1 = top >= 1 && top <= kPeStackMax ? g_peStackFunc[top - 1] : nullptr;
        r.outObj1 = top >= 1 && top <= kPeStackMax ? g_peStackObj[top - 1] : nullptr;
        r.outFunc2 = top >= 2 && top <= kPeStackMax ? g_peStackFunc[top - 2] : nullptr;
        r.section = g_modSection;  // set: the mod's own code was running (which part)
        ++pos;
        return;
    }
}
// Objects that never run FellOutOfWorld (player bodies): the event is dropped. Education 17:33 and Gulag: a body that
// entered a zone whose KillZ is above it (ZoneChange, then FellOutOfWorld -> Destroyed in the same tick) was destroyed by
// the game, and every respawn there went the same way at once (respawned and freed every 5 s while the player stood
// there). The player it stands for is really there and the game spares the player's own pawn.
constexpr int kNoFallSlots = 8;
void* volatile g_noFallObj[kNoFallSlots] = {};
volatile int g_noFallCount = 0;
bool (*volatile g_noFallFilter)(void* obj) = nullptr;
bool IsFellOutOfWorldFn(void* func) {
    // Asked for every ProcessEvent once a filter is set: a direct-mapped cache in front of the map (game thread only).
    struct Seen { void* func; bool is; };
    static Seen fast[512] = {};
    Seen& f = fast[(reinterpret_cast<uintptr_t>(func) >> 4) & 511];
    if (f.func == func) return f.is;
    static std::map<void*, bool> known;  // function objects live as long as their class (script classes: the game's)
    auto it = known.find(func);
    const bool is = it != known.end() ? it->second : ObjectName(func) == "FellOutOfWorld";
    if (it == known.end()) known.emplace(func, is);
    f = Seen{func, is};
    return is;
}
void __fastcall HookPE(void* obj, void* /*edx*/, void* func, void* parms, void* result) {
    if (g_watchCount > 0 && GetCurrentThreadId() == g_gameThreadId) WatchNote(obj, func);
    if ((g_noFallCount > 0 || g_noFallFilter) && GetCurrentThreadId() == g_gameThreadId) {
        for (int i = 0; i < kNoFallSlots; ++i)
            if (g_noFallObj[i] == obj && IsFellOutOfWorldFn(func)) {
                static DWORD said = 0;
                if (GetTickCount() - said > 5000) said = GetTickCount(), Log("puppet: FellOutOfWorld on body %s dropped (it stays)", ObjectName(obj).c_str());
                return;
            }
        if (auto keep = g_noFallFilter; keep && IsFellOutOfWorldFn(func) && keep(obj)) return;
    }
    if (g_traceUntil && GetTickCount() < g_traceUntil && g_traceSeen.insert(func).second)
        Log("trace: %s on %s", ObjectPathOf(func).c_str(), ObjectPathOf(obj).c_str());
    if (g_eventHooks.empty() || g_peDepth > 0 || GetCurrentThreadId() != g_gameThreadId) {
        OrigPETracked(obj, func, parms, result);
        return;
    }
    const std::vector<int>& hooks = HooksFor(func);
    if (hooks.empty()) {
        OrigPETracked(obj, func, parms, result);
        return;
    }
    ++g_peDepth;
    for (int i : hooks)
        if (g_eventHooks[i].before) g_eventHooks[i].cb(obj, parms);
    --g_peDepth;
    OrigPETracked(obj, func, parms, result);
    ++g_peDepth;
    for (int i : hooks)
        if (!g_eventHooks[i].before) g_eventHooks[i].cb(obj, parms);
    --g_peDepth;
}
void InstallProcessEventHook(uintptr_t pe) {
    MH_STATUS st = MH_Initialize();
    if (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED) return;
    const bool ok = MH_CreateHook(reinterpret_cast<void*>(pe), reinterpret_cast<void*>(&HookPE),
                                  reinterpret_cast<void**>(&g_origPE)) == MH_OK &&
                    MH_EnableHook(reinterpret_cast<void*>(pe)) == MH_OK;
    Log("identify: ProcessEvent hook %s", ok ? "installed" : "FAILED");
}
struct FNameRaw { int32_t Index, Number; };
using FNameLocked_t = void*(__thiscall*)(FNameRaw* self, const wchar_t* name, int findType, int split);

uintptr_t* g_pGEngine = nullptr;
uintptr_t g_gnames = 0, g_gobjects = 0;
uintptr_t g_fnameLockedFn = 0;
Tick_t g_origTick = nullptr;
bool g_ready = false;
std::vector<FrameCallback> g_callbacks;
DWORD g_cacheThread = 0;  // the game thread (first frame callback)
CommandHandler g_cmdHandler = nullptr;
CRITICAL_SECTION g_cbLock;
int g_boolMaskOff = -1;  // UBoolProperty::BitMask, found at runtime

// FOutputDevice with the engine's 5-slot vtable: [0] dtor [1] Serialize(text, EName) [2] Flush [3] TearDown [4] ?
struct LogOutputDevice {
    virtual ~LogOutputDevice() = default;
    virtual void Serialize(const wchar_t* text, int) {
        if (!text) return;
        char utf8[1024];
        if (WideCharToMultiByte(CP_UTF8, 0, text, -1, utf8, sizeof(utf8), nullptr, nullptr) > 0) Log("  console> %s", utf8);
    }
    virtual void Flush() {}
    virtual void TearDown() {}
    virtual int Unknown4(void*, void*) { return 1; }
};
LogOutputDevice g_out;

template <typename T>
bool SafeRead(uintptr_t addr, T& out) {
    __try {
        out = *reinterpret_cast<T*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
uintptr_t Ptr(uintptr_t addr) {
    uintptr_t v = 0;
    return (addr >= 0x10000 && SafeRead(addr, v)) ? v : 0;
}

std::string NameFromIndex(int32_t idx) {
    int32_t num = 0;
    if (!g_gnames || idx < 0 || !SafeRead(g_gnames + 4, num) || idx >= num) return "?";
    uintptr_t entry = Ptr(Ptr(g_gnames) + idx * 4);
    if (!entry) return "?";
    char out[128];
    int i = 0;
    for (; i < 127; ++i) {
        wchar_t c = 0;
        if (!SafeRead(entry + 0x10 + i * 2, c) || !c) break;
        out[i] = c < 128 ? static_cast<char>(c) : '?';
    }
    out[i] = 0;
    return out;
}

int NameCount() {
    int32_t num = 0;
    return g_gnames && SafeRead(g_gnames + 4, num) ? num : 0;
}

std::string NameOfAddr(uintptr_t obj) {
    int32_t idx = -1, number = 0;
    if (obj < 0x10000 || !SafeRead(obj + kObjName, idx)) return "?";
    SafeRead(obj + kObjName + 4, number);
    std::string s = NameFromIndex(idx);
    if (number > 0) s += std::to_string(number - 1);  // "%s%i" with Number-1, no separator
    return s;
}

int ObjNum() {
    int n = 0;
    return g_gobjects && SafeRead(g_gobjects + 4, n) ? n : 0;
}
uintptr_t ObjAt(int i) { return Ptr(Ptr(g_gobjects) + static_cast<uintptr_t>(i) * 4); }

// A class's own name as one number (FName index and instance number at kObjName): tells a class apart from another
// one made later at the same address.
uint64_t ClassIdent(uintptr_t cls) {
    uint64_t v = 0;
    return cls >= 0x10000 && SafeRead(cls + kObjName, v) ? v : 0;
}
bool ClassChainHasUncached(uintptr_t cls, const char* name) {
    int depth = 0;
    for (uintptr_t s = cls; s && depth < 64; s = Ptr(s + kStructSuper), ++depth)
        if (NameOfAddr(s) == name) return true;
    return false;
}
// Cached per (class, name): FindObjectsOfClass walks ~55k objects, and building every class name in every
// chain cost the autopilot host most of its frame time (2026-12-23: 1 frame/s). Game thread only.
// Wiped every 30 s (classes can go with a level).
static unsigned g_cacheGen = 0;  // bumped by ForgetEngineCaches (map change / load)
void BumpCacheGen() { ++g_cacheGen; }
unsigned CacheGenNow() { return g_cacheGen; }
bool ClassChainHas(uintptr_t cls, const char* name) {
    if (!cls || !name) return false;
    if (!g_cacheThread || GetCurrentThreadId() != g_cacheThread) return ClassChainHasUncached(cls, name);
    static std::unordered_map<std::string, std::unordered_map<uintptr_t, std::pair<bool, uint64_t>>> cache;
    static DWORD wipedAt = GetTickCount();
    static std::string lastName;
    static std::unordered_map<uintptr_t, std::pair<bool, uint64_t>>* last = nullptr;
    const DWORD now = GetTickCount();
    static unsigned gen = 0;
    // Also on every map change / load: a freed class's address can be reused by another class at once.
    if (now - wipedAt > 30000 || gen != g_cacheGen) {
        cache.clear();
        last = nullptr;
        wipedAt = now;
        gen = g_cacheGen;
    }
    if (!last || lastName != name) {
        lastName = name;
        last = &cache[lastName];
    }
    // The entry keeps the class's own name (FName index and number): a level class freed by a later garbage
    // collection can come back at the same address as another class before the next wipe, and the cached answer was
    // then the old class's (12-26/27: Gulag dyn_Low_Rent_TV*, Gallery GrenadeFuseMinClipAnim*, Abyss OilSlick02_Reactive*
    // were found as IcicleMeltable and "melted" for the others).
    const uint64_t id = ClassIdent(cls);
    auto it = last->find(cls);
    if (it != last->end() && it->second.second == id) return it->second.first;
    const bool r = ClassChainHasUncached(cls, name);
    (*last)[cls] = {r, id};
    return r;
}

// Field (property or function) by name on obj's class chain. kind: "Property" suffix or "Function".
uintptr_t FindField(uintptr_t cls, const char* name, bool function) {
    int depth = 0;
    for (uintptr_t s = cls; s && depth < 64; s = Ptr(s + kStructSuper), ++depth) {
        int guard = 0;
        for (uintptr_t f = Ptr(s + g_kStructChildren); f && guard < 4000; f = Ptr(f + kFieldNext), ++guard) {
            if (NameOfAddr(f) != name) continue;
            std::string fc = NameOfAddr(Ptr(f + kObjClass));
            if (function ? fc == "Function"
                         : (fc.size() >= 8 && fc.compare(fc.size() - 8, 8, "Property") == 0))
                return f;
        }
    }
    return 0;
}

std::string Narrow(const wchar_t* w) {
    char buf[256];
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, buf, sizeof(buf), nullptr, nullptr);
    return n > 0 ? std::string(buf) : std::string();
}

// The local UPlayer (a Viewport subclass whose Actor is set). Cached; re-found when it goes away.
uintptr_t g_viewport = 0;
uintptr_t LocalViewport() {
    if (g_viewport && ObjectInGObjects(reinterpret_cast<void*>(g_viewport))) return g_viewport;
    g_viewport = 0;
    const int n = ObjNum();
    for (int i = 0; i < n; ++i) {
        uintptr_t o = ObjAt(i);
        if (!o) continue;
        uintptr_t cls = Ptr(o + kObjClass);
        if (!cls || !ClassChainHas(cls, "Viewport")) continue;
        // Prefer a viewport whose Actor (PlayerController) is already set.
        int offActor = FindPropertyOffset(reinterpret_cast<void*>(o), "Actor");
        if (offActor < 0 || !Ptr(o + offActor)) continue;
        g_viewport = o;
        Log("engine: local viewport %s (%s) at %p", NameOfAddr(o).c_str(), NameOfAddr(cls).c_str(),
            reinterpret_cast<void*>(o));
        break;
    }
    return g_viewport;
}

// --- Per-frame work --------------------------------------------------------------------------------
void PollCommandFileAt(const std::wstring& path) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    char buf[4096] = {};
    DWORD got = 0;
    ReadFile(f, buf, sizeof(buf) - 1, &got, nullptr);
    CloseHandle(f);
    DeleteFileW(path.c_str());
    char* ctx = nullptr;
    for (char* line = strtok_s(buf, "\r\n", &ctx); line; line = strtok_s(nullptr, "\r\n", &ctx)) {
        if (!*line) continue;
        Log("cmdfile -> '%s'", line);
        MarkCheated("a command-file line");
        if (line[0] == '!') {
            if (g_cmdHandler) g_cmdHandler(line + 1);
            continue;
        }
        wchar_t wide[512];
        if (MultiByteToWideChar(CP_UTF8, 0, line, -1, wide, 512)) ExecConsole(wide);
    }
}

// Testing aid, read only on test setups ([Testing] CommandFile=1 or another test flag, config.h CommandFileAllowed);
// every use marks the run as a test run.
void PollCommandFile() {
    if (!CommandFileAllowed()) return;
    static std::wstring dir;
    if (dir.empty()) {
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        dir = exe;
        dir = dir.substr(0, dir.find_last_of(L"\\/"));
    }
    PollCommandFileAt(dir + L"\\coop_cmd_" + std::to_wstring(GetCurrentProcessId()) + L".txt");
    PollCommandFileAt(dir + L"\\coop_cmd.txt");
}

// Children offset check: the Actor class must list a "Location" property.
void CheckChildrenOffset() {
    static bool done = false;
    if (done) return;
    void* actor = FindLoadedClass("Actor");
    if (!actor) return;
    done = true;
    const uintptr_t cands[] = {0x5C, 0x58, 0x60, 0x54, 0x64};
    for (uintptr_t c : cands) {
        g_kStructChildren = c;
        uintptr_t f = FindField(reinterpret_cast<uintptr_t>(actor), "Location", false);
        if (f) {
            int off = -1;
            SafeRead(f + kPropOffset, off);
            Log("identify: UStruct::Children=%#x (Actor.Location found, offset %#x)", static_cast<unsigned>(c), off);
            return;
        }
    }
    g_kStructChildren = 0x5C;
    Log("identify: WARNING UStruct::Children not found (Actor.Location missing)");
}

// UBoolProperty::BitMask offset: the dword after Offset that is a single bit for every bool property of Actor.
void FindBoolMaskOffset() {
    if (g_boolMaskOff != -1) return;
    uintptr_t actor = reinterpret_cast<uintptr_t>(FindLoadedClass("Actor"));
    if (!actor) return;
    for (int cand = 0x78; cand <= 0xC0; cand += 4) {
        int bools = 0, good = 0;
        for (uintptr_t f = Ptr(actor + g_kStructChildren); f; f = Ptr(f + kFieldNext)) {
            if (NameOfAddr(Ptr(f + kObjClass)) != "BoolProperty") continue;
            ++bools;
            uint32_t m = 0;
            if (SafeRead(f + cand, m) && m && !(m & (m - 1))) ++good;
        }
        if (bools >= 4 && good == bools) {
            g_boolMaskOff = cand;
            Log("identify: UBoolProperty::BitMask=%#x (%d Actor bools)", cand, bools);
            return;
        }
    }
    g_boolMaskOff = -2;
    Log("identify: WARNING UBoolProperty::BitMask not found");
    int shown = 0;
    for (uintptr_t f = Ptr(actor + g_kStructChildren); f && shown < 4; f = Ptr(f + kFieldNext)) {
        if (NameOfAddr(Ptr(f + kObjClass)) != "BoolProperty") continue;
        ++shown;
        char line[300];
        int n = snprintf(line, sizeof(line), "identify: bool %s:", NameOfAddr(f).c_str());
        for (int o = 0x70; o < 0xC4 && n < 280; o += 4) {
            uint32_t v = 0;
            SafeRead(f + o, v);
            n += snprintf(line + n, sizeof(line) - n, " %02x=%x", o, v);
        }
        Log("%s", line);
    }
}

void LogIdentityOnce(const LocalPlayer& p) {
    static void* describedPawn = nullptr;
    if (!p.pawn || p.pawn == describedPawn) return;
    describedPawn = p.pawn;
    Log("identify: map=%s pc=%s pawn=%s (%s) health=%.0f", CurrentMapName().c_str(), ClassName(p.controller).c_str(),
        ClassName(p.pawn).c_str(), ObjectPath(p.pawn).c_str(), p.health);
    Log("identify: reflect Location=%#x Rotation=%#x Velocity=%#x Physics=%#x XLevel=%#x Level=%#x Health=%#x "
        "Pawn=%#x Player=%#x CheatManager=%#x",
        FindPropertyOffset(p.pawn, "Location"), FindPropertyOffset(p.pawn, "Rotation"),
        FindPropertyOffset(p.pawn, "Velocity"), FindPropertyOffset(p.pawn, "Physics"),
        FindPropertyOffset(p.pawn, "XLevel"), FindPropertyOffset(p.pawn, "Level"), FindPropertyOffset(p.pawn, "Health"),
        FindPropertyOffset(p.controller, "Pawn"), FindPropertyOffset(p.controller, "Player"),
        FindPropertyOffset(p.controller, "CheatManager"));
    void* pe = FindFunctionObject(p.controller, L"ConsoleCommand");
    Log("identify: PlayerController.ConsoleCommand=%p parms=%d  Actor.Spawn parms=%d  SetLocation parms=%d", pe,
        FunctionParmsSize(p.controller, L"ConsoleCommand"), FunctionParmsSize(p.pawn, L"Spawn"),
        FunctionParmsSize(p.pawn, L"SetLocation"));
}

void OnFrame(float dt) {
    static bool first = true;
    static float sinceCmd = 0.f, sinceLog = 0.f;
    if (first) {
        first = false;
        Log("first engine tick received; %d objects", ObjNum());
    }
    CheckChildrenOffset();
    FindBoolMaskOffset();
    sinceCmd += dt;
    if (sinceCmd >= 0.25f) {
        sinceCmd = 0.f;
        PollCommandFile();
    }
    sinceLog += dt;
    if (sinceLog >= 5.f) {
        sinceLog = 0.f;
        LocalPlayer p = ReadLocalPlayer();
        LogIdentityOnce(p);
        if (p.pawn)
            Log("player map=%s loc=(%.1f, %.1f, %.1f) yaw=%d physics=%u hp=%.0f", CurrentMapName().c_str(), p.location.X,
                p.location.Y, p.location.Z, p.rotation.Yaw, p.physics, p.health);
    }
    EnterCriticalSection(&g_cbLock);
    g_cacheThread = GetCurrentThreadId();
    auto cbs = g_callbacks;
    LeaveCriticalSection(&g_cbLock);
    for (auto cb : cbs) cb(dt);
    AchievementGuardTick();
}

void __fastcall HookTick(void* self, void*, float dt) {
    g_gameThreadId = GetCurrentThreadId();
    InterlockedIncrement(&g_frameCount);
    g_peTop = 0;
    StartHangWatch();
    __try {
        OnFrame(dt);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        static int reported = 0;
        if (reported++ < 20) Log("exception in OnFrame (code %08lx) - continuing", GetExceptionCode());
    }
    g_origTick(self, dt);
}

uintptr_t FollowThunks(uintptr_t a) {
    for (int i = 0; i < 8; ++i) {
        uint8_t op = 0;
        if (!SafeRead(a, op)) break;
        if (op == 0xE9) {
            int32_t rel = 0;
            SafeRead(a + 1, rel);
            a = a + 5 + rel;
        } else {
            break;
        }
    }
    return a;
}

bool InstallTickHook(uintptr_t engine) {
    auto vtbl = *reinterpret_cast<uintptr_t**>(engine);
    uintptr_t expected = FindPattern(kSigGameEngineTick);
    uintptr_t current = vtbl[kTickVtblSlot];
    if (!expected || FollowThunks(current) != expected) {
        Log("tick hook ABORTED: vtable slot %d = %p (-> %p), signature = %p (build mismatch?)", kTickVtblSlot,
            reinterpret_cast<void*>(current), reinterpret_cast<void*>(FollowThunks(current)),
            reinterpret_cast<void*>(expected));
        return false;
    }
    g_origTick = reinterpret_cast<Tick_t>(current);
    DWORD old;
    VirtualProtect(&vtbl[kTickVtblSlot], sizeof(uintptr_t), PAGE_READWRITE, &old);
    vtbl[kTickVtblSlot] = reinterpret_cast<uintptr_t>(&HookTick);
    VirtualProtect(&vtbl[kTickVtblSlot], sizeof(uintptr_t), old, &old);
    Log("tick hook installed (UGameEngine::Tick exe+%#x, vtable exe+%#x slot %d)",
        static_cast<unsigned>(expected - ExeBase()), static_cast<unsigned>(reinterpret_cast<uintptr_t>(vtbl) - ExeBase()),
        kTickVtblSlot);
    return true;
}

DWORD WINAPI BootstrapThread(LPVOID) {
    const uintptr_t base = ExeBase();
    auto unique = [&](const char* pat, const char* label) -> uintptr_t {
        int c = 0;
        uintptr_t a = FindPattern(pat, &c);
        Log("sig %s: %d match(es)%s", label, c, c == 1 ? "" : " -> DISABLED");
        return c == 1 ? a : 0;
    };
    uintptr_t m = unique(kSigGEngine, "GEngine");
    if (!m) return 0;
    g_pGEngine = *reinterpret_cast<uintptr_t**>(m + 2);
    if (uintptr_t a = unique(kSigGNames, "GNames")) g_gnames = *reinterpret_cast<uint32_t*>(a + 1);
    if (uintptr_t a = unique(kSigGObjects, "GObjects")) g_gobjects = *reinterpret_cast<uint32_t*>(a + 1);
    g_fnameLockedFn = unique(kSigFNameLocked, "FName::FName_Locked");
    uintptr_t pe = unique(kSigProcessEvent, "UObject::ProcessEvent");
    if (pe) InstallProcessEventHook(pe);
    uintptr_t sfo = unique(kSigStaticFindObject, "UObject::StaticFindObject");
    Log("identify: GEngine=exe+%#x GNames=exe+%#x GObjects=exe+%#x ProcessEvent=exe+%#x StaticFindObject=exe+%#x",
        static_cast<unsigned>(reinterpret_cast<uintptr_t>(g_pGEngine) - base), static_cast<unsigned>(g_gnames - base),
        static_cast<unsigned>(g_gobjects - base), static_cast<unsigned>(pe ? pe - base : 0),
        static_cast<unsigned>(sfo ? sfo - base : 0));
    if (!g_gnames || !g_gobjects) {
        Log("engine: GNames/GObjects missing; engine layer disabled");
        return 0;
    }
    for (int i = 0; i < 1200; ++i) {  // up to 2 min for the engine object
        uintptr_t eng = *g_pGEngine;
        if (eng && *reinterpret_cast<uintptr_t*>(eng)) {
            Sleep(500);  // let Init() finish
            const std::string n0 = NameFromIndex(0), cls = NameOfAddr(Ptr(eng + kObjClass));
            int names = 0;
            SafeRead(g_gnames + 4, names);
            Log("identify: GNames[0]='%s' (%d names), %d objects, GEngine class=%s", n0.c_str(), names, ObjNum(),
                cls.c_str());
            // UObject vtable slot 3 must be ProcessEvent.
            uintptr_t slot3 = FollowThunks((*reinterpret_cast<uintptr_t**>(eng))[kProcessEventSlot]);
            Log("identify: GEngine vtable slot 3 -> exe+%#x (%s)", static_cast<unsigned>(slot3 - base),
                slot3 == pe ? "ProcessEvent OK" : "MISMATCH");
            if (InstallTickHook(eng)) g_ready = true;
            return 0;
        }
        Sleep(100);
    }
    Log("GEngine never appeared; tick hook not installed");
    return 0;
}

// ProcessEvent exception filter: log where it faulted.
int CallFilter(EXCEPTION_POINTERS* ep, void** at) {
    *at = ep->ExceptionRecord->ExceptionAddress;
    return EXCEPTION_EXECUTE_HANDLER;
}
}  // namespace

uintptr_t ExeBase() { return reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)); }
bool EngineReady() { return g_ready; }

void StartEngineBootstrap() {
    InitializeCriticalSection(&g_cbLock);
    if (HANDLE t = CreateThread(nullptr, 0, BootstrapThread, nullptr, 0, nullptr)) CloseHandle(t);
}

void AddFrameCallback(FrameCallback cb) {
    EnterCriticalSection(&g_cbLock);
    g_callbacks.push_back(cb);
    LeaveCriticalSection(&g_cbLock);
}
void SetCommandHandler(CommandHandler h) { g_cmdHandler = h; }

std::string ObjectName(const void* obj) { return obj ? NameOfAddr(reinterpret_cast<uintptr_t>(obj)) : "null"; }
std::string ClassName(const void* obj) {
    return obj ? NameOfAddr(Ptr(reinterpret_cast<uintptr_t>(obj) + kObjClass)) : "null";
}
std::string ObjectPath(const void* obj) {
    std::vector<std::string> parts;
    uintptr_t o = reinterpret_cast<uintptr_t>(obj);
    for (int i = 0; o && i < 16; ++i, o = Ptr(o + kObjOuter)) parts.push_back(NameOfAddr(o));
    std::string s;
    for (auto it = parts.rbegin(); it != parts.rend(); ++it) s += (s.empty() ? "" : ".") + *it;
    return s;
}
bool IsA(const void* obj, const char* className) {
    return obj && ClassChainHas(Ptr(reinterpret_cast<uintptr_t>(obj) + kObjClass), className);
}
bool ClassIsChildOf(const void* cls, const char* className) {
    return cls && ObjectInGObjects(cls) && ClassChainHas(reinterpret_cast<uintptr_t>(cls), className);
}
int ObjectCount() { return ObjNum(); }

namespace {
std::string PropertyAtOffset(uintptr_t obj, int rel);
}
static bool FitsObject(uintptr_t o, int off, int bytes);
// Removes references to actors the mod destroyed natively (DestroyActor skips script cleanup): the
// ObjectProperty fields and TArray<Object> elements of every object in the map that still point at
// them. 2026-12-23: a puppet body's destroyed AI controller stayed in a CommanderGoal's "resource"; the
// object was freed by GC and the next host save serialized the dangling pointer (crash).
namespace {
struct RefFields {
    std::vector<int> single, arrays;
    uintptr_t children = 0;  // the class's first field when cached
    std::string name;        // the class's name when cached
};
// Cached by class address, checked against the class's name and first field: a map's own classes are freed on
// "open" and a new class can come back at the same address (2026-12-24 11:08: offsets cached for another class
// cleared TV_WallMounted.FriendlyName (StrProperty), UnderwaterTimer (Float) and DamagedReactions (Array) as
// "freed object references" on every open: story data wiped, and the save scan wrote into non-object fields).
std::map<uintptr_t, RefFields> g_refFields;
const RefFields& FieldsOf(uintptr_t cls) {
    const uintptr_t firstChild = Ptr(cls + g_kStructChildren);
    const std::string clsName = NameOfAddr(cls);
    auto it = g_refFields.find(cls);
    if (it != g_refFields.end()) {
        if (it->second.children == firstChild && it->second.name == clsName) return it->second;
        g_refFields.erase(it);
    }
    RefFields rf;
    rf.children = firstChild;
    rf.name = clsName;
    int depth = 0;
    for (uintptr_t s = cls; s && depth < 64; s = Ptr(s + kStructSuper), ++depth)
        for (uintptr_t f = Ptr(s + g_kStructChildren); f; f = Ptr(f + kFieldNext)) {
            const std::string fc = NameOfAddr(Ptr(f + kObjClass));
            int off = -1;
            SafeRead(f + kPropOffset, off);
            if (off < 0x28 || off > 0x8000) continue;
            if (fc == "ObjectProperty") {
                rf.single.push_back(off);
            } else if (fc == "ArrayProperty") {
                // Inner property: an object whose Outer is this ArrayProperty (it is created inside it).
                // Only arrays whose Inner is an ObjectProperty hold object pointers.
                for (uintptr_t a = f + kPropOffset + 4; a < f + kPropOffset + 0x30; a += 4) {
                    const uintptr_t inner = Ptr(a);
                    if (!inner || !ObjectInGObjects(reinterpret_cast<void*>(inner)) || Ptr(inner + kObjOuter) != f) continue;
                    if (NameOfAddr(Ptr(inner + kObjClass)) == "ObjectProperty") rf.arrays.push_back(off);
                    break;
                }
            }
        }
    return g_refFields[cls] = rf;
}
}  // namespace
int ScrubObjectRefs(const void* dead, bool (*only)(void* obj, const void* dead)) {
    if (!dead) return 0;
    const uintptr_t d = reinterpret_cast<uintptr_t>(dead);
    const uintptr_t pkg = [&] {
        uintptr_t o = d;
        for (int i = 0; i < 16; ++i) {
            const uintptr_t up = Ptr(o + kObjOuter);
            if (!up) return o;
            o = up;
        }
        return o;
    }();
    int fixed = 0;
    const int n = ObjNum();
    for (int i = 0; i < n; ++i) {
        const uintptr_t o = ObjAt(i);
        if (!o || o == d) continue;
        uintptr_t top = o;
        for (int k = 0; k < 16; ++k) {
            const uintptr_t up = Ptr(top + kObjOuter);
            if (!up) break;
            top = up;
        }
        if (top != pkg) continue;
        if (only && !only(reinterpret_cast<void*>(o), dead)) continue;
        const RefFields& rf = FieldsOf(Ptr(o + kObjClass));
        for (int off : rf.single) {
            uintptr_t v = 0;
            if (FitsObject(o, off, 4) && SafeRead(o + off, v) && v == d) {
                Log("scrub: %s.%#x pointed at destroyed %p; cleared", ObjectPath(reinterpret_cast<void*>(o)).c_str(), off, dead);
                *reinterpret_cast<uintptr_t*>(o + off) = 0;
                ++fixed;
            }
        }
        for (int off : rf.arrays) {
            uintptr_t data = 0;
            int num = 0;
            if (!FitsObject(o, off, 12) || !SafeRead(o + off, data) || !SafeRead(o + off + 4, num) || !data ||
                num <= 0 || num > 100000)
                continue;
            auto* e = reinterpret_cast<uintptr_t*>(data);
            int w = 0;
            for (int k = 0; k < num; ++k) {
                uintptr_t v = 0;
                if (!SafeRead(data + 4 * k, v)) { w = -1; break; }
                if (v == d) continue;
                e[w++] = v;
            }
            if (w >= 0 && w != num) {
                Log("scrub: %s.%#x array held destroyed %p %d time(s); removed", ObjectPath(reinterpret_cast<void*>(o)).c_str(), off,
                    dead, num - w);
                *reinterpret_cast<int*>(o + off + 4) = w;
                fixed += num - w;
            }
        }
    }
    return fixed;
}

// Before a save: clear object references in the map that no longer point at a live object (freed by GC
// while the AI kept them). The save serializes every reference and crashed on such pointers.
// Script ObjectProperty fields and TArray<Object> elements of all objects in the current map.
// No longer the "native slot" AI_CharacterResource+0xc0 (added 12-23): that class is only 0xb0 bytes
// (UStruct PropertiesSize at +0x60), so +0xc0 is the next heap block. The values cleared there were floats
// (0x3F000000, 0x3F800000), -1 and UTF-16 text; zeroing them corrupted whatever lived there, and the
// QuickSaves died in UClass::CleanupDestroyed ("Unknown cleanupdestroyed token", Gallery 02:43, 02:53, 03:08).
int SanitizeDanglingRefs(const char* mapName) {
    const std::string prefix = std::string(mapName) + ".";
    auto bad = [](uintptr_t v) { return v && !ObjectInGObjects(reinterpret_cast<void*>(v)); };
    int fixed = 0, scanned = 0;
    const int n = ObjNum();
    uintptr_t mapPkg = 0;
    for (int i = 0; i < n && !mapPkg; ++i) {
        const uintptr_t o = ObjAt(i);
        if (o && !Ptr(o + kObjOuter) && NameOfAddr(o) == mapName) mapPkg = o;
    }
    if (!mapPkg) return -1;
    for (int i = 0; i < n; ++i) {
        const uintptr_t o = ObjAt(i);
        if (!o) continue;
        uintptr_t top = o;
        for (int k = 0; k < 16; ++k) {
            const uintptr_t up = Ptr(top + kObjOuter);
            if (!up) break;
            top = up;
        }
        if (top != mapPkg) continue;
        ++scanned;
        const RefFields& rf = FieldsOf(Ptr(o + kObjClass));
        bool orphan = false;
        for (int off : rf.single) {
            uintptr_t v = 0;
            if (FitsObject(o, off, 4) && SafeRead(o + off, v) && bad(v)) {
                const std::string prop = PropertyAtOffset(o, off);
                // Only an object reference field exactly at that offset is cleared.
                if (prop.find("ObjectProperty) +0") == std::string::npos && prop.find("ClassProperty) +0") == std::string::npos) {
                    Log("sanitize: %s +%#x is %s, not an object reference: left alone (stale field cache?)",
                        ObjectPath(reinterpret_cast<void*>(o)).c_str(), off, prop.c_str());
                    continue;
                }
                Log("sanitize: %s +%#x (%s) held freed %p; cleared", ObjectPath(reinterpret_cast<void*>(o)).c_str(), off,
                    prop.c_str(), reinterpret_cast<void*>(v));
                *reinterpret_cast<uintptr_t*>(o + off) = 0;
                ++fixed;
                if (prop.find(".Owner ") != std::string::npos || prop.find(".Holder ") != std::string::npos) orphan = true;
            }
        }
        // An actor whose owner/holder was freed (a dead body's weapon left behind) is removed: with a cleared
        // Owner it would still tick and use it.
        if (orphan && IsA(reinterpret_cast<void*>(o), "Actor") && ActorLive(reinterpret_cast<void*>(o))) {
            Log("sanitize: %s lost its owner; destroyed -> %d", ObjectPath(reinterpret_cast<void*>(o)).c_str(),
                DestroyActor(reinterpret_cast<void*>(o)));
        }
        for (int off : rf.arrays) {
            uintptr_t data = 0;
            int num = 0;
            if (!FitsObject(o, off, 12) || !SafeRead(o + off, data) || !SafeRead(o + off + 4, num) || !data ||
                num <= 0 || num > 100000)
                continue;
            auto* e = reinterpret_cast<uintptr_t*>(data);
            // Read-only pass first: nothing is written unless this is an object array with freed entries.
            int nbad = 0;
            bool readable = true;
            for (int k = 0; k < num && readable; ++k) {
                uintptr_t v = 0;
                if (!SafeRead(data + 4 * k, v)) readable = false;
                else if (bad(v)) ++nbad;
            }
            if (!readable || !nbad) continue;
            if (PropertyAtOffset(o, off).find("ArrayProperty) +0") == std::string::npos) {
                Log("sanitize: %s +%#x is %s, not an object array: left alone (stale field cache?)",
                    ObjectPath(reinterpret_cast<void*>(o)).c_str(), off, PropertyAtOffset(o, off).c_str());
                continue;
            }
            int w = 0;
            for (int k = 0; k < num; ++k) {
                const uintptr_t v = e[k];
                if (bad(v)) continue;
                e[w++] = v;
            }
            if (w != num) {
                Log("sanitize: %s +%#x (%s) array held %d freed pointer(s); removed", ObjectPath(reinterpret_cast<void*>(o)).c_str(),
                    off, PropertyAtOffset(o, off).c_str(), num - w);
                *reinterpret_cast<int*>(o + off + 4) = w;
                fixed += num - w;
            }
        }
    }
    Log("sanitize: %d object(s) in %s checked, %d reference(s) fixed", scanned, mapName, fixed);
    return fixed;
}

// Save crash (2026-12-23): the archive's object-reference serializer (exe+0xad5ea0, slot pointer in EDI)
// meets a freed object. Name the object that holds the slot and the property at that offset.
namespace {
std::string PropertyAtOffset(uintptr_t obj, int rel) {
    std::string best;
    int bestOff = -1;
    int depth = 0;
    for (uintptr_t s = Ptr(obj + kObjClass); s && depth < 64; s = Ptr(s + kStructSuper), ++depth)
        for (uintptr_t f = Ptr(s + g_kStructChildren); f; f = Ptr(f + kFieldNext)) {
            const std::string fc = NameOfAddr(Ptr(f + kObjClass));
            if (fc.size() < 8 || fc.compare(fc.size() - 8, 8, "Property") != 0) continue;
            int off = -1;
            SafeRead(f + kPropOffset, off);
            if (off <= rel && off > bestOff) bestOff = off, best = NameOfAddr(s) + "." + NameOfAddr(f) + " (" + fc + ")";
        }
    char tail[32];
    snprintf(tail, sizeof(tail), " +%#x", rel - bestOff);
    return best + tail;
}
void DescribeSlot(uintptr_t slot) {
    const int n = ObjNum();
    uintptr_t bestObj = 0;
    for (int i = 0; i < n; ++i) {
        const uintptr_t o = ObjAt(i);
        if (o && o <= slot && slot - o < 0x4000 && o > bestObj) bestObj = o;
    }
    uintptr_t val = 0;
    SafeRead(slot, val);
    if (bestObj) {
        Log("save-fault: slot %p (value %p) is in %s (%s) at +%#x: %s", reinterpret_cast<void*>(slot), reinterpret_cast<void*>(val),
            ObjectPath(reinterpret_cast<void*>(bestObj)).c_str(), ClassName(reinterpret_cast<void*>(bestObj)).c_str(),
            static_cast<unsigned>(slot - bestObj), PropertyAtOffset(bestObj, static_cast<int>(slot - bestObj)).c_str());
        return;
    }
    // Not inside an object: look for a TArray (data pointer, count, max) whose buffer holds the slot.
    int found = 0;
    for (int i = 0; i < n && found < 4; ++i) {
        const uintptr_t o = ObjAt(i);
        if (!o) continue;
        for (uintptr_t a = o + 0x28; a < o + 0x1000; a += 4) {
            uintptr_t data = 0;
            int num = 0;
            if (!SafeRead(a, data) || !data || data > slot || slot - data > 0x10000) continue;
            if (!SafeRead(a + 4, num) || num <= 0 || num > 0x10000) continue;
            int mx = 0;
            if (!SafeRead(a + 8, mx) || mx < num) continue;
            ++found;
            Log("save-fault: slot %p (value %p) is %#x into a TArray(%d) of %s (%s) at +%#x: %s", reinterpret_cast<void*>(slot),
                reinterpret_cast<void*>(val), static_cast<unsigned>(slot - data), num, ObjectPath(reinterpret_cast<void*>(o)).c_str(),
                ClassName(reinterpret_cast<void*>(o)).c_str(), static_cast<unsigned>(a - o),
                PropertyAtOffset(o, static_cast<int>(a - o)).c_str());
            break;
        }
    }
    if (!found) Log("save-fault: slot %p (value %p) is in no object or array found", reinterpret_cast<void*>(slot), reinterpret_cast<void*>(val));
}
// EBP frames of the serializer: return address, first three args, and the args that are objects (or
// point into an object's body: the object being serialized).
void DescribeFrames(uintptr_t ebp) {
    const uintptr_t exe = ExeBase();
    const int n = ObjNum();
    for (int f = 0; f < 24 && ebp; ++f) {
        uintptr_t next = 0, ret = 0, a[4] = {};
        if (!SafeRead(ebp, next) || !SafeRead(ebp + 4, ret)) break;
        for (int i = 0; i < 4; ++i) SafeRead(ebp + 8 + 4 * i, a[i]);
        std::string what;
        for (int i = 0; i < 4; ++i) {
            if (!a[i]) continue;
            if (ObjectInGObjects(reinterpret_cast<void*>(a[i]))) {
                what += " arg" + std::to_string(i) + "=" + ObjectPath(reinterpret_cast<void*>(a[i])) + " (" + ClassName(reinterpret_cast<void*>(a[i])) + ")";
                continue;
            }
            uintptr_t best = 0;
            for (int k = 0; k < n; ++k) {
                const uintptr_t o = ObjAt(k);
                if (o && o <= a[i] && a[i] - o < 0x3000 && o > best) best = o;
            }
            if (best) {
                char b[24];
                snprintf(b, sizeof(b), "+%#x", static_cast<unsigned>(a[i] - best));
                what += " arg" + std::to_string(i) + " in " + ObjectPath(reinterpret_cast<void*>(best)) + b + " (" +
                        PropertyAtOffset(best, static_cast<int>(a[i] - best)) + ")";
            }
        }
        Log("save-fault: frame %d ret exe+%#x args %p %p %p %p%s", f, static_cast<unsigned>(ret - exe), reinterpret_cast<void*>(a[0]),
            reinterpret_cast<void*>(a[1]), reinterpret_cast<void*>(a[2]), reinterpret_cast<void*>(a[3]), what.c_str());
        if (next <= ebp) break;
        ebp = next;
    }
}
void DescribeCleanupFatal(uintptr_t back, uintptr_t cls, uintptr_t data, uintptr_t callerEbp) {
    const uintptr_t exe = ExeBase();
    void* c = reinterpret_cast<void*>(cls);
    void* d = reinterpret_cast<void*>(data);
    Log("save-fault: fatal from exe+%#x: class %p %s, object %p %s (%s, in GObjects %d)", static_cast<unsigned>(back - exe), c,
        ObjectInGObjects(c) ? ObjectPath(c).c_str() : "(not an object)", d, ObjectInGObjects(d) ? ObjectPath(d).c_str() : "(not an object)",
        ObjectInGObjects(d) ? ClassName(d).c_str() : "-", ObjectInGObjects(d));
    uintptr_t toks = 0, num = 0;
    SafeRead(cls + 0x5c0, toks);
    SafeRead(cls + 0x5c4, num);
    std::string t;
    for (uintptr_t i = 0; i < num && i < 48; ++i) {
        uintptr_t v = 0;
        SafeRead(toks + 4 * i, v);
        char b[12];
        snprintf(b, sizeof(b), " %08x", static_cast<unsigned>(v));
        t += b;
    }
    Log("save-fault: class token stream (%u):%s", static_cast<unsigned>(num), t.c_str());
    DescribeFrames(callerEbp);
}
static void DescribeA3dcf8(const CONTEXT* c, uintptr_t exe) {
// exe+0xa3dcf8 (guest, 4 levels): a node's remove-from-parent walks the parent's TArray (+0x50/+0x54) after the
// parent was freed; reached from a native at exe+0x92e160 releasing an actor's +0xa30 component. Name what is there.
    static volatile LONG n = 0;
    if (InterlockedIncrement(&n) > 3) return;
    auto vt = [&](uintptr_t o) {
        uintptr_t v = 0;
        SafeRead(o, v);
        return v >= exe && v < exe + 0x3000000 ? v - exe : v;
    };
    auto name = [&](uintptr_t o) -> std::string {
        return ObjectInGObjects(reinterpret_cast<void*>(o)) ? ObjectPath(reinterpret_cast<void*>(o)) : std::string("(not a UObject)");
    };
    uintptr_t node = c->Esi, parent = c->Edi, nParent = 0, n64 = 0, frameObj = 0;
    SafeRead(node + 0x68, nParent);
    SafeRead(node + 0x64, n64);
    // The native's frame (exe+0x92e160: esi = the actor) is two calls up: its ebp chain.
    uintptr_t e1 = 0, e2 = 0;
    SafeRead(c->Ebp, e1);
    SafeRead(e1 - 4, frameObj);  // pushed esi of the caller frame (best effort)
    SafeRead(e1, e2);
    Log("crash-watch: a3dcf8: node %p vt +0x%x; parent (edi) %p vt +0x%x %s; node+0x68 %p vt +0x%x; node+0x64 %p vt +0x%x",
        reinterpret_cast<void*>(node), static_cast<unsigned>(vt(node)), reinterpret_cast<void*>(parent), static_cast<unsigned>(vt(parent)),
        name(parent).c_str(), reinterpret_cast<void*>(nParent), static_cast<unsigned>(vt(nParent)), reinterpret_cast<void*>(n64),
        static_cast<unsigned>(vt(n64)));
    for (int i = 0; i < 24; ++i) {  // stack dwords that are UObjects: the actor whose native ran
        uintptr_t v = 0;
        SafeRead(c->Esp + i * 4, v);
        if (v && ObjectInGObjects(reinterpret_cast<void*>(v))) Log("crash-watch: a3dcf8: [esp+0x%x] %s", i * 4, name(v).c_str());
    }

}
void DescribeCrash(PEXCEPTION_POINTERS ep) {
    static volatile LONG once = 0;
    const CONTEXT* c = ep->ContextRecord;
    const uintptr_t exe = ExeBase();
    uintptr_t ret = 0;
    SafeRead(c->Esp, ret);
    // appErrorf (exe+0xac5559) called from UClass::CleanupDestroyed (exe+0xb2dbe0, "Unknown cleanupdestroyed token";
    // Gallery 02:43, 02:53, 03:08 inside QuickSave). Its frame: [ebp-0x14] = the class whose cached token stream
    // (+0x5c0) was walked; the object being cleaned is the first entry of the walk stack at the global exe+0x2084658.
    if (c->Eip == exe + 0xac5559) {
        static volatile LONG fatalOnce = 0;
        if (InterlockedIncrement(&fatalOnce) > 2) return;
        uintptr_t callerEbp = 0, cls = 0, stack = 0, data = 0, back = 0;
        SafeRead(c->Ebp, callerEbp);
        SafeRead(c->Ebp + 4, back);
        SafeRead(callerEbp - 0x14, cls);
        SafeRead(exe + 0x2084658, stack);
        SafeRead(stack, data);
        __try {
            DescribeCleanupFatal(back, cls, data, callerEbp);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            Log("save-fault: describing the fatal error faulted");
        }
        return;
    }
    if (c->Eip == exe + 0xa3dcf8) return DescribeA3dcf8(c, exe);
    // Seen: exe+0xad5eb6 / a call from exe+0xad5fa5 (slot in EDI), exe+0xad606a (slot in EBX, object in EDI).
    const bool inSerializer = (c->Eip >= exe + 0xad5000 && c->Eip < exe + 0xae0000) || ret == exe + 0xad5fa8 || ret == exe + 0xad5f95;
    if (!inSerializer || InterlockedIncrement(&once) > 3) return;
    Log("save-fault: eip=%p [esp]=%p edi=%p esi=%p ebx=%p", reinterpret_cast<void*>(c->Eip), reinterpret_cast<void*>(ret),
        reinterpret_cast<void*>(c->Edi), reinterpret_cast<void*>(c->Esi), reinterpret_cast<void*>(c->Ebx));
    __try {
        DescribeSlot(c->Edi);
        DescribeFrames(c->Ebp);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("save-fault: describing the slot faulted");
    }
}
}  // namespace
void InstallSaveFaultDescriber() { g_crashDescribe = &DescribeCrash; }

// ---- actors the mod destroyed (for the freed-actor guard's log) --------------------------------------------------
namespace {
struct ModDestroyRec { uintptr_t ptr = 0; DWORD ms = 0; char what[120] = {}; };
ModDestroyRec g_modDestroyed[256];
unsigned g_modDestroyedPos = 0;
}  // namespace
// SpeechManager.PlayingSpeechEvents: 8-byte pairs {speech event, speaker}, walked natively each tick by
// exe+0x8e19f0 (which calls the speaker's vtable slot 0x4f8). A speaker the mod destroys mid-line (Horde's enemies
// removed at a round's end, replicas, puppet bodies) stayed listed and was later freed: the Horde host crash.
// The mod's destroys take the actor off the list first, as the game's own end of a line would.
static int DropSpeakerPairs(void* sm, int off, uintptr_t a) {
    int removed = 0;
    __try {
        uintptr_t* e = *reinterpret_cast<uintptr_t**>(static_cast<uint8_t*>(sm) + off);
        int* count = reinterpret_cast<int*>(static_cast<uint8_t*>(sm) + off + 4);
        if (!e || *count <= 0 || *count > 4096) return 0;
        int w = 0;
        for (int i = 0; i < *count; ++i) {
            if (e[i * 2 + 1] == a) { ++removed; continue; }
            if (w != i) e[w * 2] = e[i * 2], e[w * 2 + 1] = e[i * 2 + 1];
            ++w;
        }
        *count = w;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return removed;
}
int ForgetSpeaker(void* a) {
    int removed = 0;
    for (void* sm : FindObjectsOfClass("SpeechManager", "", 4)) {
        if (!IsA(sm, "SpeechManager")) continue;
        const int off = FindPropertyOffset(sm, "PlayingSpeechEvents");
        if (off < 0) continue;
        static bool said = false;
        if (!said) said = true, Log("speech: PlayingSpeechEvents at +%#x (the list walk reads +0x64)", off);
        removed += DropSpeakerPairs(sm, off, reinterpret_cast<uintptr_t>(a));
    }
    return removed;
}
void NoteModDestroy(void* a, const char* how) {
    if (!a) return;
    if (const int n = ForgetSpeaker(a)) {
        static int said = 0;
        if (said++ < 20) Log("speech: %s %s was speaking: taken off the speech list before its destroy (%d)", ClassName(a).c_str(), ObjectName(a).c_str(), n);
    }
    ModDestroyRec& r = g_modDestroyed[g_modDestroyedPos++ % 256];
    r.ptr = reinterpret_cast<uintptr_t>(a);
    r.ms = GetTickCount();
    snprintf(r.what, sizeof(r.what), "%s %s (%s)", ClassName(a).c_str(), ObjectName(a).c_str(), how);
}
static std::string ModDestroyedText(uintptr_t p) {
    for (int i = 0; i < 256; ++i) {
        const ModDestroyRec& r = g_modDestroyed[(g_modDestroyedPos - 1 - i) % 256];
        if (r.ptr == p) return std::string(r.what) + ", " + std::to_string((GetTickCount() - r.ms) / 1000) + " s ago";
    }
    return "not destroyed by the mod";
}

// ---- null-actor guards -------------------------------------------------------------------------
// ShockPlayer.IsDeployPointValid(Actor, Vector) (exec at exe+0x7e2460) calls exe+0x3fcc50 with the Actor
// argument as `this` and no None check. A guest whose copy of a rescued Little Sister was gone called it with
// None 8 s after a mirrored vent rescue (Gallery 2026-12-24 05:12: read 0x31C at exe+0x5b8ee6). With no
// actor there is no valid deploy point: the guard returns 0 instead of reading through null.
namespace {
using ActorVecFn_t = int(__fastcall*)(void* self, void* edx, void* point);
ActorVecFn_t g_origDeployCheck = nullptr;
int __fastcall HookDeployCheck(void* self, void* edx, void* point) {
    if (!self) {
        static int n = 0;
        if (n++ < 5) Log("guard: IsDeployPointValid with a None actor -> 0 (would have read null+0x31c)");
        return 0;
    }
    return g_origDeployCheck(self, edx, point);
}
// exe+0x8e19f0 (thiscall, returns a float, ret 4) walks a native list at this+0x64 (count +0x68) of 8-byte pairs
// (native data with a list at +0x70, an actor) and calls each actor's virtual slot 0x4f8. An actor freed while
// still in that list (its memory zeroed: vtable 0) crashed the Horde host 2 s after a MeleeThug club hit
// (RedlightChurch 12-27 11:09:36, exe+0x8e1b05 reading 0x4f8; enemies of the previous round had been destroyed).
// The guard drops pairs whose actor is no longer a live UObject before the walk.
using ListScoreFn_t = float(__fastcall*)(void* self, void* edx, void* out);
ListScoreFn_t g_origListScore = nullptr;
bool LiveObjectPtr(uintptr_t o) {
    uintptr_t vt = 0;
    return o && SafeRead(o, vt) && vt && ObjectInGObjects(reinterpret_cast<void*>(o));
}
uintptr_t g_droppedPtr[8] = {}, g_droppedData[8] = {};
int g_droppedN = 0;
int DropFreedPairs(void* self, int* left) {
    __try {
        const uintptr_t t = reinterpret_cast<uintptr_t>(self);
        uintptr_t data = 0;
        int32_t num = 0;
        if (!self || !SafeRead(t + 0x64, data) || !SafeRead(t + 0x68, num) || !data || num <= 0 || num > 100000) return 0;
        auto* e = reinterpret_cast<uint32_t*>(data);
        int w = 0, dropped = 0;
        for (int i = 0; i < num; ++i) {
            if (!LiveObjectPtr(e[i * 2 + 1])) {  // the actor; the first is native data
                if (g_droppedN < 8) g_droppedPtr[g_droppedN] = e[i * 2 + 1], g_droppedData[g_droppedN] = e[i * 2], ++g_droppedN;
                ++dropped;
                continue;
            }
            if (w != i) e[w * 2] = e[i * 2], e[w * 2 + 1] = e[i * 2 + 1];
            ++w;
        }
        if (dropped) *reinterpret_cast<int32_t*>(t + 0x68) = w;
        *left = w;
        return dropped;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}
std::string OwnerText(void* self) {
    if (ObjectInGObjects(self)) return ObjectPath(self) + " (" + ClassName(self) + ")";
    uintptr_t vt = 0;
    SafeRead(reinterpret_cast<uintptr_t>(self), vt);
    char b[80];
    snprintf(b, sizeof(b), "native %p, vtable exe+%#x", self, static_cast<unsigned>(vt - ExeBase()));
    return b;
}
float __fastcall HookListScore(void* self, void* edx, void* out) {
    static int first = 0;
    if (!first++) Log("guard: the list walk at exe+0x8e19f0 runs on %s", OwnerText(self).c_str());
    int left = 0;
    g_droppedN = 0;
    if (const int dropped = DropFreedPairs(self, &left)) {
        static int n = 0;
        if (n++ < 20) {
            Log("guard: native list at exe+0x8e19f0 (owner %s) held %d freed actor(s): dropped (%d left)", OwnerText(self).c_str(), dropped, left);
            for (int i = 0; i < g_droppedN; ++i)
                Log("guard:   dropped %p (data %p): %s", reinterpret_cast<void*>(g_droppedPtr[i]), reinterpret_cast<void*>(g_droppedData[i]),
                    ModDestroyedText(g_droppedPtr[i]).c_str());
        }
    }
    return g_origListScore(self, edx, out);
}
// exe+0x941660 (thiscall, no args): a melee weapon's "ready to attack" time check, called with a pawn's
// ForwardMeleeWeapon (+0x1d28) as `this` and no None check by two AI natives (exe+0x9cfe75 path, and exe+0x9dc590:
// called through the VM). A player's body has no melee weapon: the host crashed reading 0x77C after Rivet Gun hits on
// a guest's body in WelcomeBack FFA (12-27 23:46, and 12-28 01:36 with the AI reaction flags already off). With no
// weapon it is not ready: 0.
// The stub keeps the caller's esi/edi (both callers: esi the AI object running the check, edi its pawn) for the log.
using ThisIntFn_t = int(__fastcall*)(void* self, void* edx);
ThisIntFn_t g_origMeleeReady = nullptr;
uintptr_t g_meleeCallerEsi = 0, g_meleeCallerEdi = 0;
long g_meleeGuardHits = 0;
std::string GuardObjText(uintptr_t o) {
    if (!o || !ObjectInGObjects(reinterpret_cast<void*>(o))) {
        char b[24];
        snprintf(b, sizeof(b), "%p", reinterpret_cast<void*>(o));
        return b;
    }
    return ObjectPath(reinterpret_cast<void*>(o)) + " (" + ClassName(reinterpret_cast<void*>(o)) + ")";
}
int __fastcall HookMeleeReady(void* self, void* edx) {
    if (!self) {
        const long n = ++g_meleeGuardHits;
        if (n <= 20 || n % 100 == 0)
            Log("guard: melee-weapon ready check with no weapon -> 0 (#%ld; caller exe+%#x, esi %s, edi %s)", n,
                static_cast<unsigned>(reinterpret_cast<uintptr_t>(_ReturnAddress()) - ExeBase()), GuardObjText(g_meleeCallerEsi).c_str(),
                GuardObjText(g_meleeCallerEdi).c_str());
        return 0;
    }
    return g_origMeleeReady(self, edx);
}
__declspec(naked) void StubMeleeReady() {
    __asm {
        mov g_meleeCallerEsi, esi
        mov g_meleeCallerEdi, edi
        jmp HookMeleeReady
    }
}
// exe+0x9d01e0 (thiscall, 3 args, ret 0xc): an AI action's "can use this weapon" check; the weapon (first arg) is
// read through its vtable with no None check. Its callers pass a pawn's weapon slot (+0x1d20 ranged, +0x1d28 forward
// melee): a guest crashed reading null at exe+0x9d0200 in Horde wave 10 (RedlightChurch 12-28 02:43, an AI action
// whose pawn had no ranged weapon). With no weapon it cannot be used: 0.
using WeaponUseFn_t = int(__fastcall*)(void* self, void* edx, void* weapon, int a, int b);
WeaponUseFn_t g_origWeaponUse = nullptr;
uintptr_t g_useCallerEsi = 0;
long g_weaponUseGuardHits = 0;
int __fastcall HookWeaponUse(void* self, void* edx, void* weapon, int a, int b) {
    if (!weapon) {
        const long n = ++g_weaponUseGuardHits;
        if (n <= 20 || n % 100 == 0) {
            uintptr_t pawn = 0;
            if (g_useCallerEsi) SafeRead(g_useCallerEsi + 0x54, pawn);
            Log("guard: AI weapon-use check with no weapon -> 0 (#%ld; caller exe+%#x, action %s, its pawn %s)", n,
                static_cast<unsigned>(reinterpret_cast<uintptr_t>(_ReturnAddress()) - ExeBase()), GuardObjText(g_useCallerEsi).c_str(),
                GuardObjText(pawn).c_str());
        }
        return 0;
    }
    return g_origWeaponUse(self, edx, weapon, a, b);
}
__declspec(naked) void StubWeaponUse() {
    __asm {
        mov g_useCallerEsi, esi
        jmp HookWeaponUse
    }
}
}  // namespace
void InstallNullActorGuards() {
    static bool done = false;
    if (done) return;
    done = true;
    {
        static const uint8_t kPro4[] = {0x55, 0x8B, 0xEC, 0x83, 0x7D, 0x0C, 0x00, 0x57, 0x8B, 0xF9};
        auto* f4 = reinterpret_cast<uint8_t*>(ExeBase() + 0x9d01e0);
        if (memcmp(f4, kPro4, sizeof(kPro4)) != 0) {
            Log("guard: AI weapon-use check at exe+0x9d01e0 has another prologue: not hooked");
        } else {
            const bool ok4 = MH_CreateHook(f4, reinterpret_cast<void*>(&StubWeaponUse), reinterpret_cast<void**>(&g_origWeaponUse)) == MH_OK &&
                             MH_EnableHook(f4) == MH_OK;
            Log("guard: null-weapon guard on the AI weapon-use check (exe+0x9d01e0) %s", ok4 ? "installed" : "FAILED");
        }
    }
    {
        static const uint8_t kPro3[] = {0x55, 0x8B, 0xEC, 0x51, 0x56, 0x8B, 0xF1, 0xF6, 0x86, 0x7C, 0x07, 0x00, 0x00, 0x01};
        auto* f3 = reinterpret_cast<uint8_t*>(ExeBase() + 0x941660);
        if (memcmp(f3, kPro3, sizeof(kPro3)) != 0) {
            Log("guard: melee ready check at exe+0x941660 has another prologue: not hooked");
        } else {
            const bool ok3 = MH_CreateHook(f3, reinterpret_cast<void*>(&StubMeleeReady), reinterpret_cast<void**>(&g_origMeleeReady)) == MH_OK &&
                             MH_EnableHook(f3) == MH_OK;
            Log("guard: null-weapon guard on the melee ready check (exe+0x941660) %s", ok3 ? "installed" : "FAILED");
        }
    }
    {
        static const uint8_t kPro2[] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x60, 0x8B, 0xC1, 0xC7, 0x45, 0xFC, 0x00, 0x00, 0x80, 0xBF};
        auto* f2 = reinterpret_cast<uint8_t*>(ExeBase() + 0x8e19f0);
        if (memcmp(f2, kPro2, sizeof(kPro2)) != 0) {
            Log("guard: list walk at exe+0x8e19f0 has another prologue: not hooked");
        } else {
            const bool ok2 = MH_CreateHook(f2, reinterpret_cast<void*>(&HookListScore), reinterpret_cast<void**>(&g_origListScore)) == MH_OK &&
                             MH_EnableHook(f2) == MH_OK;
            Log("guard: freed-actor guard on the list walk (exe+0x8e19f0) %s", ok2 ? "installed" : "FAILED");
        }
    }
    // Prologue check: push ebp; mov ebp,esp; sub esp,0xc; lea eax,[ebp-0xc]; push esi; push eax; mov esi,ecx
    static const uint8_t kPro[] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x0C, 0x8D, 0x45, 0xF4, 0x56, 0x50, 0x8B, 0xF1};
    auto* fn = reinterpret_cast<uint8_t*>(ExeBase() + 0x3fcc50);
    if (memcmp(fn, kPro, sizeof(kPro)) != 0) {
        Log("guard: deploy-point check at exe+0x3fcc50 has another prologue: not hooked");
        return;
    }
    const bool ok = MH_CreateHook(fn, reinterpret_cast<void*>(&HookDeployCheck), reinterpret_cast<void**>(&g_origDeployCheck)) == MH_OK &&
                    MH_EnableHook(fn) == MH_OK;
    Log("guard: null-actor guard on the deploy-point check (exe+0x3fcc50) %s", ok ? "installed" : "FAILED");
}

bool ObjectInGObjects(const void* obj) {
    if (!obj) return false;
    int32_t idx = -1;
    if (!SafeRead(reinterpret_cast<uintptr_t>(obj) + 4, idx) || idx < 0 || idx >= ObjNum()) return false;
    return ObjAt(idx) == reinterpret_cast<uintptr_t>(obj);
}

std::string LevelKey() {
    LocalPlayer p = ReadLocalPlayer();
    if (!p.pawn) return std::string();
    const int off = FindPropertyOffset(p.pawn, "XLevel");
    const uintptr_t lvl = off >= 0 ? *reinterpret_cast<uintptr_t*>(reinterpret_cast<uintptr_t>(p.pawn) + off) : 0;
    char buf[24];
    snprintf(buf, sizeof(buf), "#%08x", static_cast<unsigned>(lvl));
    return CurrentMapName() + buf;
}

// Actors whose native destroy faulted part way (ShockAI.DestroyCommander, RedlightChurch Horde 12-27 18:55): half torn
// down, never live again for the mod. One was matched as a replica 10 s later and the next hit on it faulted too.
// Kept with the path: the memory of a freed one can hold a new actor later, which is live.
std::map<const void*, std::string> g_brokenActors;
std::map<const void*, std::string> g_aiDisabled;  // by pointer with the path (a freed one's memory can hold a new actor)
void NoteAiDisabled(const void* actor) {
    if (actor && g_aiDisabled.size() < 8192) g_aiDisabled[actor] = ObjectPath(actor);
}
bool AiWasDisabled(const void* actor) {
    auto it = g_aiDisabled.find(actor);
    if (it == g_aiDisabled.end()) return false;
    if (ObjectPath(actor) == it->second) return true;
    g_aiDisabled.erase(it);
    return false;
}
void NoteBrokenActor(const void* actor) {
    if (g_brokenActors.size() < 4096) g_brokenActors[actor] = ObjectPath(actor);
}
bool ActorLive(const void* actor) {
    if (!ObjectInGObjects(actor)) return false;
    if (!g_brokenActors.empty()) {
        auto b = g_brokenActors.find(actor);
        if (b != g_brokenActors.end()) {
            if (ObjectPath(const_cast<void*>(actor)) == b->second) return false;
            g_brokenActors.erase(b);
        }
    }
    const int del = GetBoolProp(actor, "bDeleteMe");
    return del != 1;
}

int FindPropertyOffset(const void* obj, const char* propertyName) {
    static std::map<std::pair<uintptr_t, std::string>, std::pair<int, uint64_t>> cache;
    static unsigned gen = 0;
    // Keyed by class address: a level's classes go with it and the address can come back as another class (also
    // within one level, after a garbage collection): the entry keeps the class's own name and is redone on a change.
    if (gen != g_cacheGen && g_cacheThread && GetCurrentThreadId() == g_cacheThread) cache.clear(), gen = g_cacheGen;
    uintptr_t cls = obj ? Ptr(reinterpret_cast<uintptr_t>(obj) + kObjClass) : 0;
    if (!cls) return -1;
    const uint64_t id = ClassIdent(cls);
    auto key = std::make_pair(cls, std::string(propertyName));
    auto it = cache.find(key);
    if (it != cache.end() && it->second.second == id) return it->second.first;
    int off = -1;
    if (uintptr_t f = FindField(cls, propertyName, false)) SafeRead(f + kPropOffset, off);
    cache[key] = {off, id};
    return off;
}

// UStruct::PropertiesSize at +0x60 (12-24: AI_Resource 0xac, AI_CharacterResource 0xb0, ReferenceCountedObject
// 0x50). Checked once against the class chain's highest property offset; off if that ever fails.
constexpr uintptr_t kStructPropsSize = 0x60;
static int RawPropsSize(uintptr_t cls) {
    int n = -1;
    return cls && SafeRead(cls + kStructPropsSize, n) && n > 0 && n < 0x100000 ? n : -1;
}
static int HighestPropEnd(uintptr_t cls) {
    int hi = 0, depth = 0;
    for (uintptr_t s = cls; s && depth < 64; s = Ptr(s + kStructSuper), ++depth)
        for (uintptr_t f = Ptr(s + g_kStructChildren); f; f = Ptr(f + kFieldNext)) {
            const std::string fc = NameOfAddr(Ptr(f + kObjClass));
            if (fc.size() < 8 || fc.compare(fc.size() - 8, 8, "Property") != 0) continue;
            int off = -1;
            if (SafeRead(f + kPropOffset, off) && off > hi && off < 0x100000) hi = off;
        }
    return hi;
}
int ObjectPropertiesSize(const void* obj) {
    static int verified = 0;  // 1 ok, -1 off
    const uintptr_t cls = obj ? Ptr(reinterpret_cast<uintptr_t>(obj) + kObjClass) : 0;
    if (!cls) return -1;
    if (!verified) {
        const int n = RawPropsSize(cls), hi = HighestPropEnd(cls);
        verified = n > 0 && hi < n ? 1 : -1;
        Log("engine: UStruct::PropertiesSize @%#x %s (%s: size %#x, highest property at %#x)", (unsigned)kStructPropsSize,
            verified > 0 ? "verified" : "NOT verified: size checks off", ClassName(obj).c_str(), n, hi);
    }
    return verified > 0 ? RawPropsSize(cls) : -1;
}
static void LogWriteRefusedOnce(uintptr_t cls, const char* name, const char* why) {
    static std::set<std::pair<uintptr_t, std::string>> said;
    if (said.insert({cls, name}).second)
        Log("write-check: %s.%s: %s; write skipped", NameOfAddr(cls).c_str(), name, why);
}
int CheckedPropOffset(const void* obj, const char* name, const char* types, int bytes) {
    const uintptr_t cls = obj ? Ptr(reinterpret_cast<uintptr_t>(obj) + kObjClass) : 0;
    if (!cls) return -1;
    void* prop = FindPropertyObject(obj, name);
    if (!prop) return LogWriteRefusedOnce(cls, name, "no such property"), -1;
    const std::string pc = ClassName(prop);
    bool typeOk = false;
    for (const char* t = types; *t;) {
        const char* e = strchr(t, '|');
        const size_t len = e ? static_cast<size_t>(e - t) : strlen(t);
        if (pc.size() == len && pc.compare(0, len, t, len) == 0) typeOk = true;
        if (!e) break;
        t = e + 1;
    }
    if (!typeOk) return LogWriteRefusedOnce(cls, name, ("is " + pc + ", expected " + types).c_str()), -1;
    int off = -1;
    if (!SafeRead(reinterpret_cast<uintptr_t>(prop) + kPropOffset, off) || off < 0x28)
        return LogWriteRefusedOnce(cls, name, "bad offset"), -1;
    const int size = ObjectPropertiesSize(obj);
    if (size > 0 && off + bytes > size) {
        char why[96];
        snprintf(why, sizeof(why), "+%#x..%#x is past the class size %#x", off, off + bytes, size);
        return LogWriteRefusedOnce(cls, name, why), -1;
    }
    return off;
}
// For the scans over all objects: true when off..off+bytes lies inside the object (or the size is unknown).
static bool FitsObject(uintptr_t o, int off, int bytes) {
    const int size = ObjectPropertiesSize(reinterpret_cast<void*>(o));
    return size < 0 || off + bytes <= size;
}
bool CheckedNativeRange(const void* obj, int off, int bytes, const char* what) {
    const uintptr_t cls = obj ? Ptr(reinterpret_cast<uintptr_t>(obj) + kObjClass) : 0;
    if (!cls) return false;
    const int size = ObjectPropertiesSize(obj);
    if (off >= 0x28 && (size < 0 || off + bytes <= size)) return true;
    char why[96];
    snprintf(why, sizeof(why), "native +%#x..%#x is past the class size %#x", off, off + bytes, size);
    LogWriteRefusedOnce(cls, what, why);
    return false;
}

// Cached per (class, name) like FindPropertyOffset: GetBoolProp (ActorLive's bDeleteMe, every frame for every
// candidate actor) walked every field name of the class chain and took most of the host's frame time.
void* FindPropertyObject(const void* obj, const char* propertyName) {
    uintptr_t cls = obj ? Ptr(reinterpret_cast<uintptr_t>(obj) + kObjClass) : 0;
    if (!cls) return nullptr;
    if (!g_cacheThread || GetCurrentThreadId() != g_cacheThread) return reinterpret_cast<void*>(FindField(cls, propertyName, false));
    static std::map<std::pair<uintptr_t, std::string>, std::pair<uintptr_t, uint64_t>> cache;
    static unsigned gen = 0;
    if (gen != g_cacheGen) cache.clear(), gen = g_cacheGen;  // game thread only here
    const uint64_t id = ClassIdent(cls);  // a class made later at a freed class's address is not the cached one
    auto key = std::make_pair(cls, std::string(propertyName));
    auto it = cache.find(key);
    if (it != cache.end() && it->second.second == id) return reinterpret_cast<void*>(it->second.first);
    const uintptr_t f = FindField(cls, propertyName, false);
    cache[key] = {f, id};
    return reinterpret_cast<void*>(f);
}

void* GetObjectProp(const void* obj, const char* name) {
    int off = FindPropertyOffset(obj, name);
    return off >= 0 ? reinterpret_cast<void*>(Ptr(reinterpret_cast<uintptr_t>(obj) + off)) : nullptr;
}

int GetBoolProp(const void* obj, const char* name) {
    if (g_boolMaskOff < 0) return -1;
    uintptr_t p = reinterpret_cast<uintptr_t>(FindPropertyObject(obj, name));
    int off = -1;
    uint32_t mask = 0, v = 0;
    if (!p || !SafeRead(p + kPropOffset, off) || !SafeRead(p + g_boolMaskOff, mask) ||
        !SafeRead(reinterpret_cast<uintptr_t>(obj) + off, v))
        return -1;
    return (v & mask) ? 1 : 0;
}

bool SetBoolProp(void* obj, const char* name, bool on) {
    if (g_boolMaskOff < 0) return false;
    uintptr_t p = reinterpret_cast<uintptr_t>(FindPropertyObject(obj, name));
    int off = -1;
    uint32_t mask = 0;
    if (!p || !SafeRead(p + kPropOffset, off) || !SafeRead(p + g_boolMaskOff, mask) || off < 0) return false;
    if (CheckedPropOffset(obj, name, "BoolProperty", 4) != off) return false;
    __try {
        uint32_t& v = *reinterpret_cast<uint32_t*>(reinterpret_cast<uintptr_t>(obj) + off);
        v = on ? (v | mask) : (v & ~mask);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void* FindFunctionObject(void* obj, const wchar_t* name) {
    uintptr_t cls = obj ? Ptr(reinterpret_cast<uintptr_t>(obj) + kObjClass) : 0;
    return cls ? reinterpret_cast<void*>(FindField(cls, Narrow(name).c_str(), true)) : nullptr;
}

int FunctionParmsSize(void* obj, const wchar_t* name) {
    uintptr_t f = reinterpret_cast<uintptr_t>(FindFunctionObject(obj, name));
    uint16_t n = 0;
    return f && SafeRead(f + kFuncParmsSize, n) ? n : -1;
}

int FunctionParamOffset(void* obj, const wchar_t* fn, const char* param) {
    uintptr_t f = reinterpret_cast<uintptr_t>(FindFunctionObject(obj, fn));
    if (!f) return -1;
    for (uintptr_t c = Ptr(f + g_kStructChildren); c; c = Ptr(c + kFieldNext))
        if (NameOfAddr(c) == param) {
            int off = -1;
            SafeRead(c + kPropOffset, off);
            return off;
        }
    return -1;
}

std::string DescribeFunctionParams(void* func) {
    const uintptr_t f = reinterpret_cast<uintptr_t>(func);
    if (!f) return "(no such function)";
    std::string s;
    for (uintptr_t c = Ptr(f + g_kStructChildren); c; c = Ptr(c + kFieldNext)) {
        int off = -1;
        SafeRead(c + kPropOffset, off);
        s += NameOfAddr(c) + "@" + std::to_string(off) + "(" + NameOfAddr(Ptr(c + kObjClass)) + ") ";
    }
    uint32_t flags = 0;
    uint16_t size = 0;
    SafeRead(f + kFuncFlags, flags);
    SafeRead(f + kFuncParmsSize, size);
    char tail[64];
    snprintf(tail, sizeof(tail), "size %u flags %#x", size, flags);
    return s + tail;
}
void ZeroPointerParams(void* obj, const wchar_t* fn, uint8_t* parms, size_t size) {
    uintptr_t f = reinterpret_cast<uintptr_t>(FindFunctionObject(obj, fn));
    if (!f || !parms) return;
    for (uintptr_t c = Ptr(f + g_kStructChildren); c; c = Ptr(c + kFieldNext)) {
        int off = -1;
        SafeRead(c + kPropOffset, off);
        const std::string type = NameOfAddr(Ptr(c + kObjClass));
        size_t width = 0;
        if (type == "ObjectProperty" || type == "ClassProperty" || type == "ComponentProperty") width = 4;
        else if (type == "InterfaceProperty" || type == "DelegateProperty") width = 8;
        else if (type == "StrProperty" || type == "ArrayProperty" || type == "MapProperty") width = 12;
        else if (type == "StructProperty") width = 0;  // plain structs (vectors, rotators) are values
        if (!width || off < 0) continue;
        const size_t o = static_cast<size_t>(off);
        if (o >= size) continue;
        memset(parms + o, 0, (std::min)(width, size - o));
    }
}
std::string DescribeParams(void* obj, const wchar_t* fn) {
    uintptr_t f = reinterpret_cast<uintptr_t>(FindFunctionObject(obj, fn));
    if (!f) return "(no such function)";
    std::string s;
    for (uintptr_t c = Ptr(f + g_kStructChildren); c; c = Ptr(c + kFieldNext)) {
        int off = -1;
        SafeRead(c + kPropOffset, off);
        s += NameOfAddr(c) + "@" + std::to_string(off) + "(" + NameOfAddr(Ptr(c + kObjClass)) + ") ";
    }
    uint32_t flags = 0;
    SafeRead(f + kFuncFlags, flags);
    char tail[64];
    snprintf(tail, sizeof(tail), "size %d flags %#x", FunctionParmsSize(obj, fn), flags);
    return s + tail;
}

bool CallFunction(void* obj, const wchar_t* name, void* parms, size_t parmsSize) {
    void* func = FindFunctionObject(obj, name);
    if (!func) return false;
    uint16_t need = 0;
    SafeRead(reinterpret_cast<uintptr_t>(func) + kFuncParmsSize, need);
    uint8_t local[64] = {};
    void* buf = parms;
    if (!buf) {
        if (need > sizeof(local)) return false;
        buf = local;
    } else if (need > parmsSize) {
        Log("CallFunction %ls: needs %u parm bytes, got %u", name, need, static_cast<unsigned>(parmsSize));
        return false;
    }
    void* at = nullptr;
    g_lastCallObj = obj;
    g_lastCallFunc = func;
    __try {
        auto vtbl = *reinterpret_cast<uintptr_t**>(obj);
        reinterpret_cast<ProcessEvent_t>(vtbl[kProcessEventSlot])(obj, func, buf, nullptr);
        return true;
    } __except (CallFilter(GetExceptionInformation(), &at)) {
        Log("CallFunction %ls on %p: exception %08lx at exe+%#x", name, obj, GetExceptionCode(),
            static_cast<unsigned>(reinterpret_cast<uintptr_t>(at) - ExeBase()));
        return false;
    }
}

bool CallFunctionObject(void* obj, void* func, void* parms, size_t parmsSize) {
    if (!obj || !func) return false;
    uint16_t need = 0;
    SafeRead(reinterpret_cast<uintptr_t>(func) + kFuncParmsSize, need);
    uint8_t local[64] = {};
    void* buf = parms;
    if (!buf) {
        if (need > sizeof(local)) return false;
        buf = local;
    } else if (need > parmsSize) {
        return false;
    }
    void* at = nullptr;
    __try {
        auto vtbl = *reinterpret_cast<uintptr_t**>(obj);
        reinterpret_cast<ProcessEvent_t>(vtbl[kProcessEventSlot])(obj, func, buf, nullptr);
        return true;
    } __except (CallFilter(GetExceptionInformation(), &at)) {
        return false;
    }
}
int FunctionObjectParmsSize(void* func) {
    uint16_t n = 0;
    return func && SafeRead(reinterpret_cast<uintptr_t>(func) + kFuncParmsSize, n) ? n : -1;
}

void* FindLoadedClass(const char* name) {
    static std::unordered_map<std::string, uintptr_t> cache;
    auto it = cache.find(name);
    // A level change can free a cached class and reuse its address for another object: check it again.
    if (it != cache.end() && ObjectInGObjects(reinterpret_cast<void*>(it->second)) &&
        NameOfAddr(Ptr(it->second + kObjClass)) == "Class" && _stricmp(NameOfAddr(it->second).c_str(), name) == 0)
        return reinterpret_cast<void*>(it->second);
    // A miss walks every object; names can come from peers' messages: a name not found is not looked for again
    // for 2 s (a class a level loads later is found on the next try after that).
    static wire::MissCache misses{2000};
    const DWORD now = GetTickCount();
    if (misses.Recent(name, now)) return nullptr;
    const int n = ObjNum();
    for (int i = 0; i < n; ++i) {
        uintptr_t o = ObjAt(i);
        if (!o || NameOfAddr(Ptr(o + kObjClass)) != "Class") continue;
        if (_stricmp(NameOfAddr(o).c_str(), name) == 0) {
            if (cache.size() >= 2048) cache.clear();
            cache[name] = o;
            return reinterpret_cast<void*>(o);
        }
    }
    misses.Add(name, now);
    return nullptr;
}

// Scan cost per class name (stress test 2026-12-24: the mod took 20-36% of the frame with 4 players). Game thread
// only; LogScanStats logs the biggest every 30 s.
bool g_scanCache = true, g_scanFresh = false;
DWORD g_idxAt = 0;
unsigned g_idxBuilds = 0;
double g_idxMs = 0;  // time spent building the index (part of the scan total)
std::unordered_map<uintptr_t, std::vector<int>> g_idx;  // exact class -> GObjects slots (game thread)
// Per index build: the sorted slots for each queried class name, so repeat queries skip the class walk and sort.
std::unordered_map<std::string, std::vector<int>> g_idxByName;
std::unordered_map<uintptr_t, std::vector<int>> g_idxNext;  // the index being rebuilt in steps
int g_idxPos = -1;                                           // next slot of the step build (-1: none running)
LARGE_INTEGER g_idxStepAt{};
struct ScanStat {
    unsigned calls = 0;
    double ms = 0;
};
std::map<std::string, ScanStat> g_scanStats;
void LogScanStats() {
    if (g_scanStats.empty()) return;
    std::vector<std::pair<double, std::string>> v;
    double tot = 0;
    unsigned calls = 0;
    for (auto& kv : g_scanStats) v.push_back({kv.second.ms, kv.first + " " + std::to_string(kv.second.calls)}), tot += kv.second.ms, calls += kv.second.calls;
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.first > b.first; });
    std::string top;
    for (size_t i = 0; i < v.size() && i < 8; ++i) {
        char b[96];
        snprintf(b, sizeof(b), " %s:%.0fms", v[i].second.c_str(), v[i].first);
        top += b;
    }
    Log("scans: %u object scans, %.0f ms in 30 s (%d objects, %u index builds %.0f ms, cache %s); class calls:ms%s", calls, tot,
        ObjNum(), g_idxBuilds, g_idxMs, g_scanCache ? "on" : "off", top.c_str());
    g_idxBuilds = 0;
    g_idxMs = 0;
    g_scanStats.clear();
}
std::vector<void*> FindObjectsOfClass(const char* className, const char* nameSubstr, size_t max) {
    LARGE_INTEGER qf, qa, qb;
    QueryPerformanceFrequency(&qf);
    QueryPerformanceCounter(&qa);
    struct Done {
        const char* c;
        LARGE_INTEGER& a;
        LARGE_INTEGER& b;
        LARGE_INTEGER& f;
        ~Done() {
            if (!g_cacheThread || GetCurrentThreadId() != g_cacheThread) return;
            QueryPerformanceCounter(&b);
            ScanStat& s = g_scanStats[c ? c : "?"];
            ++s.calls;
            s.ms += (b.QuadPart - a.QuadPart) * 1000.0 / f.QuadPart;
        }
    } done{className, qa, qb, qf};
    std::vector<void*> out;
    std::string sub = nameSubstr ? nameSubstr : "";
    for (auto& c : sub) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    auto take = [&](int i) {
        uintptr_t o = ObjAt(i);
        if (!o || !ClassChainHas(Ptr(o + kObjClass), className)) return;
        if (!sub.empty()) {
            std::string nm = NameOfAddr(o);
            for (auto& c : nm) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
            if (nm.find(sub) == std::string::npos) return;
        }
        out.push_back(reinterpret_cast<void*>(o));
    };
    // Game thread: one walk of GObjects every 1 s (was 250 ms: 3 builds a second, ~8 ms each, 2.5% of the frame on
    // Gallery, 2026-12-25) buckets the slots by exact class; a query takes the buckets of the
    // classes that have className in their chain, in slot order, and re-checks each slot (freed or reused slots drop out).
    // Objects made in the last second can be missed: FindObjectsOfClassFresh for those callers.
    if (g_scanCache && !g_scanFresh && g_cacheThread && GetCurrentThreadId() == g_cacheThread) {
        const DWORD now = GetTickCount();
        // The index is rebuilt in steps (round 9: one walk of 158k objects took ~7 ms, a stall every second on every
        // copy): after the first full build, a refresh due walks at most kStep slots per step, one step per 4 ms of
        // wall time, into g_idxNext; queries keep using the complete old index until the new one is swapped in.
        if (g_idx.empty()) {
            LARGE_INTEGER ba, bb;
            QueryPerformanceCounter(&ba);
            g_idxAt = now;
            g_idxByName.clear();
            g_idxNext.clear();
            g_idxPos = -1;
            const int n = ObjNum();
            const uintptr_t arr = Ptr(g_gobjects);
            uintptr_t lastCls = 0;
            std::vector<int>* lastV = nullptr;
            for (int i = 0; i < n; ++i) {
                const uintptr_t o = Ptr(arr + static_cast<uintptr_t>(i) * 4);
                if (!o) continue;
                const uintptr_t c = Ptr(o + kObjClass);
                if (c != lastCls || !lastV) lastCls = c, lastV = &g_idx[c];  // runs of one class are common
                lastV->push_back(i);
            }
            ++g_idxBuilds;
            QueryPerformanceCounter(&bb);
            g_idxMs += (bb.QuadPart - ba.QuadPart) * 1000.0 / qf.QuadPart;
            perf::Record("scan.fullbuild", (bb.QuadPart - ba.QuadPart) * 1000.0 / qf.QuadPart);
        } else if (g_idxPos >= 0 || now - g_idxAt > 1000) {
            LARGE_INTEGER ba, bb;
            QueryPerformanceCounter(&ba);
            if (g_idxPos < 0) g_idxPos = 0, g_idxNext.clear(), g_idxStepAt.QuadPart = 0;
            if (!g_idxStepAt.QuadPart || (ba.QuadPart - g_idxStepAt.QuadPart) * 1000 / qf.QuadPart >= 4) {
                g_idxStepAt = ba;
                constexpr int kStep = 20000;
                const int n = ObjNum();
                const uintptr_t arr = Ptr(g_gobjects);
                const int end = (std::min)(n, g_idxPos + kStep);
                uintptr_t lastCls = 0;
                std::vector<int>* lastV = nullptr;
                for (int i = g_idxPos; i < end; ++i) {
                    const uintptr_t o = Ptr(arr + static_cast<uintptr_t>(i) * 4);
                    if (!o) continue;
                    const uintptr_t c = Ptr(o + kObjClass);
                    if (c != lastCls || !lastV) lastCls = c, lastV = &g_idxNext[c];
                    lastV->push_back(i);
                }
                g_idxPos = end;
                if (g_idxPos >= n) {
                    g_idx.swap(g_idxNext);
                    g_idxNext.clear();
                    g_idxByName.clear();
                    g_idxPos = -1;
                    g_idxAt = now;
                    ++g_idxBuilds;
                }
                QueryPerformanceCounter(&bb);
                g_idxMs += (bb.QuadPart - ba.QuadPart) * 1000.0 / qf.QuadPart;
            }
        }
        auto found = g_idxByName.find(className ? className : "");
        if (found == g_idxByName.end()) {
            // Class names can come from peers' messages: the per-name index stays bounded (rebuilt on demand).
            if (g_idxByName.size() >= 1024) g_idxByName.clear();
            std::vector<int> slots;
            for (auto& kv : g_idx)
                if (ClassChainHas(kv.first, className)) slots.insert(slots.end(), kv.second.begin(), kv.second.end());
            std::sort(slots.begin(), slots.end());
            found = g_idxByName.emplace(className ? className : "", std::move(slots)).first;
        }
        const std::vector<int>& slots = found->second;
        for (size_t k = 0; k < slots.size() && out.size() < max; ++k) take(slots[k]);
        return out;
    }
    const int n = ObjNum();
    for (int i = 0; i < n && out.size() < max; ++i) take(i);
    return out;
}
std::vector<void*> FindObjectsOfClassFresh(const char* className, const char* nameSubstr, size_t max) {
    LARGE_INTEGER f, a, b;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&a);
    // Slow walks name their class (at most once per 10 s per class): which callers pay for scan.fresh in play.
    struct R {
        LARGE_INTEGER& f; LARGE_INTEGER& a; LARGE_INTEGER& b; const char* cls;
        ~R() {
            QueryPerformanceCounter(&b);
            const double ms = (b.QuadPart - a.QuadPart) * 1000.0 / f.QuadPart;
            perf::Record("scan.fresh", ms);
            if (ms < 8.0) return;
            static std::map<std::string, DWORD> last;
            DWORD& t = last[cls];
            if (t && GetTickCount() - t < 10000) return;
            t = GetTickCount();
            Log("scan: fresh walk for %s took %.1f ms", cls, ms);
        }
    } r{f, a, b, className};
    g_scanFresh = true;
    auto v = FindObjectsOfClass(className, nameSubstr, max);
    g_scanFresh = false;
    return v;
}
// The next cached scan walks GObjects again (after the mod itself made objects, e.g. GiveWeapon).
// Objects of className whose own class name contains classSubstr (e.g. every *Container* actor), from the index's class
// buckets: one name check per class instead of a walk of every object (round 9: the guest's saved-gift check walked
// all actors, 47 ms in one frame). Off the cache thread, or with no index yet, the plain scan.
std::vector<void*> FindObjectsWhoseClassHas(const char* className, const char* classSubstr, size_t max) {
    if (!g_scanCache || !g_cacheThread || GetCurrentThreadId() != g_cacheThread || g_idx.empty()) {
        std::vector<void*> out;
        for (void* o : FindObjectsOfClass(className, "", 200000))
            if (out.size() < max && NameOfAddr(Ptr(reinterpret_cast<uintptr_t>(o) + kObjClass)).find(classSubstr) != std::string::npos) out.push_back(o);
        return out;
    }
    std::vector<int> slots;
    for (auto& kv : g_idx)
        if (NameOfAddr(kv.first).find(classSubstr) != std::string::npos && ClassChainHas(kv.first, className))
            slots.insert(slots.end(), kv.second.begin(), kv.second.end());
    std::sort(slots.begin(), slots.end());
    std::vector<void*> out;
    for (int i : slots) {
        if (out.size() >= max) break;
        const uintptr_t o = ObjAt(i);
        if (o && ClassChainHas(Ptr(o + kObjClass), className) && NameOfAddr(Ptr(o + kObjClass)).find(classSubstr) != std::string::npos)
            out.push_back(reinterpret_cast<void*>(o));
    }
    return out;
}
void InvalidateScanIndex() { g_idx.clear(); g_idxByName.clear(); g_idxNext.clear(); g_idxPos = -1; }
// The GObjects slot an object sits in: UObject keeps its own index; its offset is found once by checking sample slots.
static int SlotOffset() {
    static int off = -2;
    if (off != -2) return off;
    const int n = ObjNum();
    if (n < 1000) return -1;  // not yet: tried again later
    off = -1;
    for (int cand = 4; cand < 0x30 && off < 0; cand += 4) {
        int ok = 0, tried = 0;
        for (int i = 7; i < n && tried < 64; i += n / 70) {
            const uintptr_t o = ObjAt(i);
            if (!o) continue;
            ++tried;
            int32_t v = -1;
            if (SafeRead(o + static_cast<uintptr_t>(cand), v) && v == i) ++ok;
        }
        if (tried >= 32 && ok == tried) off = cand;
    }
    Log("scans: object slot index at +%#x", off);
    return off;
}
// A new object of the mod's own goes into the index at once (round 9: every SpawnActor cleared the whole index, so the
// next query walked all 158k objects in one frame, 7 ms): its class's bucket and every per-class list it belongs to.
void NoteNewObject(void* obj) {
    const int off = SlotOffset();
    if (!obj || off < 0 || g_idx.empty() || !g_cacheThread || GetCurrentThreadId() != g_cacheThread) return InvalidateScanIndex();
    int32_t slot = -1;
    if (!SafeRead(reinterpret_cast<uintptr_t>(obj) + static_cast<uintptr_t>(off), slot) || slot < 0 || ObjAt(slot) != reinterpret_cast<uintptr_t>(obj))
        return InvalidateScanIndex();
    const uintptr_t cls = Ptr(reinterpret_cast<uintptr_t>(obj) + kObjClass);
    auto add = [&](std::vector<int>& v) {
        auto it = std::lower_bound(v.begin(), v.end(), slot);
        if (it == v.end() || *it != slot) v.insert(it, slot);
    };
    add(g_idx[cls]);
    if (g_idxPos >= 0) add(g_idxNext[cls]);
    for (auto& kv : g_idxByName)
        if (ClassChainHas(cls, kv.first.c_str())) add(kv.second);
}
void SetScanCache(bool on) {
    g_scanCache = on;
    g_idx.clear();
    g_idxByName.clear();
    Log("scans: index cache %s", on ? "on" : "off");
}

std::vector<std::string> DescribeProperties(const void* obj, const char* filter) {
    std::vector<std::string> out;
    uintptr_t cls = obj ? Ptr(reinterpret_cast<uintptr_t>(obj) + kObjClass) : 0;
    int depth = 0;
    for (uintptr_t s = cls; s && depth < 64; s = Ptr(s + kStructSuper), ++depth)
        for (uintptr_t f = Ptr(s + g_kStructChildren); f; f = Ptr(f + kFieldNext)) {
            std::string fc = NameOfAddr(Ptr(f + kObjClass));
            if (fc.size() < 8 || fc.compare(fc.size() - 8, 8, "Property") != 0) continue;
            std::string nm = NameOfAddr(f);
            if (filter && *filter && nm.find(filter) == std::string::npos && NameOfAddr(s).find(filter) == std::string::npos)
                continue;
            int off = -1;
            SafeRead(f + kPropOffset, off);
            char line[200];
            snprintf(line, sizeof(line), "%s.%s %s @%#x", NameOfAddr(s).c_str(), nm.c_str(), fc.c_str(), off);
            out.push_back(line);
        }
    return out;
}

std::vector<std::string> DescribeFunctions(const void* obj, const char* filter) {
    std::vector<std::string> out;
    uintptr_t cls = obj ? Ptr(reinterpret_cast<uintptr_t>(obj) + kObjClass) : 0;
    int depth = 0;
    for (uintptr_t s = cls; s && depth < 64; s = Ptr(s + kStructSuper), ++depth)
        for (uintptr_t f = Ptr(s + g_kStructChildren); f; f = Ptr(f + kFieldNext)) {
            if (NameOfAddr(Ptr(f + kObjClass)) != "Function") continue;
            std::string nm = NameOfAddr(f);
            if (filter && *filter && nm.find(filter) == std::string::npos) continue;
            out.push_back(NameOfAddr(s) + "." + nm);
        }
    return out;
}

FVector ActorLocation(const void* a) {
    FVector v{};
    int off = FindPropertyOffset(a, "Location");
    if (off >= 0) SafeRead(reinterpret_cast<uintptr_t>(a) + off, v);
    return v;
}

LocalPlayer ReadLocalPlayer() {
    LocalPlayer p;
    uintptr_t vp = LocalViewport();
    if (!vp) return p;
    int offActor = FindPropertyOffset(reinterpret_cast<void*>(vp), "Actor");
    uintptr_t pc = offActor >= 0 ? Ptr(vp + offActor) : 0;
    if (!pc) return p;
    p.controller = reinterpret_cast<void*>(pc);
    int offPawn = FindPropertyOffset(p.controller, "Pawn");
    uintptr_t pawn = offPawn >= 0 ? Ptr(pc + offPawn) : 0;
    if (!pawn) return p;
    p.pawn = reinterpret_cast<void*>(pawn);
    int o;
    if ((o = FindPropertyOffset(p.pawn, "Location")) >= 0) SafeRead(pawn + o, p.location);
    if ((o = FindPropertyOffset(p.pawn, "Velocity")) >= 0) SafeRead(pawn + o, p.velocity);
    // View rotation (where the player looks) is the controller's Rotation.
    if ((o = FindPropertyOffset(p.controller, "Rotation")) >= 0) SafeRead(pc + o, p.rotation);
    if ((o = FindPropertyOffset(p.pawn, "Physics")) >= 0) SafeRead(pawn + o, p.physics);
    if ((o = FindPropertyOffset(p.pawn, "Health")) >= 0) {
        std::string hc = NameOfAddr(Ptr(reinterpret_cast<uintptr_t>(FindPropertyObject(p.pawn, "Health")) + kObjClass));
        if (hc == "IntProperty") {
            int h = 0;
            SafeRead(pawn + o, h);
            p.health = static_cast<float>(h);
        } else {
            SafeRead(pawn + o, p.health);
        }
    }
    p.valid = true;
    return p;
}

std::string CurrentMapName() {
    LocalPlayer p = ReadLocalPlayer();
    void* anchor = p.pawn ? p.pawn : p.controller;
    if (!anchor) return "";
    std::string path = ObjectPath(anchor);
    return path.substr(0, path.find('.'));
}

namespace {
int ExecRaw(uintptr_t exec, const wchar_t* cmd, uintptr_t* faultAt) {
    void* at = nullptr;
    __try {
        auto vtbl = *reinterpret_cast<uintptr_t**>(exec);
        return reinterpret_cast<Exec_t>(vtbl[1])(reinterpret_cast<void*>(exec), cmd, &g_out);
    } __except (CallFilter(GetExceptionInformation(), &at)) {
        *faultAt = reinterpret_cast<uintptr_t>(at);
        return -1;
    }
}
}  // namespace

// UPlayer's FExec (Player+0x44, vtable slot 1), as APlayerController::execConsoleCommand calls it.
bool ExecConsole(const wchar_t* cmd) {
    uintptr_t vp = LocalViewport();
    if (!vp) return false;
    uintptr_t at = 0;
    const int r = ExecRaw(vp + kPlayerExec, cmd, &at);
    if (at) Log("console '%s': exception at exe+%#x", Narrow(cmd).c_str(), static_cast<unsigned>(at - ExeBase()));
    else Log("console '%s' -> %d", Narrow(cmd).c_str(), r);
    return r > 0;
}

// --- Actor helpers: direct engine calls ------------------------------------------------------------
// Natives called through ProcessEvent read their parameters from bytecode and misbehave (script Spawn
// returned nothing, SetLocation left bodies in place), so these call what the exec* natives call
// (disassembly of execSetLocation 0x598350, execSetPhysics 0x5bc680, execSetCollision 0x597fc0,
// execDestroy 0x590650; re/engine_core.md):
//   FarMoveActor = XLevel vtbl+0x138 (actor, FVector, bTest=0, bNoCheck, bAttachedMove=0, 1)
//   DestroyActor = XLevel vtbl+0x140 (actor, 0, 0)
//   setPhysics   = Actor vtbl+0x21C (byte, AActor* floor=0, FVector floorNormal=(0,0,1))
//   SetCollision = exe+0x20D1F thunk, thiscall (collideActors, blockActors, blockPlayers)
using FarMoveActor_t = int(__thiscall*)(void* level, void* actor, FVector loc, int test, int noCheck, int attached, int one);
using DestroyActor_t = int(__thiscall*)(void* level, void* actor, int netForce, int a);
using SetPhysicsFn_t = void(__thiscall*)(void* actor, uint8_t physics, void* floor, FVector floorNormal);
using SetCollisionFn_t = void(__thiscall*)(void* actor, int collideActors, int blockActors, int blockPlayers);
constexpr uintptr_t kLevelVtblFarMoveActor = 0x138, kLevelVtblDestroyActor = 0x140, kActorVtblSetPhysics = 0x21C;
constexpr uintptr_t kRvaSetCollision = 0x20D1F;

static void* ActorLevel(void* actor) {
    if (!actor) return nullptr;
    const int off = FindPropertyOffset(actor, "XLevel");
    return off >= 0 ? reinterpret_cast<void*>(Ptr(reinterpret_cast<uintptr_t>(actor) + off)) : nullptr;
}
static void* VFn(void* obj, uintptr_t slotOff) { return (*reinterpret_cast<void***>(obj))[slotOff / 4]; }

bool MoveActorTo(void* actor, const FVector& loc, bool noCheck) {
    void* level = ActorLevel(actor);
    if (!level) return false;
    __try {
        return reinterpret_cast<FarMoveActor_t>(VFn(level, kLevelVtblFarMoveActor))(level, actor, loc, 0, noCheck ? 1 : 0, 0, 1) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("FarMoveActor: exception %08lx", GetExceptionCode());
        return false;
    }
}
bool SetActorRotation(void* actor, const FRotator& rot) {
    const int off = actor ? CheckedPropOffset(actor, "Rotation", "StructProperty", sizeof(FRotator)) : -1;
    if (off < 0) return false;
    __try {
        *reinterpret_cast<FRotator*>(reinterpret_cast<uintptr_t>(actor) + off) = rot;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
bool ActorSetPhysics(void* actor, uint8_t physics) {
    if (!actor) return false;
    __try {
        reinterpret_cast<SetPhysicsFn_t>(VFn(actor, kActorVtblSetPhysics))(actor, physics, nullptr, FVector{0.f, 0.f, 1.f});
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("setPhysics: exception %08lx", GetExceptionCode());
        return false;
    }
}
uint8_t ActorPhysics(const void* actor) {
    const int off = actor ? CheckedPropOffset(actor, "Physics", "ByteProperty", 1) : -1;
    uint8_t v = 0;
    if (off >= 0) SafeRead(reinterpret_cast<uintptr_t>(actor) + off, v);
    return v;
}
void ActorStopMotion(void* actor) {
    for (const char* name : {"Velocity", "Acceleration"}) {
        const int off = actor ? CheckedPropOffset(actor, name, "StructProperty", sizeof(FVector)) : -1;
        if (off < 0) continue;
        __try {
            *reinterpret_cast<FVector*>(reinterpret_cast<uintptr_t>(actor) + off) = FVector{0.f, 0.f, 0.f};
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
}
bool ActorSetCollision(void* actor, bool collideActors, bool blockActors) {
    if (!actor) return false;
    __try {
        reinterpret_cast<SetCollisionFn_t>(ExeBase() + kRvaSetCollision)(actor, collideActors, blockActors, blockActors);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("SetCollision: exception %08lx", GetExceptionCode());
        return false;
    }
}
void* ActorXLevel(void* actor) { return actor ? ActorLevel(actor) : nullptr; }
bool InGameEventOrCallback() {
    if (GetCurrentThreadId() != g_gameThreadId) return false;
    return g_peTop > 0 || g_peDepth > 0 || ScriptHookCallbackDepth() > 0;
}
bool DestroyActor(void* actor) {
    void* level = ActorLevel(actor);
    if (!level) return false;
    NoteModDestroy(actor, "native DestroyActor");
    __try {
        return reinterpret_cast<DestroyActor_t>(VFn(level, kLevelVtblDestroyActor))(level, actor, 0, 0) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("DestroyActor: exception %08lx: %p not live for the mod from now on", GetExceptionCode(), actor);
        NoteBrokenActor(actor);
        return false;
    }
}

// Actor.LinkMesh as execLinkMesh (exe+0x595bd0) does it, minus the script frame: Mesh = new; if the
// skeleton changed (exe+0xfa92) reset the animation state (exe+0x32f15, -1) and the render data
// (vtbl+0x274, +0x268); then mark the actor (dword +0xDC |= 0x20).
using ActorBool_t = bool(__thiscall*)(void* actor);
using ActorInt_t = void(__thiscall*)(void* actor, int v);
using ActorVoid_t = void(__thiscall*)(void* actor);
static int LinkRawChecked(void* actor, void* mesh, int meshOff);
static int LinkRaw(void* actor, void* mesh) {  // 1 changed, 0 same skeleton, -1 fault
    // Actor.Mesh by reflection (was a hardcoded +0x13C); the +0xDC flag dword is native: range-checked.
    const int meshOff = CheckedPropOffset(actor, "Mesh", "ObjectProperty", 4);
    if (meshOff < 0 || !CheckedNativeRange(actor, 0xDC, 4, "native flags +0xDC")) return -1;
    return LinkRawChecked(actor, mesh, meshOff);
}
static int LinkRawChecked(void* actor, void* mesh, int meshOff) {
    __try {
        const uintptr_t a = reinterpret_cast<uintptr_t>(actor);
        *reinterpret_cast<void**>(a + meshOff) = mesh;
        const bool changed = reinterpret_cast<ActorBool_t>(ExeBase() + 0xFA92)(actor);
        if (changed) {
            reinterpret_cast<ActorInt_t>(ExeBase() + 0x32F15)(actor, -1);
            reinterpret_cast<ActorVoid_t>(VFn(actor, 0x274))(actor);
            reinterpret_cast<ActorVoid_t>(VFn(actor, 0x268))(actor);
        }
        *reinterpret_cast<uint32_t*>(a + 0xDC) |= 0x20;
        return changed ? 1 : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}
bool LinkActorMesh(void* actor, void* mesh) {
    const int off = actor ? FindPropertyOffset(actor, "Mesh") : -1;
    if (off != 0x13C || !mesh) {
        Log("LinkMesh: Mesh at %#x (expected 0x13c); not linking", off);
        return false;
    }
    const int r = LinkRaw(actor, mesh);
    Log("LinkMesh: %s -> %d (1 skeleton changed, 0 same, -1 fault)", ObjectPath(mesh).c_str(), r);
    return r >= 0;
}

// ULevel::SpawnActor through the level vtable (slot 0x158/4), as Actor.execSpawn calls it
// (re/engine_core.md, execSpawn exe+0x598ab0). Script Spawn via ProcessEvent returned nothing (the
// native reads its parameters from bytecode). Argument order from execSpawn's call:
// (class, FName name, loc, rot, template, bNoCollisionFail, bRemoteOwned, owner, instigator,
//  FName label, FName groupLabel, int 0, int 1).
using SpawnActor_t = void*(__thiscall*)(void* level, void* cls, FNameRaw name, FVector loc, FRotator rot, void* tmpl,
                                         int bNoCollisionFail, int bRemoteOwned, void* owner, void* instigator,
                                         FNameRaw label, FNameRaw groupLabel, int a, int b);
constexpr uintptr_t kLevelVtblSpawnActor = 0x158;
static void* SpawnRaw(SpawnActor_t fn, void* level, void* cls, const FVector& loc, const FRotator& rot) {
    __try {
        return fn(level, cls, FNameRaw{0, 0}, loc, rot, nullptr, 1, 0, nullptr, nullptr, FNameRaw{0, 0}, FNameRaw{0, 0}, 0, 1);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("SpawnActor: exception %08lx", GetExceptionCode());
        return nullptr;
    }
}
void* SpawnActorOfClass(void* cls, const FVector& loc, const FRotator& rot) {
    LocalPlayer p = ReadLocalPlayer();
    if (!p.pawn || !cls) return nullptr;
    void* level = GetObjectProp(p.pawn, "XLevel");
    if (!level) {
        const int off = FindPropertyOffset(p.pawn, "XLevel");
        if (off >= 0) level = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(p.pawn) + off);
    }
    if (!level) return nullptr;
    void** vt = *reinterpret_cast<void***>(level);
    auto fn = reinterpret_cast<SpawnActor_t>(vt[kLevelVtblSpawnActor / 4]);
    void* a = SpawnRaw(fn, level, cls, loc, rot);
    if (a) NoteNewObject(a);  // the next query sees it (the index is up to 1 s old)
    return a;
}
// --- name table ------------------------------------------------------------------------------------
static bool IEq(const std::string& a, const char* b) { return _stricmp(a.c_str(), b) == 0; }
bool LookupNameUncached(const char* text, FNameValue& out);
// Lowercased name -> its first index, built a slice per frame (StepNameIndex) from the start, so a lookup (a miss
// above all) needs no walk of the whole table (~16 ms each: a new body's 9 clip names were 148 ms, 12-27 06:19).
std::unordered_map<std::string, int> g_nameIdx;
int g_nameIdxUpTo = 0;
bool g_nameIdxDone = false;  // the index reached the table's end once
std::vector<std::pair<int, std::string>> g_motionNames;  // lowercased names holding idle / walk / run (clip searches)
std::vector<uint32_t> g_nameHash;                         // per index: hash of the text it was indexed with
uint32_t NameHash(const std::string& t) {
    uint32_t h = 2166136261u;
    for (unsigned char c : t) h = (h ^ c) * 16777619u;
    return h;
}
void ExtendNameIndex(int upTo) {
    for (int i = g_nameIdxUpTo; i < upTo; ++i) {
        std::string t = NameFromIndex(i);
        for (auto& c : t) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        g_nameHash.push_back(NameHash(t));
        if (t.find("idle") != std::string::npos || t.find("walk") != std::string::npos || t.find("run") != std::string::npos)
            g_motionNames.emplace_back(i, t);
        g_nameIdx.emplace(std::move(t), i);
    }
    g_nameIdxUpTo = upTo;
}
void ResetNameIndex() {
    g_motionNames.clear();
    g_nameHash.clear();
    g_nameIdx.clear();
    g_nameIdxUpTo = 0;
    g_nameIdxDone = false;
}
void StepNameIndex(double budgetMs) {
    if (!g_cacheThread || GetCurrentThreadId() != g_cacheThread) return;
    const int n = NameCount();
    if (n < g_nameIdxUpTo) Log("names: table shrank (%d -> %d): index rebuilt", g_nameIdxUpTo, n), ResetNameIndex();
    // A level load frees names and reuses their slots (12-27 06:46: the index's HA_Pistol_Idle slot read
    // TeleportInWarpIce after the travel to Eden): 48 entries are checked every frame, spread over the table.
    // One changed entry is a single name freed and reused in play (HUD message texts): re-indexed alone. Several in one
    // sample: a level load: the whole index is rebuilt.
    if (g_nameIdxUpTo > 0) {
        static uint32_t seed = 12345;
        int changed = 0;
        for (int k = 0; k < 48; ++k) {
            seed = seed * 1103515245u + 12345u;
            const int i = static_cast<int>((seed >> 8) % static_cast<uint32_t>(g_nameIdxUpTo));
            std::string t = NameFromIndex(i);
            for (auto& c : t) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
            const uint32_t h = NameHash(t);
            if (h == g_nameHash[i]) continue;
            ++changed;
            g_nameHash[i] = h;
            auto it = g_nameIdx.find(t);
            if (it == g_nameIdx.end() || it->second > i) g_nameIdx[t] = i;
        }
        if (changed >= 3) {
            Log("names: %d of 48 sampled entries changed (a level load): index rebuilt", changed);
            ResetNameIndex();
        }
    }
    if (g_nameIdxUpTo >= n) return;
    LARGE_INTEGER f, a, b;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&a);
    while (g_nameIdxUpTo < n) {
        ExtendNameIndex((std::min)(n, g_nameIdxUpTo + 512));
        QueryPerformanceCounter(&b);
        if ((b.QuadPart - a.QuadPart) * 1000.0 / f.QuadPart > budgetMs) break;
    }
    if (g_nameIdxUpTo >= n) g_nameIdxDone = true;
}
bool NameIndexCurrent() { return g_nameIdxDone && g_nameIdxUpTo == NameCount(); }  // a smaller table: rebuilt (a travel)
const std::vector<std::pair<int, std::string>>& MotionNames() { return g_motionNames; }
// From the index (once built): true when it answered (found or not); false: use the walk.
bool LookupNameIndexed(const char* text, const std::string& key, FNameValue& out, bool& found) {
    if (!g_nameIdxDone) return false;
    const int n = NameCount();
    if (n < g_nameIdxUpTo) { ResetNameIndex(); return false; }
    ExtendNameIndex(n);
    auto it = g_nameIdx.find(key);
    if (it != g_nameIdx.end()) {
        if (!IEq(NameFromIndex(it->second), text)) {  // that slot was reused (BS1 10b4969: re-indexed after a load)
            g_nameIdx.erase(it);
            return false;  // the walk below finds where it is now, if anywhere
        }
        out = FNameValue{it->second, 0};
        return found = true;
    }
    found = false;
    const size_t len = key.size();
    size_t d = len;
    while (d > 0 && isdigit(static_cast<unsigned char>(key[d - 1]))) --d;
    if (d == 0 || d == len || (key[d] == '0' && d + 1 != len)) return true;
    auto b = g_nameIdx.find(key.substr(0, d));
    if (b == g_nameIdx.end()) return true;
    out = FNameValue{b->second, atoi(key.c_str() + d) + 1};
    return found = true;
}
// Found names are cached (FName entries stay where they are; a miss is not cached, the name may come later). The walk
// over every name cost ~10 ms a lookup: 9 clip names per new replica made a 10-enemy wave a 1.2 s frame (stress test).
bool LookupName(const char* text, FNameValue& out) {
    if (!text) return false;
    const bool gameThread = g_cacheThread && GetCurrentThreadId() == g_cacheThread;
    static std::unordered_map<std::string, FNameValue> cache;
    std::string key(text);
    for (auto& c : key) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    if (gameThread) {
        // BS1 (10b4969): after a LOADGAME the engine re-indexed the name table and cached indices pointed at other
        // names, so lookups by them silently failed. A hit is used only while the entry still reads as that name.
        auto it = cache.find(key);
        if (it != cache.end() && _stricmp(NameFromIndex(it->second.index).c_str(), text) == 0 && it->second.number == 0) {
            out = it->second;
            return true;
        }
        if (it != cache.end() && it->second.number == 0) cache.erase(it);
        else if (it != cache.end()) {  // a numbered name (GTO_GetCamera1): check its base
            std::string base = NameFromIndex(it->second.index);
            if (!base.empty() && _strnicmp(base.c_str(), text, base.size()) == 0) {
                out = it->second;
                return true;
            }
            cache.erase(it);
        }
    }
    // Misses are remembered with the name count of the walk: the same miss again only searches names added since (a
    // body's 9 HA_Pistol clip names, absent on most maps, were 9 full walks: 148 ms at every body spawn, 12-27 06:09).
    static std::unordered_map<std::string, int> missUpTo;
    if (gameThread) {
        bool found = false;
        if (LookupNameIndexed(text, key, out, found)) {
            if (found) cache[key] = out;
            return found;
        }
        const int n = NameCount();
        auto m = missUpTo.find(key);
        if (m != missUpTo.end() && m->second <= n) {
            const bool numbered = !key.empty() && isdigit(static_cast<unsigned char>(key.back()));
            if (!numbered) {
                for (int i = m->second; i < n; ++i)
                    if (IEq(NameFromIndex(i), text)) {
                        out = FNameValue{i, 0};
                        missUpTo.erase(m);
                        cache[key] = out;
                        return true;
                    }
                m->second = n;
                return false;
            }
            if (m->second == n) return false;
        }
        if (!LookupNameUncached(text, out)) {
            missUpTo[key] = n;
            return false;
        }
        missUpTo.erase(key);
        cache[key] = out;
        return true;
    }
    return LookupNameUncached(text, out);
}
bool LookupNameUncached(const char* text, FNameValue& out) {
    const int n = NameCount();
    for (int i = 0; i < n; ++i)
        if (IEq(NameFromIndex(i), text)) {
            out = FNameValue{i, 0};
            return true;
        }
    // "GTO_GetCamera1" is the name GTO_GetCamera with number 2 (FName numbers are stored +1); no leading zero.
    const size_t len = strlen(text);
    size_t d = len;
    while (d > 0 && isdigit(static_cast<unsigned char>(text[d - 1]))) --d;
    if (d == 0 || d == len || (text[d] == '0' && d + 1 != len)) return false;
    const std::string base(text, d);
    for (int i = 0; i < n; ++i)
        if (IEq(NameFromIndex(i), base.c_str())) {
            out = FNameValue{i, atoi(text + d) + 1};
            return true;
        }
    return false;
}
std::string NameAt(int32_t idx) { return NameFromIndex(idx); }
int NameTableCount() { return NameCount(); }
std::vector<std::pair<int, std::string>> FindNames(const char* sub, size_t max) {
    std::vector<std::pair<int, std::string>> r;
    std::string lsub(sub);
    for (auto& c : lsub) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    const int n = NameCount();
    for (int i = 0; i < n && r.size() < max; ++i) {
        std::string t = NameFromIndex(i), lt = t;
        for (auto& c : lt) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        if (lt.find(lsub) != std::string::npos) r.emplace_back(i, t);
    }
    return r;
}
std::string ObjectPathOf(const void* o) { return ObjectPath(o); }
void WatchEvents(void* obj) {
    if (!obj) return;
    for (int i = 0; i < kWatchSlots; ++i) if (g_watchObj[i] == obj) return;
    for (int i = 0; i < kWatchSlots; ++i)
        if (!g_watchObj[i]) {
            g_watchPos[i] = 0;
            memset(g_watchRing[i], 0, sizeof(g_watchRing[i]));
            g_watchObj[i] = obj;
            ++g_watchCount;
            return;
        }
    static int next = 0;  // all slots taken (bodies of a level left behind): the oldest watch goes
    const int i = next++ % kWatchSlots;
    g_watchPos[i] = 0;
    memset(g_watchRing[i], 0, sizeof(g_watchRing[i]));
    g_watchObj[i] = obj;
}
void SetNoFallFilter(bool (*keep)(void* obj)) { g_noFallFilter = keep; }
void SetNoFall(void* obj, bool on) {
    if (!obj) return;
    for (int i = 0; i < kNoFallSlots; ++i)
        if (g_noFallObj[i] == obj) {
            if (!on) g_noFallObj[i] = nullptr, --g_noFallCount;
            return;
        }
    if (!on) return;
    for (int i = 0; i < kNoFallSlots; ++i)
        if (!g_noFallObj[i]) {
            g_noFallObj[i] = obj, ++g_noFallCount;
            return;
        }
    static int next = 0;  // all taken (bodies of a level left behind): the oldest goes
    g_noFallObj[next++ % kNoFallSlots] = obj;
}
void ClearWatchesAndNoFall() {
    for (int i = 0; i < kNoFallSlots; ++i) g_noFallObj[i] = nullptr;
    g_noFallCount = 0;
    for (int i = 0; i < kWatchSlots; ++i) g_watchObj[i] = nullptr;
    g_watchCount = 0;
}
// The watched object's last events, oldest first ("Func <- Outer on OuterObj <- Outer2"), and the watch ends.
std::string UnwatchEvents(void* obj) {
    std::string s;
    for (int i = 0; i < kWatchSlots; ++i) {
        if (g_watchObj[i] != obj || !obj) continue;
        g_watchObj[i] = nullptr;
        --g_watchCount;
        const DWORD now = GetTickCount();
        const int n = (std::min)(g_watchPos[i], kWatchRing);
        for (int k = g_watchPos[i] - n; k < g_watchPos[i]; ++k) {
            const WatchRec& r = g_watchRing[i][k % kWatchRing];
            if (!r.func) continue;
            char t[24];
            snprintf(t, sizeof(t), " | -%ums ", static_cast<unsigned>(now - r.ms));
            s += t + ObjectName(r.func);
            if (r.outFunc1) s += " <- " + ObjectName(r.outFunc1) + " on " + (r.outObj1 ? ObjectName(r.outObj1) : std::string("-"));
            if (r.outFunc2) s += " <- " + ObjectName(r.outFunc2);
            if (r.section) s += std::string(" [mod ") + r.section + "]";
        }
    }
    return s;
}
void StartEventTrace(unsigned seconds) {
    g_traceSeen.clear();
    g_traceUntil = GetTickCount() + seconds * 1000u;
    Log("trace: logging new ProcessEvent functions for %u s", seconds);
}
void RegisterEventHook(const char* functionPath, void (*cb)(void* obj, void* parms), bool before) {
    g_eventHooks.push_back(EventHook{functionPath, cb, before});
    g_eventFuncs.clear();
    Log("event hook: registered %s", functionPath);
}
std::string NameEntryText(const FNameValue& n) {
    if (n.index <= 0) return std::string();
    return n.number > 0 ? NameFromIndex(n.index) + std::to_string(n.number - 1) : NameFromIndex(n.index);
}
// ---- hang watchdog ----------------------------------------------------------------------------------------
// No engine frame for 20 s: 20 EIP samples 100 ms apart (counted), an EBP-chain walk, the ProcessEvent nesting
// (function, object, class) and the last mod call. 60 s: a "HANG:" line for the test harness. Logs only.
namespace {
std::string HangAddrText(uintptr_t a) {
    const uintptr_t exe = ExeBase();
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&HangAddrText), &self);
    HMODULE m = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(a), &m) || !m)
        return "?";
    char b[48];
    const uintptr_t base = reinterpret_cast<uintptr_t>(m);
    if (base == exe || m == self) {
        snprintf(b, sizeof(b), "%s+0x%x", base == exe ? "exe" : "coop", static_cast<unsigned>(a - base));
        return b;
    }
    wchar_t w[MAX_PATH] = {};
    GetModuleFileNameW(m, w, MAX_PATH);
    const wchar_t* f = wcsrchr(w, L'\\');
    f = f ? f + 1 : w;
    char nb[40] = {};
    WideCharToMultiByte(CP_UTF8, 0, f, -1, nb, sizeof(nb) - 1, nullptr, nullptr);
    char b2[64];
    snprintf(b2, sizeof(b2), "%s+0x%x", nb, static_cast<unsigned>(a - base));
    return b2;
}
void HangNameInto(void* o, char* out, size_t n, bool cls) {
    const std::string t = cls ? ClassName(o) : ObjectPath(o);
    snprintf(out, n, "%s", t.c_str());
}
bool HangNameSafe(void* o, char* b, size_t n, bool cls) {
    __try {
        HangNameInto(o, b, n, cls);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
std::string HangName(void* o, bool cls = false) {
    if (!o) return "-";
    char b[160] = {};
    return HangNameSafe(o, b, sizeof(b), cls) ? std::string(b) : std::string("?");
}
// Raw addresses are taken while the thread is suspended and named only after it runs again: naming takes the loader
// lock (GetModuleHandleEx), which a suspended thread may hold.
void HangCapture(HANDLE th, uintptr_t& eip, uintptr_t* frames, int maxFrames, int& nFrames) {
    eip = 0;
    nFrames = 0;
    CONTEXT ctx{};
    ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    if (!GetThreadContext(th, &ctx)) return;
    eip = ctx.Eip;
    uintptr_t fp = ctx.Ebp;
    for (int f = 0; f < maxFrames && fp; ++f) {
        uintptr_t fr[2] = {};
        if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(fp), fr, sizeof(fr), nullptr)) break;
        frames[nFrames++] = fr[1];
        if (fr[0] <= fp) break;
        fp = fr[0];
    }
}
// Every other thread of this process whose stack touches the game or the mod (BS1 edb941e): a game thread parked in
// a lock wait shows who holds it.
void HangOtherThreads() {
    const DWORD me = GetCurrentThreadId(), pid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    THREADENTRY32 te{sizeof(te)};
    int total = 0, shown = 0;
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == me || te.th32ThreadID == g_gameThreadId) continue;
        ++total;
        HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, te.th32ThreadID);
        if (!h) continue;
        uintptr_t eip = 0, fr[12] = {};
        int n = 0;
        if (SuspendThread(h) != static_cast<DWORD>(-1)) {
            HangCapture(h, eip, fr, 12, n);
            ResumeThread(h);
        }
        CloseHandle(h);
        std::string all = HangAddrText(eip), chain;
        for (int i = 0; i < n; ++i) chain += " " + HangAddrText(fr[i]);
        all += chain;
        if (shown < 12 && (all.find("exe+") != std::string::npos || all.find("coop+") != std::string::npos)) {
            ++shown;
            Log("hang: thread %lu eip %s | chain:%s", te.th32ThreadID, HangAddrText(eip).c_str(), chain.c_str());
        }
    }
    CloseHandle(snap);
    Log("hang: %d other thread(s), %d shown (stack touches the game or the mod)", total, shown);
}
void HangSample(HANDLE th) {
    std::map<std::string, int> eips;
    std::string chain;
    uintptr_t eipRaw[20] = {}, fr0[16] = {};
    int n0 = 0, got = 0;
    for (int i = 0; i < 20; ++i) {
        if (SuspendThread(th) == static_cast<DWORD>(-1)) return;
        uintptr_t fr[16];
        int n = 0;
        HangCapture(th, eipRaw[got], fr, i == 0 ? 16 : 0, n);
        ResumeThread(th);
        if (i == 0) memcpy(fr0, fr, sizeof(fr)), n0 = n;
        ++got;
        Sleep(100);
    }
    for (int i = 0; i < got; ++i) ++eips[HangAddrText(eipRaw[i])];
    for (int i = 0; i < n0; ++i) chain += " " + HangAddrText(fr0[i]);
    std::string hist;
    for (auto& kv : eips) hist += " " + kv.first + " x" + std::to_string(kv.second);
    Log("hang: EIP samples (20 over 2 s):%s | EBP chain:%s", hist.c_str(), chain.empty() ? " -" : chain.c_str());
    const int top = g_peTop;
    Log("hang: ProcessEvent depth %d (innermost first):", top);
    for (int i = (std::min)(top, kPeStackMax) - 1, k = 0; i >= 0 && k < 8; --i, ++k)
        Log("hang:   %s on %s (%s)", HangName(g_peStackFunc[i]).c_str(), HangName(g_peStackObj[i]).c_str(),
            HangName(g_peStackObj[i], true).c_str());
    Log("hang: last mod call %s on %s; mod section %s", HangName(g_lastCallFunc).c_str(), HangName(g_lastCallObj).c_str(),
        g_modSection ? g_modSection : "-");
    HangOtherThreads();
}
DWORD WINAPI HangWatchThread(LPVOID) {
    g_logNoWaitTid = GetCurrentThreadId();
    LONG last = -1;
    int still = 0;
    for (;;) {
        Sleep(1000);
        const LONG f = g_frameCount;
        if (f != last) {
            if (still >= 20) Log("hang: frames again after %d s", still);
            last = f, still = 0;
            continue;
        }
        ++still;
        if (still == 20 || still == 45) {
            Log("hang: no engine frame for %d s", still);
            if (HANDLE th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, g_gameThreadId)) {
                HangSample(th);
                CloseHandle(th);
            }
        }
        if (still == 60) Log("HANG: game thread stuck 60 s without a frame; the test harness relaunches from the last save");
    }
}
}  // namespace
void StartHangWatch() {
    static bool started = false;
    if (started) return;
    started = true;
    if (HANDLE t = CreateThread(nullptr, 0, HangWatchThread, nullptr, 0, nullptr)) CloseHandle(t);
}

// An actor of ours removed the way the game removes one: its weapons first, each by script Destroy (Destroyed() detaches
// its attachments, effects and emitters), then the actor; the native DestroyActor only when the script refuses.
// A replica's SMG weapon left behind by a native DestroyActor of the replica kept firing emitters whose owner was freed,
// and the guest crashed at exe+0xa3dcf8 (a node removing itself from its freed parent's list; RedLight 12:36, 12:46).
static bool SafeWriteZero(uintptr_t addr) {
    __try {
        *reinterpret_cast<uintptr_t*>(addr) = 0;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
static bool ScriptDestroy(void* a) {
    if (!a || !ActorLive(a)) return true;
    NoteModDestroy(a, "script Destroy");
    // A ShockAI's squad commander is shut down first, while its AI is whole, as the game's own OnKilled does
    // (DestroyCommander, then CleanupAI). The put-away below takes the AI apart (controller unpossessed, DisableAI); a
    // later OnKilled / Destroyed of that pawn then ran DestroyCommander over freed action nodes: host crash 12-31 08:11,
    // Ghetto escort (Horde waves), a level Brute 280 ms after a knockback plasmid hit, exe+0xa3dcf8 under
    // ShockAI.DestroyCommander with its CommanderGoal on the stack. The native (exe+0x92e160) is null-safe: it shuts the
    // goal down, drops its reference and clears the pawn's commander (+0xa30), so the game's later calls do nothing.
    if (IsA(a, "Pawn") && FunctionParmsSize(a, L"DestroyCommander") == 0) {
        constexpr uintptr_t kCommanderNative = 0xa30;  // AShockAI's commander, as execDestroyCommander reads it
        uintptr_t before = 0, after = 0;
        SafeRead(reinterpret_cast<uintptr_t>(a) + kCommanderNative, before);
        bool stop = false, cmd = false;
        if (before && AiWasDisabled(a)) {
            // Its AI was disabled earlier (a frozen replica): the goal's tree is torn, and shutting it down faulted. The
            // goal is let go instead (left to the level's unload), so the game's own DestroyCommander finds none.
            const bool cleared = SafeWriteZero(reinterpret_cast<uintptr_t>(a) + kCommanderNative);
            static unsigned saidOff = 0;
            if (++saidOff <= 5 || saidOff % 50 == 0)
                Log("destroy: %s: its AI was disabled earlier: squad commander %s let go, not shut down (%d; %u so far)",
                    ObjectPath(a).c_str(), ObjectPath(reinterpret_cast<void*>(before)).c_str(), cleared, saidOff);
            before = 0;
        }
        if (before) {
            stop = FunctionParmsSize(a, L"StopAnyWeaponAction") == 0 && CallFunction(a, L"StopAnyWeaponAction");
            cmd = CallFunction(a, L"DestroyCommander");
            SafeRead(reinterpret_cast<uintptr_t>(a) + kCommanderNative, after);
        }
        static unsigned said = 0;
        if (before && (++said <= 8 || said % 50 == 0))
            Log("destroy: %s: its squad commander %s shut down first (DestroyCommander %d -> %s, weapon action stopped %d; "
                "Commander property @%#x; %u so far)", ObjectPath(a).c_str(), ObjectPath(reinterpret_cast<void*>(before)).c_str(),
                cmd, after ? "still set" : "cleared", stop, FindPropertyOffset(a, "Commander"), said);
    }
    uint8_t parms[16] = {};
    CallFunction(a, L"Destroy", parms, sizeof(parms));
    if (GetBoolProp(a, "bDeleteMe") == 1 || GetBoolProp(a, "bPendingDelete") == 1) return true;
    // A pawn the script would not destroy is put away instead (hidden, no collision, no physics, never live for the mod
    // again): the native DestroyActor of a splicer with a CommanderGoal faulted in ShockAI.DestroyCommander
    // (exe+0xa3dcf8: Horde 12-24, RedlightChurch Horde 12-27 18:55, a replica the host's roster dropped).
    if (IsA(a, "Pawn")) {
        // Its AI off too: a put-away FFA bot kept its controller, whose attack action ran on the hidden pawn with its
        // weapons gone, ~25 times a second (RedlightChurch FFA 12-28 01:50: HumanAggressorPistolAttackAction0 read the
        // freed ForwardMeleeWeapon, then GetUpdatedDestination faulted at exe+0xadbb20 and the host crashed).
        const int offC = FindPropertyOffset(a, "Controller");
        if (void* c = offC >= 0 ? *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(a) + offC) : nullptr) {
            const std::string cn = ClassName(c);
            if (cn != "AIController" && cn != "ScriptedController" && cn != "Controller") {
                const FVector l = ActorLocation(a);
                Log("destroy: %s's AI (%s) made inert before it is put away -> %d", ObjectPath(a).c_str(), cn.c_str(),
                    MakePawnInert(a, l, FRotator{0, 0, 0}));
            }
        }
        SetBoolProp(a, "bHidden", true);
        ActorSetCollision(a, false, false);
        ActorSetPhysics(a, 0);
        uint8_t lod[4] = {0, 0, 0, 0};  // its AI turned down (as a frozen replica's)
        if (FunctionParmsSize(a, L"setAILOD") == 4) CallFunction(a, L"setAILOD", lod, sizeof(lod));
        int32_t vis = 0;
        if (FunctionParmsSize(a, L"SetVisionState") == 4) CallFunction(a, L"SetVisionState", &vis, sizeof(vis));
        // Its own brain off as well: a ShockAI plans from its CharacterAI resource, not from the controller made inert
        // above, and a put-away Horde MeleeThug's attack action kept running ~1/s with its weapons gone once a gather
        // ambush gave it a target (round 19: all 85 fires of the AI weapon-use guard, exe+0x9d01e0, on a guest).
        const bool off = FunctionParmsSize(a, L"DisableAI") == 0 && CallFunction(a, L"DisableAI");
        if (off) NoteAiDisabled(a);
        // ... and no damage reactions: fire or splash at its spot still reached it (round 19: the last 20 guard fires came
        // in the 2 s of a gather start, burning oil on the floor), and a damage event starts an attack action by itself.
        if (FindPropertyOffset(a, "bIsVulnerable") >= 0) SetBoolProp(a, "bIsVulnerable", false);
        if (FindPropertyOffset(a, "bInvulnerableBody") >= 0) SetBoolProp(a, "bInvulnerableBody", true);
        // ... and out of its squad's plans: its CommanderGoal is shared with the squad, whose commander still picked attack
        // actions for this member (round 19 rerun: 45 more guard fires on a put-away MeleeThug, every ~3 s). The
        // commander skips members that are not alive: Health 0, set directly (no TakeDamage, so no death code runs).
        if (const int offHp = CheckedPropOffset(a, "Health", "FloatProperty", 4); offHp >= 0)
            *reinterpret_cast<float*>(reinterpret_cast<uintptr_t>(a) + offHp) = 0.f;
        NoteBrokenActor(a);
        Log("destroy: %s refused its script Destroy: put away (hidden, no collision, AI disabled %d), not destroyed natively",
            ObjectPath(a).c_str(), off);
        return false;
    }
    return DestroyActor(a);
}
// The Holdables an actor holds or owns, without a fresh walk of all GObjects (~6 ms: Horde's round end removed 12
// enemies in one frame, 70 ms): the cached index (at most ~1 s old) plus the actor's own weapon references, which hold
// a weapon given since.
std::vector<void*> HeldBy(void* a) {
    std::vector<void*> out;
    if (!a) return out;
    for (void* w : FindObjectsOfClass("Holdable", nullptr, 2000))
        if (ActorLive(w) && (GetObjectProp(w, "Holder") == a || GetObjectProp(w, "Owner") == a)) out.push_back(w);
    for (const char* prop : {"CrtWeapon", "Weapon", "PendingWeapon"}) {
        if (FindPropertyOffset(a, prop) < 0) continue;
        void* w = GetObjectProp(a, prop);
        if (w && ActorLive(w) && std::find(out.begin(), out.end(), w) == out.end() && IsA(w, "Holdable")) out.push_back(w);
    }
    return out;
}
int DestroyActorClean(void* a) {
    if (!a || !ActorLive(a)) return 0;
    int weapons = 0;
    for (void* w : HeldBy(a))
        if (ActorLive(w) && (GetObjectProp(w, "Holder") == a || GetObjectProp(w, "Owner") == a)) ScriptDestroy(w), ++weapons;
    ScriptDestroy(a);
    return weapons;
}
unsigned EngineCacheGen() { return CacheGenNow(); }
void ForgetEngineCaches() {
    BumpCacheGen();
    InvalidateScanIndex();
}

}  // namespace coop

namespace coop {
// !fnrefs: the objects (properties, functions, classes, names aside) a script function's bytecode refers to. The
// UStruct Script TArray is found by shape (data pointer, Num <= Max, Num < 64k) in the struct's first 0x100 bytes, after
// Children; every 4-byte value in the bytecode that is a live UObject is listed once, in order. For RE on test copies.
std::string DescribeFunctionRefs(void* obj, const wchar_t* fn) {
    const uintptr_t f = reinterpret_cast<uintptr_t>(FindFunctionObject(obj, fn));
    if (!f) return "(no such function)";
    std::string out;
    char buf[96];
    for (int off = g_kStructChildren + 4; off < 0xA0; off += 4) {
        uintptr_t data = 0;
        int32_t num = 0, max = 0;
        if (!SafeRead(f + off, data) || !SafeRead(f + off + 4, num) || !SafeRead(f + off + 8, max)) continue;
        if (data < 0x10000 || num < 4 || num > 65536 || max < num || max > 65536) continue;
        uint8_t probe = 0;
        if (!SafeRead(data, probe) || !SafeRead(data + num - 1, probe)) continue;
        snprintf(buf, sizeof(buf), "script@0x%x (%d bytes):", off, num);
        out += buf;
        for (int i = 0; i < num && i < 96; ++i) {
            uint8_t b = 0;
            SafeRead(data + i, b);
            snprintf(buf, sizeof(buf), "%02x", b);
            out += buf;
        }
        uint32_t flags = 0;
        SafeRead(f + kFuncFlags, flags);
        snprintf(buf, sizeof(buf), " fn %s flags %x", ObjectPath(reinterpret_cast<void*>(f)).c_str(), flags);
        out += buf;
        // 0x1B VirtualFunction / 0x1C-0x1D-like FName operands: the names after each 0x1B (index, number)
        for (int i = 0; i + 9 <= num; ++i) {
            uint8_t op = 0;
            int32_t idx = 0;
            if (!SafeRead(data + i, op) || op != 0x1B || !SafeRead(data + i + 1, idx)) continue;
            const std::string nm = NameFromIndex(idx);
            if (nm == "?" || nm.empty()) continue;
            out += " {vf " + nm + "}";
        }
        std::vector<uintptr_t> seen;
        for (int i = 0; i + 4 <= num; ++i) {
            uintptr_t v = 0;
            if (!SafeRead(data + i, v) || v < 0x10000 || !ObjectInGObjects(reinterpret_cast<void*>(v))) continue;
            if (std::find(seen.begin(), seen.end(), v) != seen.end()) continue;
            seen.push_back(v);
            out += " [" + ClassName(reinterpret_cast<void*>(v)) + " " + ObjectPath(reinterpret_cast<void*>(v)) + "]";
            i += 3;
        }
        out += " ;";
    }
    return out.empty() ? "(no script array found)" : out;
}
}  // namespace coop

// ---- frame-cost scopes (perf.h) --------------------------------------------------------------------------------------
#include "perf.h"
namespace coop::perf {
namespace {
struct Stat { double max = 0, total = 0; unsigned n = 0; };
std::map<const char*, Stat> g_scopes;
std::mutex g_scopeMx;
}
void Record(const char* name, double ms) {
    std::lock_guard<std::mutex> l(g_scopeMx);
    Stat& s = g_scopes[name];
    s.total += ms, ++s.n;
    if (ms > s.max) s.max = ms;
}
void LogSlowScopes() {
    std::vector<std::pair<const char*, Stat>> v;
    {
        std::lock_guard<std::mutex> l(g_scopeMx);
        v.assign(g_scopes.begin(), g_scopes.end());
        g_scopes.clear();
    }
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second.max > b.second.max; });
    if (v.empty() || v[0].second.max < 3.0) return;
    std::string s;
    for (size_t i = 0; i < v.size() && i < 8; ++i) {
        char b[128];
        snprintf(b, sizeof(b), " %s max %.1f ms (%u calls, %.0f ms)", v[i].first, v[i].second.max, v[i].second.n, v[i].second.total);
        s += b;
    }
    Log("perf: slowest scopes in 30 s:%s", s.c_str());
}
}  // namespace coop::perf

namespace coop {
// The class's default object (UClass::Defaults, a TArray<BYTE> of PropertiesSize bytes that holds a whole object image,
// its Class field included): the context the game's `Class.static.F()` calls run on. Found by shape, not by a fixed
// offset: the first TArray in the class whose count is the class's PropertiesSize and whose data names this class.
void* ClassDefaultObject(void* clsp) {
    const uintptr_t cls = reinterpret_cast<uintptr_t>(clsp);
    if (!cls) return nullptr;
    const int n = RawPropsSize(cls);
    if (n <= static_cast<int>(kObjClass) || n > 0x10000) return nullptr;
    for (uintptr_t off = kStructSuper; off < 0x600; off += sizeof(uintptr_t)) {
        uintptr_t data = 0;
        int32_t num = 0, max = 0;
        if (!SafeRead(cls + off, data) || !SafeRead(cls + off + sizeof(uintptr_t), num) ||
            !SafeRead(cls + off + sizeof(uintptr_t) + 4, max))
            continue;
        if (!data || num != n || max < num) continue;
        if (Ptr(data + kObjClass) == cls) return reinterpret_cast<void*>(data);
    }
    return nullptr;
}
}  // namespace coop
