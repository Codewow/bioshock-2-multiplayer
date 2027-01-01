// Remote-player bodies ("puppets"). Ported from the BioShock 1 mod (BioShockCoop/src/puppets.cpp),
// trimmed: a puppet is a Splicer pawn spawned from a class cooked into the current map, with its AI
// controller replaced by an inert one, physics and blocking collision off, and no local damage. It
// is moved to the remote player's synced position every frame.
//
// Body choice (docs/architecture.md): the user's co-op design uses Splicer bodies with name tags.
// Subject Delta is a Big Daddy, and Education also cooks SpawnedBouncer, so [Puppet] Body= in
// coop.ini can name any loaded class (e.g. SpawnedBouncer) to try a Big Daddy body instead.
#include "puppets.h"
#include "perf.h"

#include <windows.h>
#include <MinHook.h>
#include <cmath>
#include <cstring>
#include <initializer_list>
#include <map>
#include <string>
#include <vector>

#include "config.h"
#include "engine.h"
#include "log.h"
#include "modewire.h"
#include "wire_policy.h"

namespace coop {
bool SetPuppetMesh(void* actor, void* mesh);
namespace {
// Animation states: 0 idle, 1-4 walk F/B/L/R, 5-8 run F/B/L/R.
constexpr int kAnimStates = 9;
struct Puppet {
    void* actor = nullptr;
    std::string map;
    FVector pos{};       // smoothed position we last placed the body at
    DWORD failMs = 0;    // last failed spawn (retry after 5 s)
    DWORD spawnMs = 0;   // when the current body was spawned
    int quickLosses = 0; // bodies lost within 2 s of their spawn, in a row
    DWORD holdMs = 5000; // wait after failMs
    FNameValue clips[kAnimStates];
    bool clipOk[kAnimStates] = {};
    int anim = -1, animHandle = 0;
    int rateHandle = 0;  // the clip handle lastRate was set on
    float lastRate = -1.f;
    FVector lastPos{};
    FVector vel{};       // smoothed 2D velocity of the body (uu/s)
    int form = 0;        // 0 splicer, 1 Little Sister (the player is in Little Sister mode)
    int formWanted = 0;
    void* splicerMesh = nullptr;  // the body's own mesh, put back when the form goes back to 0
    void* rider = nullptr;        // a Little Sister body on its back (the player carries an adopted sister)
    DWORD riderFailMs = 0;        // no rider until riderHoldMs after this (a failed spawn, or one the game took away)
    DWORD riderHoldMs = 5000;
    DWORD riderSpawnMs = 0;
    int riderQuickLosses = 0;     // riders lost right after their spawn, in a row (wire::RiderRespawnHoldMs)
    // Fallback clip searches still to run (spread over frames, a few ms each): slot and name parts.
    struct ClipJob { int slot; std::vector<std::string> parts; size_t idx = 0; };
    std::vector<ClipJob> clipJobs;
    std::string clipKey;          // the memo key the finished search is stored under ("" for the sister form)
    bool clipSetupWait = false;   // clip setup waits for the name index (StepClipSearch)
    bool parked = false;          // the player is down: body hidden and perceived as nothing, kept for the revive
    DWORD meshRetryMs = 0;        // a body spawned without a mesh (none loaded yet): next fallback mesh try
    int meshTries = 0;
};
std::map<uint8_t, Puppet> g_puppets;
std::string g_lastMap;
bool g_optNoLod = false, g_optNoVision = false;
bool g_enabled = true;

// Splicer classes in order of preference (Education cooks all of these; other maps cook subsets).
const char* const kBodies[] = {
    "SpawnedHumanAggressorPistol", "SpawnedHumanAggressorSMG", "SpawnedMeleeThug",
    "SpawnedMeleeThugWrench",      "SpawnedMeleeThugClub",     "SpawnedMeleeThugBaton",
};

std::map<std::string, void*> g_classCache;  // per level
void* CachedClass(const char* name) {
    auto it = g_classCache.find(name);
    if (it != g_classCache.end()) {
        // A class found while a level was loading can be freed and its memory reused (Ghetto after a sync
        // load: "spawn of Ghetto.CashRegister_Container8.Container14"). Re-check the path every time.
        if (!it->second || ObjectPath(it->second) == std::string("ShockAIClasses.") + name) return it->second;
        Log("puppet: cached class %s is now %s; looking it up again", name, ObjectPath(it->second).c_str());
    }
    void* c = FindLoadedClass(name);
    if (c && ObjectPath(c) != std::string("ShockAIClasses.") + name) c = nullptr;
    g_classCache[name] = c;
    return c;
}

void* PickBodyClass() {
    const std::string& want = Cfg().puppetBody;
    if (!want.empty()) {
        if (void* c = CachedClass(want.c_str())) return c;
    }
    // The preferred classes from one query of the object index: CachedClass's walk for each class this map lacks
    // (FindLoadedClass walks every object on a miss, ~15 ms) was most of a body spawn after a level change.
    {
        PERF_SCOPE("puppets.spawn.class");
        std::map<std::string, void*> loaded;
        for (void* c : FindObjectsOfClass("Class", "Spawned", 400)) {
            const std::string path = ObjectPath(c);
            if (path.compare(0, 15, "ShockAIClasses.") == 0) loaded.emplace(path.substr(15), c);
        }
        for (const char* n : kBodies) {
            auto it = loaded.find(n);
            if (it != loaded.end()) return it->second;
        }
    }
    for (const char* n : kBodies)
        if (void* c = CachedClass(n)) return c;
    // Any other Splicer class cooked into this map.
    for (void* c : FindObjectsOfClass("Class", "SpawnedHumanAggressor", 20))
        if (ObjectPath(c).find("ShockAIClasses.") == 0) return c;
    for (void* c : FindObjectsOfClass("Class", "SpawnedMeleeThug", 20))
        if (ObjectPath(c).find("ShockAIClasses.") == 0) return c;
    return nullptr;
}

void* ActorController(void* pawn) {
    int off = FindPropertyOffset(pawn, "Controller");
    return off >= 0 ? *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(pawn) + off) : nullptr;
}

// DestroyActor skips the script cleanup (squads, commander goals...): references left behind dangle once
// GC frees the actor, and the next save crashed on them. Clear them right away.
void DestroyRaw(void* a) {
    // Its weapons first: left behind, they kept Owner/Holder pointing at the freed body (2026-12-23: orphaned
    // HumanAggressorPistol*Weapon actors after puppet respawns; the save and later ticks read them).
    int weapons = 0;
    for (void* w : HeldBy(a)) {
        {
            // Script Destroy first (detaches its effects and emitters; exe+0xa3dcf8), native only as the fallback.
            uint8_t wp[16] = {};
            CallFunction(w, L"Destroy", wp, sizeof(wp));
            if (GetBoolProp(w, "bDeleteMe") != 1 && GetBoolProp(w, "bPendingDelete") != 1) DestroyActor(w);
            ++weapons;
        }
    }
    if (weapons) Log("puppet: %d weapon(s) of %p destroyed with it", weapons, a);
    // Script Destroy first: it runs the game's own Destroyed() cleanup (AI resources, squads). The
    // native DestroyActor is only the fallback when the script refuses.
    uint8_t parms[16] = {};
    NoteModDestroy(a, "puppet body script Destroy");
    const bool ok = CallFunction(a, L"Destroy", parms, sizeof(parms));
    const bool gone = GetBoolProp(a, "bDeleteMe") == 1 || GetBoolProp(a, "bPendingDelete") == 1;
    if (!gone) DestroyActor(a);
    Log("puppet: destroyed %s %p (script Destroy %d%s)", ClassName(a).c_str(), a, ok, gone ? "" : ", native fallback");
    // No reference scrub here: clearing the Owner/Instigator of the body's own weapon, footsteps and sounds
    // crashed the host on its next tick (17:08:02, exe+0x4f6073). Freed references are cleared before each
    // save instead (SanitizeDanglingRefs).
}

// --- Perception: enemies see a body as a player (BS1 ai.cpp section 1) --------------------------
// Hostility predicates read virtual "what am I" functions on the TARGET. Each body gets a private copy
// of its class vtable with these slots replaced (slots read from the exec natives, see
// docs/architecture.md): ShouldPerceiveAsPlayer 1, ShouldPerceiveAsAggressor/Gatherer/Protector 0,
// IsAggressor 0, IsEnemy(T) 0 (the body itself never targets). IsPlayer (+0x144) stays 0: code that
// sees IsPlayer()==1 casts to ShockPlayer.
// Vtable length: entries are counted while they point into the exe's code (the next object in .rdata
// is not code). A fixed size was too short once (slot 0x624 was called on a body -> null call).
size_t VtableBytes(void** vt) {
    static uintptr_t lo = 0, hi = 0;
    if (!lo) {
        auto* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
        auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
        auto* sec = IMAGE_FIRST_SECTION(nt);
        for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i)
            if (sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE) {
                lo = reinterpret_cast<uintptr_t>(base) + sec[i].VirtualAddress;
                hi = lo + sec[i].Misc.VirtualSize;
                break;
            }
    }
    size_t n = 0;
    while (n < 4096) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(vt + n, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) break;
        const uintptr_t f = reinterpret_cast<uintptr_t>(vt[n]);
        if (f < lo || f >= hi) break;
        ++n;
    }
    return n * 4;
}
constexpr unsigned kSlotIsAggressor = 0x4b8, kSlotPerceivePlayer = 0x4e0, kSlotPerceiveGatherer = 0x4e4,
                   kSlotPerceiveAggressor = 0x4e8, kSlotPerceiveProtector = 0x4ec, kSlotIsEnemy = 0x4f0;
int __fastcall VRet1(void*, void*) { return 1; }
int __fastcall VRet0(void*, void*) { return 0; }
int __fastcall VRet0Arg(void*, void*, void*) { return 0; }
std::map<void*, void**> g_origVtbl;  // body -> its class vtable
std::map<void*, void**> g_copyVtbl;  // body -> our private copy
bool g_perceptionOn = true;
void PatchPerception(void* pawn, bool asPlayer = true) {
    if (!g_perceptionOn) return;
    void** orig = *static_cast<void***>(pawn);
    const size_t kVtblCopyBytes = VtableBytes(orig);
    if (kVtblCopyBytes <= kSlotIsEnemy) {
        Log("puppet: vtable %p only 0x%x bytes; perception patch skipped", orig, (unsigned)kVtblCopyBytes);
        return;
    }
    void** copy = static_cast<void**>(VirtualAlloc(nullptr, kVtblCopyBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!copy) return;
    memcpy(copy, orig, kVtblCopyBytes);
    copy[kSlotPerceivePlayer / 4] = reinterpret_cast<void*>(asPlayer ? &VRet1 : &VRet0);
    copy[kSlotPerceiveAggressor / 4] = reinterpret_cast<void*>(&VRet0);
    copy[kSlotPerceiveGatherer / 4] = reinterpret_cast<void*>(&VRet0);
    copy[kSlotPerceiveProtector / 4] = reinterpret_cast<void*>(&VRet0);
    copy[kSlotIsAggressor / 4] = reinterpret_cast<void*>(&VRet0);
    copy[kSlotIsEnemy / 4] = reinterpret_cast<void*>(&VRet0Arg);
    *static_cast<void***>(pawn) = copy;
    g_origVtbl[pawn] = orig;
    g_copyVtbl[pawn] = copy;
    Log("puppet: body %p is perceived as a player (vtable copy %p of %p, 0x%x bytes)", pawn, copy, orig,
        (unsigned)kVtblCopyBytes);
}
void UnpatchPerception(void* pawn) {
    auto it = g_origVtbl.find(pawn);
    if (it == g_origVtbl.end()) return;
    if (ActorLive(pawn)) *static_cast<void***>(pawn) = it->second;  // the copy is leaked (a few KB per body)
    g_origVtbl.erase(it);
    g_copyVtbl.erase(pawn);
}
// Still the body this copy spawned: live and still on our vtable copy. A body the game freed can have its address
// reused at once: Gulag 07:12:29 a body's address held a SoundInstance 21 s after the spawn. The respawn path wrote
// its Health, "destroyed SoundInstance 7D250000 (script Destroy 1, native fallback)", and the guest crashed 0.26 s
// later at exe+0x321ef0 (writing 0). Such an object is never written to or destroyed: the body is only forgotten.
bool StillOurBody(void* a) {
    if (!a || !ActorLive(a)) return false;
    auto vt = g_copyVtbl.find(a);
    return vt == g_copyVtbl.end() ? IsA(a, "Pawn") : *static_cast<void***>(a) == vt->second;
}
// The body's vtable copy answers "a player" (asPlayer) or nothing at all.
void SetBodyPerception(void* a, bool asPlayer) {
    auto it = g_copyVtbl.find(a);
    if (it == g_copyVtbl.end() || *static_cast<void***>(a) != it->second) return;
    it->second[kSlotPerceivePlayer / 4] = reinterpret_cast<void*>(asPlayer ? &VRet1 : &VRet0);
}
void ForgetBody(void* a) {
    Log("puppet: %p is no longer our body (%s): forgotten, left alone", a, ActorLive(a) ? ClassName(a).c_str() : "freed");
    g_origVtbl.erase(a);
    g_copyVtbl.erase(a);
}

}  // namespace

// Removes a pawn's AI (controller unpossessed and destroyed, inert plain controller linked by pointer,
// setAILOD(0), SetVisionState(false)). False: no inert controller could be made (pawn untouched apart
// from the lost AI controller).
std::vector<void*> g_keptControllers;  // unpossessed AI controllers of bodies (never destroyed)
bool MakePawnInert(void* pawn, const FVector& loc, const FRotator& rot) {
    // No AI hit reactions on a body: a hit on it can start the splicer's forward-melee reaction, whose native code
    // reads ForwardMeleeWeapon (HumanAggressor, +0x1d28) without a null check (WelcomeBack FFA 12-27 23:46: the host's
    // Rivet Gun on a guest's body after Electro Bolt, c0000005 at exe+0x941667 reading 0x77C; that path is taken only
    // while bEnableForwardMeleeAttacks, bit 4 of +0x1d18, is set).
    for (const char* b : {"bEnableForwardMeleeAttacks", "bEnableBackwardMeleeAttacks", "bEnableAIAttackReactions", "bEnablePush",
                          "bEnableDodge"})
        if (FindPropertyOffset(pawn, b) >= 0) SetBoolProp(pawn, b, false);
    // Remove the AI: detach and destroy its controller.
    if (void* ctrl = ActorController(pawn)) {
        bool unp = CallFunction(ctrl, L"UnPossess");
        // Kept alive, not destroyed: its AI resource is shared with the squad's CommanderGoal, and once GC
        // freed it the next host save serialized the dangling CommanderGoal.resource and crashed
        // (2026-12-23; the script Destroy is refused for it). An unpossessed controller does nothing.
        g_keptControllers.push_back(ctrl);
        Log("puppet: AI controller %s %p UnPossess=%d, pawn controller now %p", ClassName(ctrl).c_str(), ctrl, unp,
            ActorController(pawn));
    }
    // The engine's per-tick pawn code may read Pawn.Controller without a null check: give the body an
    // inert plain controller, linked by pointer so no Possess script runs.
    void* inert = nullptr;
    int offCtrlPawn = -1;
    for (const char* cn : {"AIController", "ScriptedController", "Controller"}) {
        void* c = FindLoadedClass(cn);
        void* a = c ? SpawnActorOfClass(c, loc, rot) : nullptr;
        const int o = a ? CheckedPropOffset(a, "Pawn", "ObjectProperty", 4) : -1;
        if (a && o >= 0) {
            inert = a;
            offCtrlPawn = o;
            break;
        }
        if (a) DestroyRaw(a);
    }
    int offPawnCtrl = CheckedPropOffset(pawn, "Controller", "ObjectProperty", 4);
    if (!inert || offPawnCtrl < 0 || offCtrlPawn < 0) {
        Log("puppet: no inert controller (%p, %d, %d); removing body", inert, offPawnCtrl, offCtrlPawn);
        if (inert) DestroyRaw(inert);
        return false;
    }
    *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(pawn) + offPawnCtrl) = inert;
    *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(inert) + offCtrlPawn) = pawn;
    // AI pieces living in the pawn (BS1: setAILOD / SetVisionState; absent functions just fail).
    {
        uint8_t lod[4] = {0, 0, 0, 0};
        bool l = !g_optNoLod && CallFunction(pawn, L"setAILOD", lod, sizeof(lod));
        int32_t vis = 0;
        bool v = !g_optNoVision && CallFunction(pawn, L"SetVisionState", &vis, sizeof(vis));
        Log("puppet: inert controller %s, setAILOD(0)=%d SetVisionState(false)=%d", ClassName(inert).c_str(), l, v);
    }
    return true;
}
namespace {
// The game's aim label shows ShockAI.FriendlyName ("Pistol") over the body. Write the player's name in
// place into the string's own buffer (never a buffer of ours: the engine frees it with the actor), or
// an empty label if the name does not fit.
void SetAimLabel(void* pawn, const std::string& nm) {
    const int off = CheckedPropOffset(pawn, "FriendlyName", "StrProperty", 12);
    if (off < 0) return;
    struct FStr { wchar_t* data; int num; int max; };
    auto* fs = reinterpret_cast<FStr*>(reinterpret_cast<uintptr_t>(pawn) + off);
    if (!fs->data || fs->max <= 0) return;
    const int n = static_cast<int>(nm.size());
    if (n + 1 <= fs->max) {
        for (int i = 0; i < n; ++i) fs->data[i] = static_cast<wchar_t>(static_cast<unsigned char>(nm[i]));
        fs->data[n] = 0;
        fs->num = n + 1;
    } else {
        fs->data[0] = 0;
        fs->num = 1;
    }
    Log("puppet: aim label -> \"%ls\"", fs->data);
}
void* SpawnPuppet(const PlayerState& r) {
    void* cls = PickBodyClass();
    if (!cls) {
        Log("puppet: no Splicer class loaded in %s", CurrentMapName().c_str());
        return nullptr;
    }
    FRotator rot{0, r.rotation.Yaw, 0};
    void* pawn = nullptr;
    { PERF_SCOPE("puppets.spawn.actor"); pawn = SpawnActorOfClass(cls, r.location, rot); }
    if (pawn) WatchEvents(pawn), SetNoFall(pawn, true);  // its events, for the log line if the game takes it away
    if (!pawn) {
        Log("puppet: spawn of %s failed for player %u", ObjectPath(cls).c_str(), r.id);
        g_classCache.clear();  // look the classes up again next try
        return nullptr;
    }
    bool inert = false;
    { PERF_SCOPE("puppets.spawn.inert"); inert = MakePawnInert(pawn, r.location, rot); }
    if (!inert) {
        UnwatchEvents(pawn), SetNoFall(pawn, false);
        DestroyRaw(pawn);
        return nullptr;
    }
    // No local damage: hits on other players are their owner's business.
    if (FindPropertyOffset(pawn, "bDoNotTakeAnyDamage") >= 0)
        Log("puppet: bDoNotTakeAnyDamage -> %d", SetBoolProp(pawn, "bDoNotTakeAnyDamage", true));
    if (FindPropertyOffset(pawn, "bDoNotDieButTakeDamage") >= 0)
        Log("puppet: bDoNotDieButTakeDamage -> %d", SetBoolProp(pawn, "bDoNotDieButTakeDamage", true));
    else if (FindPropertyOffset(pawn, "bInvulnerable") >= 0)
        Log("puppet: bInvulnerable -> %d", SetBoolProp(pawn, "bInvulnerable", true));
    // Visibility: log the body's mesh and hidden state; give it a Splicer mesh if it has none.
    {
        PERF_SCOPE("puppets.spawn.mesh");
        void* mesh = GetObjectProp(pawn, "Mesh");
        const int hidden = GetBoolProp(pawn, "bHidden");
        Log("puppet: body mesh %s, bHidden %d, DrawType %d", mesh ? ObjectPath(mesh).c_str() : "(none)", hidden,
            FindPropertyOffset(pawn, "DrawType") >= 0
                ? *reinterpret_cast<uint8_t*>(reinterpret_cast<uintptr_t>(pawn) + FindPropertyOffset(pawn, "DrawType"))
                : -1);
        if (hidden == 1) Log("puppet: unhide -> %d", SetBoolProp(pawn, "bHidden", false));
        if (!mesh) {
            // Spawned AI gets its look from the spawning system, which a direct spawn skips: use a
            // Splicer mesh cooked into this map (HA_Anim.*_Mesh on Education). LS (Leadhead) first: its
            // shaders are cooked with it (LS_Shader.*, GA_ShaderBody.LS_*); CM_Mesh rendered black, as
            // only CM_Shader_Base is loaded for it.
            mesh = FallbackSplicerMesh();
            Log("puppet: gave the body mesh %s -> %d", mesh ? ObjectPath(mesh).c_str() : "(none found)",
                mesh ? SetPuppetMesh(pawn, mesh) : 0);
        }
    }
    SetAimLabel(pawn, r.name);
    // The body otherwise keeps whatever clip the AI animation state left on it, root motion included
    // (it bounced in place): hold a still pose until locomotion clips are driven (BS1 PlayState).
    ActorSetPhysics(pawn, 0);              // PHYS_None: we place it ourselves
    ActorSetCollision(pawn, true, false);  // still hittable, does not block movement
    { PERF_SCOPE("puppets.spawn.perception"); PatchPerception(pawn); }
    Log("puppet: player %u '%s' -> %s (%s) %p", r.id, r.name.c_str(), ObjectName(pawn).c_str(), ClassName(pawn).c_str(),
        pawn);
    return pawn;
}

bool PuppetAlive(void* pawn) {
    if (!ActorLive(pawn)) return false;
    // Still our body: it carries our private vtable copy (a reused address would not).
    auto vt = g_copyVtbl.find(pawn);
    if (vt != g_copyVtbl.end() && *static_cast<void***>(pawn) != vt->second) return false;
    const int offHp = FindPropertyOffset(pawn, "Health");
    if (offHp >= 0 && *reinterpret_cast<float*>(reinterpret_cast<uintptr_t>(pawn) + offHp) <= 0.f) return false;
    return true;
}

// Before a body goes: AIs drop it as a target, so nothing reads it after it is freed (the Ghetto crashes, 22:22/22:30).
void ClearAIReferences(void* body) {
    static const char* kProps[] = {"Enemy", "Target", "Focus", "MoveTarget", "LastSeenEnemy", "CombatTarget", "AttackTarget"};
    int cleared = 0;
    for (void* c : FindObjectsOfClass("Controller", "", 2000)) {
        if (!ActorLive(c)) continue;
        for (const char* prop : kProps) {
            if (FindPropertyOffset(c, prop) < 0) continue;  // absent on this class: not a mismatch
            const int off = CheckedPropOffset(c, prop, "ObjectProperty", 4);
            if (off < 0) continue;
            void*& ref = *reinterpret_cast<void**>(static_cast<uint8_t*>(c) + off);
            if (ref == body) ref = nullptr, ++cleared;
        }
    }
    Log("puppet: %d AI reference(s) to %p cleared", cleared, body);
}
// After the body's script Destroy (the game's own cleanup has run): references to it that AI objects still hold are
// cleared (2026-12-24 task: the 12-23 Brute crash, exe+0x99d2f6 <- 0x321e6d executing B0E00042, came from a freed body
// still in an enemy's lists). Fields and object arrays of AI controllers, AI pawns and ShockAI actions, goals and
// sensors. Not before the Destroy: taking the body out of the SpawningManager's and spawn zones' lists first made
// its Destroy cleanup go wrong and the host crashed 1 s later (22:37:33, exe+0xadbb27). Never the spawning
// bookkeeping, player controllers, or the body's own objects (clearing its weapon's or sounds' Owner/Instigator
// crashed the host, 17:08:02, exe+0x4f6073).
void ScrubLeftoverAIRefs(void* body) {
    const int n = ScrubObjectRefs(body, [](void* o, const void* dead) {
        if (o == dead) return false;
        void* up = o;
        for (int k = 0; up && k < 16; ++k, up = *reinterpret_cast<void**>(static_cast<uint8_t*>(up) + 0x1C))  // Outer
            if (up == dead) return false;
        if (IsA(o, "PlayerController") || IsA(o, "SpawnerBase")) return false;
        const std::string cn = ClassName(o);
        if (cn.find("Spawn") != std::string::npos) return false;
        if (!IsA(o, "BaseShockAI") && (GetObjectProp(o, "Owner") == dead || GetObjectProp(o, "Instigator") == dead)) return false;
        if (IsA(o, "Controller") || IsA(o, "BaseShockAI")) return true;
        void* cls = *reinterpret_cast<void**>(static_cast<uint8_t*>(o) + 0x30);
        return ObjectPath(cls).compare(0, 8, "ShockAI.") == 0;
    });
    Log("puppet: %d leftover AI reference(s) to destroyed body %p cleared", n, body);
}
// A body's inert controller is linked by pointer (no Possess). Retiring it while Pawn.Controller and Controller.Pawn
// still pointed at each other is how BS1's travel crash happened (BioShockCoop 071e374: the controller was destroyed
// while the pawn still pointed at it). Same order here: UnPossess, Destroy, then clear any link left on either side.
// Riders had no controller retirement at all: their inert controller stayed alive pointing at the freed rider.
void RetireInertController(void* pawn) {
    void* ctrl = ActorController(pawn);
    if (!ctrl) return;
    const int offCtrlPawn = CheckedPropOffset(ctrl, "Pawn", "ObjectProperty", 4);
    const int offPawnCtrl = CheckedPropOffset(pawn, "Controller", "ObjectProperty", 4);
    const bool unp = CallFunction(ctrl, L"UnPossess");
    DestroyRaw(ctrl);
    int cleared = 0;
    if (offPawnCtrl >= 0) {
        void*& r = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(pawn) + offPawnCtrl);
        if (r == ctrl) r = nullptr, ++cleared;
    }
    if (offCtrlPawn >= 0) {
        void*& r = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(ctrl) + offCtrlPawn);
        if (r == pawn) r = nullptr, ++cleared;
    }
    Log("puppet: inert controller %p of %p retired (UnPossess %d, %d leftover link(s) cleared)", ctrl, pawn, unp, cleared);
}
void RemoveRider(Puppet& p) {
    if (!p.rider) return;
    UnwatchEvents(p.rider);
    SetNoFall(p.rider, false);
    if (!StillOurBody(p.rider)) ForgetBody(p.rider);
    else {
        RetireInertController(p.rider);
        UnpatchPerception(p.rider);
        ClearAIReferences(p.rider);
        DestroyRaw(p.rider);
        ScrubLeftoverAIRefs(p.rider);
        Log("puppet: rider %p destroyed", p.rider);
    }
    p.rider = nullptr;
}
void RemovePuppet(Puppet& p) {
    RemoveRider(p);
    if (!p.actor) return;
    UnwatchEvents(p.actor);
    SetNoFall(p.actor, false);
    if (!StillOurBody(p.actor)) ForgetBody(p.actor);
    else {
        RetireInertController(p.actor);
        UnpatchPerception(p.actor);
        ClearAIReferences(p.actor);
        DestroyRaw(p.actor);
        ScrubLeftoverAIRefs(p.actor);
        Log("puppet: destroyed %p", p.actor);
    }
    p.actor = nullptr;
}
// --- animation (BS1 PlayState; layouts checked against ParmsSize, logged once) ----------------------
bool g_animChecked = false, g_animUsable = false;
bool CheckAnimLayouts(void* pawn) {
    if (g_animChecked) return g_animUsable;
    g_animChecked = true;
    const int ease = FunctionParmsSize(pawn, L"PlayAnimationOnChannelFlatEaseIn");
    const int rate = FunctionParmsSize(pawn, L"SetAnimationPlaybackRate");
    const int valid = FunctionParmsSize(pawn, L"IsAnimationValid");
    Log("puppet anim: PlayAnimationOnChannelFlatEaseIn %s", DescribeParams(pawn, L"PlayAnimationOnChannelFlatEaseIn").c_str());
    Log("puppet anim: SetAnimationPlaybackRate %s", DescribeParams(pawn, L"SetAnimationPlaybackRate").c_str());
    Log("puppet anim: IsAnimationValid %s", DescribeParams(pawn, L"IsAnimationValid").c_str());
    g_animUsable = ease == 0x18 && rate == 0xC && valid == 0xC;
    Log("puppet anim: ParmsSize ease=%#x rate=%#x valid=%#x -> %s", ease, rate, valid,
        g_animUsable ? "using animations" : "layout differs from BS1, animations off");
    return g_animUsable;
}
bool AnimValid(void* pawn, const FNameValue& n) {
    struct { FNameValue name; int32_t ret; } p{n, 0};
    return CallFunction(pawn, L"IsAnimationValid", &p, sizeof(p)) && p.ret != 0;
}
// First valid exact clip name for this body.
bool PickExact(void* pawn, std::initializer_list<const char*> exact, FNameValue& out, std::string& name) {
    for (const char* e : exact)
        if (LookupName(e, out) && AnimValid(pawn, out)) { name = e; return true; }
    return false;
}
// Fallback searches run over the indexed names that hold "idle", "walk" or "run" (engine MotionNames). Clip checks are
// spread over frames: a new body's three fallback searches held one frame for 270-440 ms at every level change or join
// (12-27 05:54:53, 05:56:12; one IsAnimationValid call per candidate name). The exact names wait for the name index to
// hold the level's names (after a travel the tail was a 220 ms walk in the spawn frame, 06:25:32).
double NowMs() {
    static LARGE_INTEGER f{};
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return c.QuadPart * 1000.0 / f.QuadPart;
}
void LogClipResult(const Puppet& p, const char* what) {
    Log("puppet anim: %s for %s: idle %d walk %d run %d", what, p.clipKey.empty() ? "Little Sister form" : p.clipKey.c_str(),
        p.clipOk[0], p.clipOk[1], p.clipOk[5]);
}
struct ClipMemo { FNameValue clips[kAnimStates]; bool ok[kAnimStates]; };
std::map<std::string, ClipMemo> g_clipMemo;  // per mesh (class name when there is none)
// Runs the body's pending fallback searches for at most budgetMs.
void SetupAnimations(Puppet& p);
void StepClipSearch(Puppet& p, double budgetMs) {
    if (p.clipSetupWait) {
        PERF_SCOPE("puppets.anim.wait");
        StepNameIndex(budgetMs);
        if (!NameIndexCurrent()) return;
        p.clipSetupWait = false;
        SetupAnimations(p);
        return;
    }
    if (p.clipJobs.empty()) return;
    PERF_SCOPE("puppets.anim.search");
    const double deadline = NowMs() + budgetMs;
    if (!NameIndexCurrent()) { StepNameIndex(budgetMs); return; }
    const auto& names = MotionNames();
    while (!p.clipJobs.empty()) {
        auto& j = p.clipJobs.front();
        bool found = false;
        while (j.idx < names.size()) {
            const auto& c = names[j.idx++];
            bool all = true;
            for (const auto& pt : j.parts)
                if (c.second.find(pt) == std::string::npos) { all = false; break; }
            if (all) {
                FNameValue n{c.first, 0};
                if (AnimValid(p.actor, n)) { p.clips[j.slot] = n; p.clipOk[j.slot] = true; found = true; break; }
                if (NowMs() > deadline) return;  // each check is a script call (up to ~1 ms)
            }
            if ((j.idx & 255) == 0 && NowMs() > deadline) return;
        }
        (void)found;
        p.clipJobs.erase(p.clipJobs.begin());
        if (NowMs() > deadline && !p.clipJobs.empty()) return;
    }
    LogClipResult(p, "fallback clips found");
    p.anim = -1;
    if (!p.clipKey.empty()) {
        ClipMemo& m = g_clipMemo[p.clipKey];
        for (int i = 0; i < kAnimStates; ++i) m.clips[i] = p.clips[i], m.ok[i] = p.clipOk[i];
    }
}
// Pistol splicer clips (HA_Anim, cooked on every map with pistol splicers); searched fallbacks otherwise.
const char* const kClipNames[kAnimStates] = {
    "HA_Pistol_Idle",
    "HA_Pistol_Walk_Fwd_A", "HA_Pistol_Walk_Bwd", "HA_Pistol_Walk_Left", "HA_Pistol_Walk_Right",
    "HA_Pistol_Run_Fwd_A",  "HA_Pistol_Run_Bwd",  "HA_Pistol_Run_Left",  "HA_Pistol_Run_Right",
};
constexpr float kClipSpeed[kAnimStates] = {0, 150, 150, 150, 150, 380, 380, 380, 380};
void SetupSisterAnimations(Puppet& p);
void SetupAnimations(Puppet& p) {
    p.clipJobs.clear();
    p.clipKey.clear();
    p.clipSetupWait = false;
    if (!CheckAnimLayouts(p.actor)) return;
    if (!NameIndexCurrent()) {
        // No memo lookups yet either: the memo is cheap, but a miss would walk the names (see StepClipSearch).
        void* mesh = GetObjectProp(p.actor, "Mesh");
        const std::string key = mesh ? ObjectPath(mesh) : "class:" + ClassName(p.actor);
        auto it = p.form == 1 ? g_clipMemo.end() : g_clipMemo.find(key);
        if (it != g_clipMemo.end()) {
            for (int i = 0; i < kAnimStates; ++i) p.clips[i] = it->second.clips[i], p.clipOk[i] = it->second.ok[i];
            return;
        }
        for (int i = 0; i < kAnimStates; ++i) p.clipOk[i] = false;
        p.clipSetupWait = true;
        return;
    }
    if (p.form == 1) return SetupSisterAnimations(p);
    PERF_SCOPE("puppets.anim.setup");
    // Memo per mesh (class name when there is none). Guest hitch 2026-12-24: every camera, turret or security bot
    // replica found no HA_Pistol clip, and the three fallback searches below each walked and lowercased the whole
    // name table: ~650 ms a replica, the "700 ms every 30 s" stutter whenever one was announced or re-announced.
    void* mesh = GetObjectProp(p.actor, "Mesh");
    const std::string key = mesh ? ObjectPath(mesh) : "class:" + ClassName(p.actor);
    if (auto it = g_clipMemo.find(key); it != g_clipMemo.end()) {
        for (int i = 0; i < kAnimStates; ++i) p.clips[i] = it->second.clips[i], p.clipOk[i] = it->second.ok[i];
        return;
    }
    p.clipKey = key;
    int ok = 0;
    double tLook = 0, tValid = 0;
    for (int i = 0; i < kAnimStates; ++i) {
        const double t0 = NowMs();
        FNameValue nv{};
        if (!NameIndexCurrent()) {  // the index found a stale entry and is being rebuilt: wait, do not walk the names
            p.clipKey.clear();
            p.clipSetupWait = true;
            return;
        }
        const bool have = LookupName(kClipNames[i], nv);
        const double t1 = NowMs();
        p.clipOk[i] = have && AnimValid(p.actor, nv);
        if (p.clipOk[i]) p.clips[i] = nv;
        tLook += t1 - t0, tValid += NowMs() - t1;
        ok += p.clipOk[i];
    }
    if (tLook + tValid > 10.0)
        Log("puppet anim: exact clip names took %.1f ms (lookups %.1f, checks %.1f; name index %s)", tLook + tValid, tLook, tValid,
            NameIndexCurrent() ? "current" : "behind");
    Log("puppet anim: %d/%d HA_Pistol clips valid (idle %d walk %d run %d) for %s", ok, kAnimStates, p.clipOk[0],
        p.clipOk[1], p.clipOk[5], key.c_str());
    // No mesh: no clip is valid (05:56:12 Eden, "(none found)": three full searches for nothing).
    if (mesh) {
        if (!p.clipOk[0]) p.clipJobs.push_back({0, {"idle"}});
        if (!p.clipOk[1]) p.clipJobs.push_back({1, {"walk", "fwd"}});
        if (!p.clipOk[5]) p.clipJobs.push_back({5, {"run", "fwd"}});
    }
    if (p.clipJobs.empty()) {
        ClipMemo& m = g_clipMemo[key];
        for (int i = 0; i < kAnimStates; ++i) m.clips[i] = p.clips[i], m.ok[i] = p.clipOk[i];
    }
}
// Little Sister clips (GathererGirl mesh). Her locomotion names are not the splicers' (HA_Pistol_*): exact names first,
// then any valid clip with the parts in its name (searched over the next frames).
void SetupSisterAnimations(Puppet& p) {
    std::string n[3];
    for (int i = 0; i < kAnimStates; ++i) p.clipOk[i] = false;
    // GA_walkFWD_Q_idle and GA_runFWD_B_agg are what the searches found (Eden, Little Sister mode).
    p.clipOk[0] = PickExact(p.actor, {"GA_Idle", "GA_Idle_A", "GA_gThisWay_A_idle_mid", "GA_Fidget_C_idle"}, p.clips[0], n[0]);
    p.clipOk[1] = PickExact(p.actor, {"GA_Walk", "GA_Walk_Fwd", "GA_Walk_A", "GA_walkFWD_Q_idle"}, p.clips[1], n[1]);
    p.clipOk[5] = PickExact(p.actor, {"GA_Run", "GA_Run_Fwd", "GA_Run_A", "GA_runFWD_B_agg"}, p.clips[5], n[2]);
    Log("puppet anim: Little Sister clips idle '%s' walk '%s' run '%s'", n[0].c_str(), n[1].c_str(), n[2].c_str());
    if (!p.clipOk[0]) p.clipJobs.push_back({0, {"ga_", "idle"}});
    if (!p.clipOk[1]) p.clipJobs.push_back({1, {"ga_", "walk"}});
    if (!p.clipOk[5]) p.clipJobs.push_back({5, {"ga_", "run"}});
}
void PlayState(Puppet& p, int state) {
    if (!p.clipOk[state]) state = (state >= 5 && p.clipOk[state - 4]) ? state - 4 : (state >= 1 && p.clipOk[1]) ? 1 : 0;
    if (!p.clipOk[state] || state == p.anim) return;
    struct { int32_t channel; FNameValue anim; float easeIn; int32_t flags; int32_t ret; } a{0, p.clips[state], 0.2f, 8, 0};
    if (CallFunction(p.actor, L"PlayAnimationOnChannelFlatEaseIn", &a, sizeof(a)) && a.ret) {
        p.anim = state;
        p.animHandle = a.ret;
    }
}
void Animate(Puppet& p, const PlayerState& r, float dt) {
    if (!g_animUsable || dt <= 0.f) return;
    StepClipSearch(p, 2.0);
    const float vx = (p.pos.X - p.lastPos.X) / dt, vy = (p.pos.Y - p.lastPos.Y) / dt;
    p.lastPos = p.pos;
    const float a = 1.f - expf(-8.f * dt);
    p.vel.X += (vx - p.vel.X) * a;
    p.vel.Y += (vy - p.vel.Y) * a;
    const float spd = sqrtf(p.vel.X * p.vel.X + p.vel.Y * p.vel.Y);
    int state = 0;
    if (spd >= 25.f) {
        const float yaw = (r.rotation.Yaw & 0xFFFF) * (6.28318530718f / 65536.f);
        const float rel = atan2f(p.vel.Y, p.vel.X) - yaw;
        const float c = cosf(rel), sn = sinf(rel);
        const int dir = c > 0.707f ? 0 : c < -0.707f ? 1 : sn > 0.f ? 3 : 2;  // +rel = to the right in UE
        state = (spd >= 260.f ? 5 : 1) + dir;
    }
    PlayState(p, state);
    if (p.animHandle) {
        float rate = p.anim >= 1 ? spd / kClipSpeed[p.anim] : 1.f;
        rate = rate < 0.5f ? 0.5f : rate > 2.f ? 2.f : rate;
        // Only when it changes (stress test: a script call per body and replica every frame was most of the puppets cost).
        if (p.rateHandle != p.animHandle || fabsf(rate - p.lastRate) > 0.05f) {
            struct { int32_t handle; float rate; int32_t ret; } rr{p.animHandle, rate, 0};
            CallFunction(p.actor, L"SetAnimationPlaybackRate", &rr, sizeof(rr));
            p.rateHandle = p.animHandle, p.lastRate = rate;
        }
    }
}
}  // namespace

// ---- Little Sister look (Eden's Little Sister mode) and a carried sister ------------------------------
float g_riderBack = 22.f, g_riderUp = 38.f, g_riderSide = 0.f;  // !popt riderback/riderup/riderside
void* SisterMesh() {
    for (void* m : FindObjectsOfClass("SkeletalMesh", "GathererGirl", 4))
        if (IsSisterMeshPath(ObjectPath(m).c_str())) return m;
    if (void* pawn = ReadLocalPlayer().pawn)
        if (void* c = GetObjectProp(pawn, "LittleSisterShadowCaster"))
            if (void* m = GetObjectProp(c, "Mesh")) return m;
    return nullptr;
}
// The player is in Little Sister mode (ShockPlayer.LittleSisterModeActive on that copy): the body takes the Little Sister
// mesh and her clips; back to the splicer mesh and clips afterwards. Maps without her mesh keep the splicer.
void ApplyForm(Puppet& p, uint8_t id) {
    if (p.formWanted == 1) {
        void* m = SisterMesh();
        if (!m) {
            Log("puppet: player %u is in Little Sister mode, but no Little Sister mesh is loaded here: splicer body kept", id);
            return;
        }
        if (!p.splicerMesh) p.splicerMesh = GetObjectProp(p.actor, "Mesh");
        Log("puppet: player %u is in Little Sister mode: body mesh %s -> %d", id, ObjectPath(m).c_str(), SetPuppetMesh(p.actor, m));
        p.form = 1;
    } else {
        void* m = p.splicerMesh ? p.splicerMesh : FallbackSplicerMesh();
        Log("puppet: player %u left Little Sister mode: body mesh %s -> %d", id, m ? ObjectPath(m).c_str() : "(none)",
            m ? SetPuppetMesh(p.actor, m) : 0);
        p.form = 0;
    }
    p.anim = -1;
    p.animHandle = 0;
    SetupAnimations(p);
}
// A Little Sister on the body's back while that player carries an adopted sister: a second inert body with her mesh,
// GA_OnPlayer_Idle, no collision, perceived as nothing (no AI targets it).
void* SpawnRider(const Puppet& p, const PlayerState& r) {
    void* m = SisterMesh();
    void* cls = m ? PickBodyClass() : nullptr;
    if (!cls) return nullptr;
    FRotator rot{0, r.rotation.Yaw, 0};
    void* a = nullptr;
    { PERF_SCOPE("puppets.rider.spawn"); a = SpawnActorOfClass(cls, p.pos, rot); }
    if (!a) return nullptr;
    // Like the body: its FellOutOfWorld is dropped (a zone whose KillZ is above it destroyed it in the tick after
    // each spawn), and its events are watched, so a rider the game still takes away says who did it.
    WatchEvents(a), SetNoFall(a, true);
    PERF_SCOPE("puppets.rider.setup");
    if (!MakePawnInert(a, p.pos, rot)) {
        UnwatchEvents(a), SetNoFall(a, false);
        DestroyRaw(a);
        return nullptr;
    }
    if (FindPropertyOffset(a, "bDoNotTakeAnyDamage") >= 0) SetBoolProp(a, "bDoNotTakeAnyDamage", true);
    if (FindPropertyOffset(a, "bDoNotDieButTakeDamage") >= 0) SetBoolProp(a, "bDoNotDieButTakeDamage", true);
    if (GetBoolProp(a, "bHidden") == 1) SetBoolProp(a, "bHidden", false);
    const bool linked = SetPuppetMesh(a, m);
    SetAimLabel(a, "");
    ActorSetPhysics(a, 0);
    ActorSetCollision(a, false, false);
    PatchPerception(a, false);
    FNameValue clip{};
    int played = 0;
    if (CheckAnimLayouts(a) && LookupName("GA_OnPlayer_Idle", clip) && AnimValid(a, clip)) {
        struct { int32_t channel; FNameValue anim; float easeIn; int32_t flags; int32_t ret; } pa{0, clip, 0.f, 8, 0};
        played = CallFunction(a, L"PlayAnimationOnChannelFlatEaseIn", &pa, sizeof(pa)) && pa.ret;
    }
    Log("puppet: player %u carries a Little Sister: rider %s %p (mesh %d, GA_OnPlayer_Idle %d)", r.id, ObjectName(a).c_str(), a,
        linked, played);
    return a;
}
void PlaceRider(Puppet& p, int yaw) {
    const float y = (yaw & 0xFFFF) * (6.28318530718f / 65536.f);
    const float fx = cosf(y), fy = sinf(y);
    const FVector at{p.pos.X - fx * g_riderBack - fy * g_riderSide, p.pos.Y - fy * g_riderBack + fx * g_riderSide, p.pos.Z + g_riderUp};
    MoveActorTo(p.rider, at, true);
    SetActorRotation(p.rider, FRotator{0, yaw, 0});
}
void UpdateRider(Puppet& p, const PlayerState& r, DWORD now) {
    const bool want = (r.flags & kPlayerCarrying) && p.form == 0;
    // The rider is spawned once and then hidden between carries, not destroyed: each spawn (a pawn spawn + mesh link)
    // held the host's frame for 90-100 ms at every pick-up (Abyss 12-27 05:29:10, 05:32:46). A form change (the
    // player in a turret, a non-human form) still removes it.
    if (!want) {
        if (p.rider && p.form != 0) RemoveRider(p);
        else if (p.rider && StillOurBody(p.rider) && GetBoolProp(p.rider, "bHidden") != 1) {
            SetBoolProp(p.rider, "bHidden", true);  // collision is off already; it stays where it was
        }
        return;
    }
    if (p.rider && StillOurBody(p.rider) && GetBoolProp(p.rider, "bHidden") == 1) SetBoolProp(p.rider, "bHidden", false);
    // Like the body: the rider never dies (2026-12-24 22:57: a guest killed the host's rider SMG4, and the host crashed
    // 35 s later at exe+0xa3dcf8 with the freed rider's address on its stack). Freed anyway: forgotten, and every
    // reference to it in the map is cleared now.
    if (p.rider && StillOurBody(p.rider)) {
        const int offHp = CheckedPropOffset(p.rider, "Health", "FloatProperty", 4);
        if (offHp >= 0) {
            float& hp = *reinterpret_cast<float*>(static_cast<uint8_t*>(p.rider) + offHp);
            if (hp < 50000.f) hp = 100000.f;
        }
    } else if (p.rider) {
        // Taken away by the game. Not made again in the next tick: RedLight 12-28 re-made one 1334 times in 53 s
        // (each freed in the tick after its spawn, each loss a 25 ms sanitize pass). Quick losses wait 5 s, then 30 s.
        const DWORD since = p.riderSpawnMs ? now - p.riderSpawnMs : 0xFFFFFFFFu;
        const DWORD hold = wire::RiderRespawnHoldMs(since, p.riderQuickLosses);
        const std::string evs = UnwatchEvents(p.rider);
        SetNoFall(p.rider, false);
        if (p.riderQuickLosses <= 3 || p.riderQuickLosses % 20 == 0) {
            Log("puppet: player %u's rider was taken away (%u ms after its spawn, %d quick in a row): next one in %u ms; "
                "its last events (oldest first, outer frames after <-):%s",
                r.id, since, p.riderQuickLosses, hold, evs.empty() ? " none" : evs.c_str());
        }
        ForgetBody(p.rider);
        p.rider = nullptr;
        SanitizeDanglingRefs(CurrentMapName().c_str());
        if (hold) p.riderFailMs = now, p.riderHoldMs = hold;
    }
    if (!p.rider) {
        if (p.riderFailMs && now - p.riderFailMs < p.riderHoldMs) return;
        p.rider = SpawnRider(p, r);
        p.riderFailMs = p.rider ? 0 : now;
        p.riderHoldMs = 5000;
        p.riderSpawnMs = p.rider ? now : 0;
        if (!p.rider) return;
    }
    PlaceRider(p, r.rotation.Yaw);
}

// Body animation for other actors (host-controlled enemy replicas): HA_Pistol clips when the actor's
// skeleton has them, otherwise nothing is played. A body in the Little Sister mesh (the escort / tug sister, on the host
// and as a guest's replica) plays her own GA_ clips, as the Little Sister form of a player body does.
void* NewBodyAnim(void* actor, const FVector& pos) {
    auto* p = new Puppet();
    p->actor = actor;
    p->pos = p->lastPos = pos;
    if (void* m = GetObjectProp(actor, "Mesh")) p->form = IsSisterMeshPath(ObjectPath(m).c_str()) ? 1 : 0;
    SetupAnimations(*p);
    return p;
}
void StepBodyAnim(void* h, const FVector& pos, int yaw, float dt) {
    auto* p = static_cast<Puppet*>(h);
    if (!p || !ActorLive(p->actor)) return;
    p->pos = pos;
    PlayerState r;
    r.rotation.Yaw = yaw;
    Animate(*p, r, dt);
}
void FreeBodyAnim(void* h) { delete static_cast<Puppet*>(h); }
// Testing aid (!ap anim): plays the first valid clip whose lowercased name holds `part` on channel 0; "" if none.
std::string PlayAnyClip(void* actor, const char* part) {
    for (const auto& c : MotionNames()) {
        if (c.second.find(part) == std::string::npos) continue;
        FNameValue n{c.first, 0};
        if (!AnimValid(actor, n)) continue;
        struct { int32_t channel; FNameValue anim; float easeIn; int32_t flags; int32_t ret; } a{0, n, 0.2f, 8, 0};
        CallFunction(actor, L"PlayAnimationOnChannelFlatEaseIn", &a, sizeof(a));
        return c.second + " -> " + std::to_string(a.ret);
    }
    return "";
}

void UpdatePuppets(const std::vector<PlayerState>& remotes, const std::string& localMap, float dt) {
    // The level that owned the bodies is gone. Keyed by the level object, not the map name: a guest's
    // join sync reloads the same map, and the old pointers then name freed (or reused) memory.
    // Plus the pawn's name: "open Ghetto" from Ghetto can reuse the ULevel address (11:08), and the old bodies were
    // then taken for bodies the game freed (a sanitize pass on a freshly loaded level). Each load makes a new pawn.
    LocalPlayer lp = ReadLocalPlayer();
    const std::string key = localMap.empty() ? std::string() : LevelKey() + "/" + (lp.pawn ? ObjectName(lp.pawn) : std::string());
    if (key != g_lastMap) {
        if (!g_puppets.empty()) Log("puppet: level changed (%s -> %s), forgetting %u bodies", g_lastMap.c_str(),
                                    key.c_str(), static_cast<unsigned>(g_puppets.size()));
        g_puppets.clear();
        ClearWatchesAndNoFall();
        g_origVtbl.clear();
        g_copyVtbl.clear();
        g_classCache.clear();
        g_lastMap = key;
    }
    if (localMap.empty()) return;
    // Remove bodies of players that left or are elsewhere.
    for (auto it = g_puppets.begin(); it != g_puppets.end();) {
        bool keep = g_enabled, down = false;
        if (keep) {
            keep = false;
            for (const auto& r : remotes)
                if (r.id == it->first && r.map == localMap) {
                    if (r.flags & kPlayerDead) down = true;
                    else keep = true;
                }
        }
        if (!keep && down && it->second.actor && StillOurBody(it->second.actor)) {
            // Down: the body is parked (hidden, no collision, perceived as nothing) and shown again at the revive.
            // Removing it (destroy + reference scrub) and spawning a new one later held a frame for 90-100 ms each.
            Puppet& p = it->second;
            if (!p.parked) {
                PERF_SCOPE("puppets.park");
                p.parked = true;
                RemoveRider(p);
                SetBodyPerception(p.actor, false);
                ActorSetCollision(p.actor, false, false);
                SetBoolProp(p.actor, "bHidden", true);
                ClearAIReferences(p.actor);
                Log("puppet: body of player %u parked (dead or down)", static_cast<unsigned>(it->first));
            }
            ++it;
        } else if (!keep) {
            PERF_SCOPE("puppets.remove");
            Log("puppet: body of player %u removed (%s)", static_cast<unsigned>(it->first), down ? "dead or down" : "left or elsewhere");
            RemovePuppet(it->second);
            it = g_puppets.erase(it);
        } else {
            ++it;
        }
    }
    if (!g_enabled) return;
    const DWORD now = GetTickCount();
    for (const auto& r : remotes) {
        if (r.map != localMap || (r.flags & kPlayerDead)) continue;
        Puppet& p = g_puppets[r.id];
        if (p.parked) {
            p.parked = false;
            if (p.actor && StillOurBody(p.actor)) {
                SetBoolProp(p.actor, "bHidden", false);
                ActorSetCollision(p.actor, true, false);
                SetBodyPerception(p.actor, true);
                p.pos = p.lastPos = r.location;
                MoveActorTo(p.actor, p.pos, true);
                p.anim = -1;
                Log("puppet: body of player %u shown again (revived)", r.id);
            }
        }
        // The body never dies: a dead one was left to the game, which freed it ~12 s later while AIs still had it in
        // their target lists (it is perceived as a player) -> host crashes at exe+0x99d2f0 / 0x953d84 reading a
        // zeroed vtable (22:22 and 22:30, Ghetto security bots shooting the guest's body). Health is kept high.
        if (p.actor && StillOurBody(p.actor)) {
            const int offHp = CheckedPropOffset(p.actor, "Health", "FloatProperty", 4);
            if (offHp >= 0) {
                float& hp = *reinterpret_cast<float*>(static_cast<uint8_t*>(p.actor) + offHp);
                if (hp < 50000.f) hp = 100000.f;  // also at <= 0: a killing blow is undone before the death code runs
            }
            // A body spawned while the level's Splicer meshes were not loaded yet (a guest right after a mode's level
            // reload, 12-28 Education FFA) stayed invisible: try the fallback mesh again every 2 s for a minute.
            if (p.form == 0 && p.meshTries < 30 && now - p.meshRetryMs >= 2000 && !GetObjectProp(p.actor, "Mesh")) {
                p.meshRetryMs = now;
                ++p.meshTries;
                if (void* mesh = FallbackSplicerMesh()) {
                    const bool ok = SetPuppetMesh(p.actor, mesh);
                    Log("puppet: body of player %u had no mesh: gave %s -> %d (try %d)", r.id, ObjectPath(mesh).c_str(), ok ? 1 : 0, p.meshTries);
                } else if (p.meshTries == 1 || p.meshTries == 30) {
                    Log("puppet: body of player %u has no mesh and none is loaded (try %d)", r.id, p.meshTries);
                }
            }
        }
        if (p.actor && !PuppetAlive(p.actor)) {
            // Gulag 07:04: the body was lost 0.2 s after every spawn for minutes (5 spawns a second) once the guest stood
            // in the lock-in cell. Bodies lost right after their spawn back off (5 s, then 15 s), and the reason is logged.
            const bool quick = p.spawnMs && now - p.spawnMs < 2000;
            p.quickLosses = quick ? p.quickLosses + 1 : 0;
            const bool live = ActorLive(p.actor);
            const std::string evs = UnwatchEvents(p.actor);
            SetNoFall(p.actor, false);
            if (p.quickLosses <= 3 || p.quickLosses % 20 == 0)
                Log("puppet: body of player %u is gone or dead (%s, %u ms after its spawn, %d quick in a row); respawning", r.id,
                    !live ? "not live" : "vtable or health", p.spawnMs ? now - p.spawnMs : 0, p.quickLosses);
            if (p.quickLosses <= 3 || p.quickLosses % 20 == 0)
                Log("puppet: its last events (oldest first, outer frames after <-):%s", evs.empty() ? " none" : evs.c_str());
            if (p.quickLosses >= 3) p.failMs = now, p.holdMs = p.quickLosses >= 6 ? 15000 : 5000;
            if (StillOurBody(p.actor)) {
                RemovePuppet(p);  // out of the AIs' lists, then destroyed by us (not left for the game to free)
            } else {
                ForgetBody(p.actor);  // freed, or the address now holds another object
                // Freed by the game (22:43 Ghetto: burning): every reference to it goes now, not at the next save
                // (the 22:44 save met 45 of them and crashed).
                p.actor = nullptr;
                SanitizeDanglingRefs(localMap.c_str());
            }
            p.actor = nullptr;
        }
        if (!p.actor) {
            if (p.failMs && now - p.failMs < p.holdMs) continue;
            PERF_SCOPE("puppets.spawn");
            p.actor = SpawnPuppet(r);
            p.failMs = p.actor ? 0 : now;
            if (!p.actor) p.holdMs = 5000;
            p.spawnMs = p.actor ? now : 0;
            p.pos = r.location;
            p.lastPos = r.location;
            p.anim = -1;
            p.animHandle = 0;
            p.form = p.formWanted = 0;
            p.splicerMesh = nullptr;
            RemoveRider(p);
            if (!p.actor) continue;
            SetupAnimations(p);
        }
        if (const int want = (r.flags & kPlayerLittleSister) ? 1 : 0; want != p.formWanted) {
            p.formWanted = want;
            ApplyForm(p, r.id);
        }
        // Follow the synced position: extrapolate by the update's age, then smooth.
        const float age = (std::min)(r.ageMs, 250u) / 1000.f;
        FVector target{r.location.X + r.velocity.X * age, r.location.Y + r.velocity.Y * age,
                       r.location.Z + r.velocity.Z * age};
        const float dx = target.X - p.pos.X, dy = target.Y - p.pos.Y, dz = target.Z - p.pos.Z;
        if (dx * dx + dy * dy + dz * dz > 512.f * 512.f) {
            p.pos = target;  // teleport
        } else {
            const float k = (std::min)(1.f, dt * 15.f);
            p.pos.X += dx * k;
            p.pos.Y += dy * k;
            p.pos.Z += dz * k;
        }
        MoveActorTo(p.actor, p.pos, true);
        SetActorRotation(p.actor, FRotator{0, r.rotation.Yaw, 0});
        Animate(p, r, dt);
        UpdateRider(p, r, now);
    }
}

void ForgetPuppets() {
    g_puppets.clear();
    g_classCache.clear();
}

size_t PuppetCount() { return g_puppets.size(); }

void* PuppetActor(uint8_t playerId) {
    auto it = g_puppets.find(playerId);
    return it == g_puppets.end() || it->second.parked ? nullptr : it->second.actor;
}

int PuppetOwnerOf(const void* actor) {
    if (!actor) return -1;
    // The Little Sister rider on a body counts too: it was announced as a host enemy, a guest made a replica of it
    // and its bot shot it (2026-12-24 22:57, SpawnedHumanAggressorSMG4).
    for (auto& kv : g_puppets)
        if (kv.second.actor == actor || kv.second.rider == actor) return kv.first;
    return -1;
}

// Player bodies are not counted as hostile AIs. A body is a spawned splicer (SpawnedHumanAggressorSMG), so the
// spawning manager's GetNumAIsInSpawnZone(Aggressor, zone, hostile only) counted the guest's body while it stood in
// the zone. Gulag DealWithBros2 (pass 2, 07:51): every enemy dead, the count stuck at 1 with the guest in the
// BroWard_Therapy zone and 0 once it left; TherapyBossEndManager loops on that count, so the step and the next two
// never ended. With "hostile only" the count skips AIs whose EcologyFighter.bProtectingPlayer is set (vtable slot
// 0x454 = exe+0x955210: mov eax,[ecx+0x1c1c]; and eax,1; ret). The AI tick clears that flag again within a second,
// so the getter itself answers 1 for player bodies (an ally of the players, as a hypnotized Big Daddy is).
namespace {
using BoolGetter_t = int(__fastcall*)(void* self, void* edx);
BoolGetter_t g_origProtecting = nullptr;
int __fastcall HookProtectingPlayer(void* self, void* edx) {
    if (!g_puppets.empty() && PuppetOwnerOf(self) >= 0) return 1;
    return g_origProtecting(self, edx);
}
}  // namespace
void InstallPuppetAllyHook() {
    static bool done = false;
    if (done) return;
    done = true;
    static const uint8_t kCode[] = {0x8B, 0x81, 0x1C, 0x1C, 0x00, 0x00, 0x83, 0xE0, 0x01, 0xC3};
    auto* fn = reinterpret_cast<uint8_t*>(ExeBase() + 0x955210);
    if (memcmp(fn, kCode, sizeof(kCode)) != 0) {
        Log("puppet: bProtectingPlayer getter at exe+0x955210 differs: not hooked (bodies count as hostile AIs)");
        return;
    }
    const bool ok = MH_CreateHook(fn, reinterpret_cast<void*>(&HookProtectingPlayer), reinterpret_cast<void**>(&g_origProtecting)) == MH_OK &&
                    MH_EnableHook(fn) == MH_OK;
    Log("puppet: player bodies answer bProtectingPlayer (exe+0x955210 hook) %s", ok ? "installed" : "FAILED");
}

void SetPuppetsEnabled(bool on) { g_enabled = on; }

int RemoveAllPuppetsNow() {
    int n = 0;
    for (auto& kv : g_puppets)
        if (kv.second.actor) RemovePuppet(kv.second), ++n;
    return n;
}

void SetPuppetOption(const char* name, int v) {
    if (strcmp(name, "nolod") == 0) g_optNoLod = v != 0;
    else if (strcmp(name, "novision") == 0) g_optNoVision = v != 0;
    else if (strcmp(name, "riderback") == 0) g_riderBack = static_cast<float>(v);
    else if (strcmp(name, "riderup") == 0) g_riderUp = static_cast<float>(v);
    else if (strcmp(name, "riderside") == 0) g_riderSide = static_cast<float>(v);
    Log("puppet option %s = %d (applies to new bodies: !puppets off, then on)", name, v);
}

bool SetPuppetMesh(void* actor, void* mesh) { return LinkActorMesh(actor, mesh); }

int LogValidAnims(void* actor, const char* sub) {
    if (!actor || !CheckAnimLayouts(actor)) return 0;
    int n = 0;
    std::string line;
    for (auto& c : FindNames(sub, 100000)) {
        if (!AnimValid(actor, FNameValue{c.first, 0})) continue;
        ++n;
        line += c.second + " ";
        if (line.size() > 600) Log("anims: %s", line.c_str()), line.clear();
        if (n >= 300) break;
    }
    if (!line.empty()) Log("anims: %s", line.c_str());
    Log("anims: %d valid clip(s) matching '%s' on %s", n, sub, ObjectName(actor).c_str());
    return n;
}

// Modes (TDM): whether enemy AI on this copy sees player `playerId`'s body as a player (true: the normal co-op
// patch). A body on the other team than the host is not, so the host's hostile bots (its own team) leave it alone.
void SetBodyPerceivedAsPlayer(uint8_t playerId, bool asPlayer) {
    void* a = PuppetActor(playerId);
    if (!a || !ActorLive(a)) return;
    auto it = g_copyVtbl.find(a);
    if (it == g_copyVtbl.end() || *static_cast<void***>(a) != it->second) return;  // not patched (perception off)
    const bool now = it->second[kSlotPerceivePlayer / 4] == reinterpret_cast<void*>(&VRet1);
    if (now == asPlayer) return;
    it->second[kSlotPerceivePlayer / 4] = reinterpret_cast<void*>(asPlayer ? &VRet1 : &VRet0);
    Log("puppet: player %u's body perceived as a player: %d", playerId, asPlayer);
}

void* FallbackSplicerMesh() {
    for (const char* n : {"HA_Anim.LS_Mesh", "HA_Anim.CM_Mesh", "HA_Anim.DU_Mesh", "HA_Anim.ST_Mesh", "HA_Anim.CF_Mesh"})
        for (void* m : FindObjectsOfClass("SkeletalMesh", n + 8, 4))
            if (ObjectPath(m) == n) return m;
    auto any = FindObjectsOfClass("SkeletalMesh", "HA_Anim", 1);
    return any.empty() ? nullptr : any[0];
}
}  // namespace coop
