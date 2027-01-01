// M6 step 2: host-controlled enemies (compact version of BioShock 1's rep.cpp). Messages 90-93.
//
// HOST (a guest is on the host's map): every enemy of the level (BaseShockAI, not a player body) gets a
// net id; its class and host object path are announced once (90, reliable; guests ask again with 93
// for ids they do not know). At 10 Hz an unreliable snapshot (91) carries, nearest to any player first
// and at most 40 per packet: position, yaw, health. A roster of live ids goes out every 2 s (92).
// GUEST (snapshots for its own map arrive: "active"):
//   - each announced enemy is matched to a local "replica": the same object path (map-placed enemies:
//     both loaded the host's save), else one is spawned at the host's position;
//   - a replica keeps its own AI controller but is frozen (setAILOD(0), no vision, PHYS_None; destroying
//     the controller of a map-placed enemy crashed the next level load) and is moved along the snapshots
//     (smoothed); splicer replicas play idle/walk/run clips; Health is the host's number. A death (host
//     snapshot or a lethal hit message) first releases it (AI back on, PHYS_Walking) so the game's own
//     death code runs (ragdoll), then kills it (combat.cpp KillEnemyLocally);
//   - replicas stay damageable: the guest's hits go to the host by the HOST path (RepWirePath);
//   - every other local enemy (the guest's own spawners/scripts) is hidden, frozen and non-colliding;
//   - no snapshot for 3 s (host left the map): hidden enemies come back; replicas stay as they are.
// The host's AI sees the guest's body as a player (puppets.cpp perception patch) and its hits on the
// body are applied to the guest (combat.cpp message 81). So only the host's enemies hurt players.
#include "perf.h"
#include "rep.h"
#include "wire_policy.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "combat.h"
#include "engine.h"
#include "log.h"
#include "modewire.h"
#include "net.h"
#include "puppets.h"
#include "scripthook.h"
#include "world.h"
#include "triggers.h"
#include "modes.h"
#include "session.h"
#include "wire_str.h"

namespace coop {
namespace {
enum : uint8_t { kMsgAnnounce = 90, kMsgSnapshot = 91, kMsgRoster = 92, kMsgWhoIs = 93, kMsgFire = 94, kMsgScriptSpawn = 95 };
#pragma pack(push, 1)
struct Announce {
    uint16_t id;
    char cls[64];
    char path[160];
    char map[64];
    char mesh[96];  // the host enemy's skeletal mesh ("" if none)
    FVector pos;
    uint16_t yaw;
    char label[48];  // the host enemy's Actor.Label ("" if None): script-spawned pairs are found by it
    char escort[160];  // a sister's Big Daddy on the host (ProtectorEscort path), "" if none or not a sister
};
struct FireMsg {
    uint16_t id;
    uint8_t flags;  // 1 melee weapon, 2 fresh trace (tracer from the muzzle to end)
    FVector end;
};
// guest -> host: an enemy this guest's own level script spawned right after a trigger this guest fired (and sent).
struct ScriptSpawnMsg {
    char cls[64];
    char label[48];
    char path[160];  // the guest's object path (for the log)
    char map[64];
    char mesh[96];
    FVector pos;
    uint16_t yaw;
};
struct SnapEntry {
    uint16_t id;
    FVector pos;
    uint16_t yaw;
    float health;
    float maxHealth;  // protocol 5: the host enemy's MaxHealth (a replica's own could be its class default)
};
#pragma pack(pop)
constexpr size_t kMaxPerSnap = 40;
bool g_enabled = true;
// This copy's level instance: the map, its ULevel and the map gate's generation. "open Ghetto" from Ghetto (every
// match start, a round restart's reopen, a story load of the same level) reused the same ULevel address (11:08, 12-31
// tug: the guest kept the old level's replicas, matched to freed actors, frozen for the whole round).
std::string RepLevelKey() {
    const std::string k = LevelKey();
    return k.empty() ? k : k + "/" + std::to_string(MapGateGeneration());
}

bool IsBody(void* a) {
    return PuppetOwnerOf(a) >= 0;
}
int YawOf(void* a) {
    const int off = FindPropertyOffset(a, "Rotation");
    return off >= 0 ? reinterpret_cast<FRotator*>(static_cast<uint8_t*>(a) + off)->Yaw : 0;
}
std::vector<void*> LevelEnemies(const std::string& map) {
    std::vector<void*> out;
    for (void* o : FindObjectsOfClass("BaseShockAI", "", 4000)) {
        if (IsBody(o) || !ActorLive(o)) continue;
        const std::string p = ObjectPath(o);
        if (p.compare(0, map.size() + 1, map + ".") == 0) out.push_back(o);
    }
    return out;
}

std::string ActorLabel(void* a) {
    const int off = a ? FindPropertyOffset(a, "Label") : -1;
    if (off < 0) return "";
    FNameValue nv;
    memcpy(&nv, static_cast<uint8_t*>(a) + off, sizeof(nv));
    return NameEntryText(nv);
}
FNameValue NameField(void* o, const char* prop) {
    FNameValue nv{};
    const int off = o ? FindPropertyOffset(o, prop) : -1;
    if (off >= 0) memcpy(&nv, static_cast<uint8_t*>(o) + off, sizeof(nv));
    return nv;
}
void* ObjField(void* o, const char* prop) { return o ? GetObjectProp(o, prop) : nullptr; }

// Little Sister / Big Daddy pairs that a level script spawns (ActionSpawnLinkedGathererAndProtector, e.g. Gallery's
// TurnOnBigDaddyScenes when GAL_MeetStanley completes). The script runs on the host only, so the guest had the host's
// Big Daddies (spawned by rep) but none of their sisters (2026-12-24 21:49: host Bouncer0-2, guest none). The guest
// makes the pair itself, the way that action does (bytecode of latentExecute): SpawningManager.SpawnScriptedAI for the
// Big Daddy, DoNotEscortImmediately, SpawnScriptedAI for the sister, then BecomePhysical, SetSkipExitFlag,
// SetEscort, SetCurrentVent, SetNoVentGatherBase, SetCurrentGatherer, StartEscorting. No other action of the script
// runs here. Found by the host actor's Label (the action's ProtectorLabel / GathererLabel). Once per action and level.
std::set<void*> g_botNoHavok;  // Security Bot replicas taken out of Havok (placed by the host)
std::set<void*> g_pairActionsUsed;
std::string g_pairLevel;
void* SpawnScripted(void* mgr, void* cls, FNameValue loc, FNameValue label, FNameValue group, void* loot, int corpse) {
    uint8_t parms[84] = {};
    memcpy(parms + 0, &cls, 4);
    memcpy(parms + 4, &loc, 8);
    memcpy(parms + 12, &label, 8);
    memcpy(parms + 20, &group, 8);
    memcpy(parms + 28, &loot, 4);
    *reinterpret_cast<uint32_t*>(parms + 68) = corpse ? 1 : 0;
    *reinterpret_cast<uint32_t*>(parms + 72) = 1;  // bForceSpawn: the host already spawned this one
    *reinterpret_cast<uint32_t*>(parms + 76) = 1;  // bAllowOnScreenSpawn
    if (FunctionParmsSize(mgr, L"SpawnScriptedAI") != 84 || !CallFunction(mgr, L"SpawnScriptedAI", parms, sizeof(parms))) return nullptr;
    void* got = nullptr;
    memcpy(&got, parms + 80, 4);
    return got;
}
bool SpawnLinkedPairFor(const std::string& label) {
    if (label.empty()) return false;
    if (g_pairLevel != LevelKey()) g_pairLevel = LevelKey(), g_pairActionsUsed.clear();
    for (void* act : FindObjectsOfClass("ActionSpawnLinkedGathererAndProtector", "", 64)) {
        if (g_pairActionsUsed.count(act)) continue;
        if (NameEntryText(NameField(act, "GathererLabel")) != label && NameEntryText(NameField(act, "ProtectorLabel")) != label) continue;
        g_pairActionsUsed.insert(act);
        void* script = ObjField(act, "parentScript");
        void* level = ObjField(script, "Level");
        void* mgr = ObjField(level, "SpawningManager");
        void* pCls = ObjField(act, "ProtectorTypeToSpawn");
        void* gCls = ObjField(act, "GathererTypeToSpawn");
        void* vent = ObjField(act, "AssociatedGathererVent");
        void* base = ObjField(act, "NoVentGatherBase");
        if (!mgr || !pCls || !gCls) {
            Log("rep: pair for label %s: %s has no spawning manager or classes (mgr %p)", label.c_str(), ObjectPath(act).c_str(), mgr);
            return false;
        }
        void* bd = SpawnScripted(mgr, pCls, NameField(act, "ProtectorSpawnLocationLabel"), NameField(act, "ProtectorLabel"),
                                 NameField(act, "ProtectorGroupLabel"), ObjField(act, "ProtectorLootContainer"),
                                 GetBoolProp(act, "bProtectorCorpseCanBeRemoved") == 1);
        if (bd) CallFunction(bd, L"DoNotEscortImmediately");
        void* sis = SpawnScripted(mgr, gCls, NameField(act, "GathererSpawnLocationLabel"), NameField(act, "GathererLabel"),
                                  NameField(act, "GathererGroupLabel"), ObjField(act, "GathererLootContainer"),
                                  GetBoolProp(act, "bGathererCorpseCanBeRemoved") == 1);
        bool linked = false;
        if (bd && sis) {
            uint32_t one = 1;
            CallFunction(sis, L"BecomePhysical");
            CallFunction(sis, L"SetSkipExitFlag", &one, 4);
            CallFunction(sis, L"SetEscort", &bd, 4);
            CallFunction(sis, L"SetCurrentVent", &vent, 4);
            CallFunction(sis, L"SetNoVentGatherBase", &base, 4);
            CallFunction(bd, L"SetCurrentGatherer", &sis, 4);
            linked = CallFunction(bd, L"StartEscorting");
        }
        Log("rep: the host's script pair for label %s: made here from %s -> Big Daddy %s, sister %s (linked %d)", label.c_str(),
            ObjectPath(act).c_str(), bd ? ObjectPath(bd).c_str() : "(none)", sis ? ObjectPath(sis).c_str() : "(none)", linked);
        InvalidateScanIndex();
        return bd || sis;
    }
    return false;
}
// The cached index first (a level start's 30 labelled announces were 30 fresh walks of ~170k objects, 6 ms each), the
// fresh walk only when asked (right after a script spawn the index may not have the new actor yet).
void* FindByLabel(const char* cls, const std::string& label, const std::map<void*, uint16_t>& taken, bool fresh = false) {
    if (label.empty()) return nullptr;
    for (void* o : fresh ? FindObjectsOfClassFresh(cls, "", 400) : FindObjectsOfClass(cls, "", 400))
        if (ActorLive(o) && !IsBody(o) && !taken.count(o) && ActorLabel(o) == label) return o;
    return nullptr;
}

// ---- host ------------------------------------------------------------------------------------------
struct HostEnemy {
    void* actor;
    std::string path, cls;
    DWORD deadSinceMs = 0;
    DWORD seenMs = 0;  // first scanned (message 95: a guest's script spawn of a class my own scene just made)
};
std::map<uint16_t, HostEnemy> g_hEnemies;
std::map<void*, uint16_t> g_hIds;
uint16_t g_hNext = 1;
std::string g_hMap;
DWORD g_hScanMs = 0, g_hSnapMs = 0, g_hRosterMs = 0;

void SendAnnounce(uint16_t id, uint8_t to) {
    auto it = g_hEnemies.find(id);
    if (it == g_hEnemies.end()) return;
    Announce a{};
    a.id = id;
    // Bound wire strings: class, path and map never go cut (the message is not sent); mesh, label and escort that do
    // not fit go empty.
    if (!wire::Put(a.cls, it->second.cls) || !wire::Put(a.path, it->second.path) || !wire::Put(a.map, CurrentMapName())) {
        LogWireSkip("rep announce class / path / map", it->second.path);
        return;
    }
    if (void* m = GetObjectProp(it->second.actor, "Mesh")) wire::Put(a.mesh, ObjectPath(m));
    a.pos = ActorLocation(it->second.actor);
    a.yaw = static_cast<uint16_t>(YawOf(it->second.actor));
    wire::Put(a.label, ActorLabel(it->second.actor));
    if (IsA(it->second.actor, "Gatherer"))
        if (void* esc = GetObjectProp(it->second.actor, "ProtectorEscort")) wire::Put(a.escort, ObjectPath(esc));
    SendMsg(kMsgAnnounce, &a, sizeof(a), to);
}

void HostTick() {
    const DWORD now = GetTickCount();
    const std::string map = CurrentMapName();
    if (RepLevelKey() != g_hMap) {
        g_hMap = RepLevelKey();
        g_hEnemies.clear();
        g_hIds.clear();
        g_hScanMs = 0;
    }
    std::vector<FVector> players;
    LocalPlayer me = ReadLocalPlayer();
    if (!me.pawn) return;
    players.push_back(me.location);
    bool guestHere = false;
    for (const PlayerState& r : RemotePlayers())
        if (r.map == map) guestHere = true, players.push_back(r.location);
    if (!guestHere) return;
    if (now - g_hScanMs > 1000) {
        PERF_SCOPE("rep.hostscan");
        g_hScanMs = now;
        for (void* e : LevelEnemies(map)) {
            if (auto hit = g_hIds.find(e); hit != g_hIds.end()) {
                // Address reuse: a destroyed enemy's memory can hold a new actor within the same second (Education
                // 12-26 14:54:28: the intro's SpawnedBigSister_Education0 took the place of splicer id 4, so she was
                // never announced). The old id ends (the roster drops it); the new actor gets its own.
                auto he = g_hEnemies.find(hit->second);
                const std::string now_path = ObjectPath(e);
                if (he != g_hEnemies.end() && he->second.path == now_path) continue;
                Log("rep: host enemy %u (%s) is gone; %s now holds its memory: new id", hit->second,
                    he != g_hEnemies.end() ? he->second.path.c_str() : "?", now_path.c_str());
                if (he != g_hEnemies.end()) g_hEnemies.erase(he);
                g_hIds.erase(hit);
            }
            const uint16_t id = g_hNext++;
            g_hIds[e] = id;
            g_hEnemies[id] = HostEnemy{e, ObjectPath(e), ClassName(e)};
            g_hEnemies[id].seenMs = GetTickCount();
            SendAnnounce(id, kToAll);
        }
        for (auto it = g_hEnemies.begin(); it != g_hEnemies.end();) {
            if (!ActorLive(it->second.actor) || g_hIds.count(it->second.actor) == 0) {
                g_hIds.erase(it->second.actor);
                it = g_hEnemies.erase(it);
            } else {
                ++it;
            }
        }
    }
    if (now - g_hSnapMs >= 100) {
        g_hSnapMs = now;
        struct Cand {
            float d2;
            uint16_t id;
        };
        std::vector<Cand> cands;
        for (auto& kv : g_hEnemies) {
            HostEnemy& h = kv.second;
            const float hp = EnemyHealth(h.actor);
            if (hp <= 0.f) {
                if (!h.deadSinceMs) h.deadSinceMs = now;
                if (now - h.deadSinceMs > 5000) continue;  // deaths are repeated for 5 s
            }
            const FVector l = ActorLocation(h.actor);
            float best = 1e30f;
            for (const FVector& p : players) {
                const float dx = l.X - p.X, dy = l.Y - p.Y, dz = l.Z - p.Z;
                best = (std::min)(best, dx * dx + dy * dy + dz * dz);
            }
            if (best < 6000.f * 6000.f) cands.push_back(Cand{best, kv.first});
        }
        std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) { return a.d2 < b.d2; });
        std::vector<uint8_t> buf(1);
        for (size_t i = 0; i < cands.size() && i < kMaxPerSnap; ++i) {
            HostEnemy& h = g_hEnemies[cands[i].id];
            SnapEntry e{cands[i].id, ActorLocation(h.actor), static_cast<uint16_t>(YawOf(h.actor)), EnemyHealth(h.actor),
                        EnemyMaxHealth(h.actor)};
            const auto* b = reinterpret_cast<const uint8_t*>(&e);
            buf.insert(buf.end(), b, b + sizeof(e));
            ++buf[0];
        }
        // An empty snapshot still goes out (twice a second) as a heartbeat: without it the guest thinks the
        // host stopped running enemies when none are near, and wakes its own (hidden) enemies up.
        static DWORD lastEmpty = 0;
        if (buf[0]) SendMsg(kMsgSnapshot, buf.data(), buf.size(), kToAll, false);
        else if (now - lastEmpty >= 500) lastEmpty = now, SendMsg(kMsgSnapshot, buf.data(), buf.size(), kToAll, false);
    }
    if (now - g_hRosterMs > 2000) {
        g_hRosterMs = now;
        std::vector<uint16_t> ids;
        for (auto& kv : g_hEnemies) ids.push_back(kv.first);
        if (ids.size() > 480) ids.resize(480);
        SendMsg(kMsgRoster, ids.data(), ids.size() * 2, kToAll);
    }
}

void OnWhoIs(uint8_t from, const uint8_t* d, size_t n) {
    if (!IsHost()) return;
    // A guest asks about the few enemies it has no announce for: at most 32 per message and 64 a second per player.
    static std::map<uint8_t, std::pair<DWORD, int>> rate;
    auto& r = rate[from];
    const DWORD now = GetTickCount();
    if (now - r.first >= 1000) r = {now, 0};
    for (size_t i = 0, k = 0; i + 2 <= n && k < 32 && r.second < 64; i += 2, ++k, ++r.second) {
        uint16_t id;
        memcpy(&id, d + i, 2);
        SendAnnounce(id, from);
    }
}

void ReleaseForDeath(void* actor);
// ---- guest -----------------------------------------------------------------------------------------
struct Replica {
    void* actor = nullptr;
    std::string actorPath;  // ObjectPath(actor) when matched: a freed actor's memory can hold a new actor later
    std::string hostPath;
    bool spawned = false;
    FVector target{}, pos{};
    int yaw = 0;
    float hostHealth = -1.f;  // < 0: no snapshot yet
    float hostMax = 0.f;      // the host's MaxHealth (0: not known yet)
    bool maxSaid = false;     // its max put to the host's, logged once
    void* anim = nullptr;
    bool killed = false;  // released for its death: no longer driven
    DWORD killedAt = 0;  // when it was released for its death
    bool sister = false;  // a Little Sister: AI kept, only her place follows the host
    bool awake = false;   // woken (for a hit or its death): never frozen again
    bool placed = false;  // lastSet is where this copy last put it
    bool driftSaid = false;  // its drift from the host's place logged once
    FVector lastSet{};
    int lastYaw = -1;
    void* weapon = nullptr;    // its weapon here (Holder == actor), for fire events
    DWORD weaponScanMs = 0;
    FNameValue fxTag{};
    DWORD fxUntilMs = 0;  // "Fired" effect event to untrigger
    // The host's mesh, while this copy could not put it on yet (announced in the frames a level loads: the escort sister
    // spawned with no mesh at all, invisible, Ghetto tug 12-31 08:22:16). Tried again every second, up to 60 times.
    std::string meshWanted;
    DWORD meshRetryMs = 0;
    int meshTries = 0;
    bool physSaid = false;  // its fall stopped here, logged once
    bool fellOut = false;  // this copy's KillZ sent it FellOutOfWorld (dropped): put back at the next tick
};
std::map<uint16_t, Replica> g_reps;
// A live replica's max health is the host's (wire::ReplicaMaxHealth), and its death is held for the host: this copy's
// own hits, burns and falls never kill it (the game's TakeDamage clamps Health to MaxHealth: Gallery 12-31, a guest's
// Bouncer replica made by the guest's own copy of the script kept its class's 400 and one bullet took it from the
// host's 2200 to 400). Little Sisters keep their own (their harvest or rescue is the game's own on the chooser's copy).
void MirrorHostHealth(uint16_t id, Replica& r) {
    if (r.killed || r.sister || !ActorLive(r.actor)) return;
    const float hp = EnemyHealth(r.actor), localMax = EnemyMaxHealth(r.actor);
    if (localMax <= 0.f) return;  // no Pawn.MaxHealth (turrets, cameras)
    const float want = wire::ReplicaMaxHealth(r.hostMax, r.hostHealth > hp ? r.hostHealth : hp, localMax);
    if (want > 0.f && fabsf(want - localMax) > 0.01f) {
        SetEnemyMaxHealth(r.actor, want);
        if (!r.maxSaid && r.hostMax > 0.f)
            r.maxSaid = true, Log("rep: replica %u %s max health %.0f -> the host's %.0f", id, ObjectName(r.actor).c_str(), localMax, want);
    }
    if (GetBoolProp(r.actor, "bDoNotDieButTakeDamage") == 0) SetBoolProp(r.actor, "bDoNotDieButTakeDamage", true);
}
// The host's mesh for a replica that has none or lacks the Little Sister's: found now -> put on, and the body animation
// set up again for it (her GA_ clips). Gives up after 60 tries.
void RetryReplicaMesh(uint16_t id, Replica& r) {
    r.meshRetryMs = GetTickCount();
    void* mesh = nullptr;
    if (IsSisterMeshPath(r.meshWanted.c_str())) {
        mesh = SisterMesh();
    } else {
        for (void* m : FindObjectsOfClass("SkeletalMesh", r.meshWanted.substr(r.meshWanted.find_last_of('.') + 1).c_str(), 8))
            if (ObjectPath(m) == r.meshWanted) mesh = m;
    }
    if (!mesh) {
        if (++r.meshTries >= 60) {
            Log("rep: replica %u: %s never loaded here; left as it is", id, r.meshWanted.c_str());
            r.meshWanted.clear();
        }
        return;
    }
    const bool ok = SetPuppetMesh(r.actor, mesh);
    Log("rep: replica %u now wears %s (%d, try %d)", id, r.meshWanted.c_str(), ok, r.meshTries + 1);
    r.meshWanted.clear();
    if (ok && r.anim) {
        FreeBodyAnim(r.anim);
        r.anim = NewBodyAnim(r.actor, r.pos);
    }
}
std::map<std::string, uint16_t> g_byHostPath;
std::map<void*, uint16_t> g_byActor;
std::set<void*> g_hidden;
std::set<void*> g_keptLocal;  // in g_hidden but never hidden: my own summons, my sister's gather wave (their fire is theirs)
std::map<void*, std::string> g_hiddenPath;  // path of each hidden actor when it was hidden (address reuse check)
std::map<void*, DWORD> g_hiddenAtMs;          // when each local enemy was hidden (a host scene spawn arriving just after)
std::set<std::string> g_replicaMadePaths;     // level key | path of every replica this copy spawned
void DropStaleGuestPointers();
struct CollState {
    int collide, block;
};
std::map<void*, CollState> g_hiddenColl;
std::string g_gMap;
DWORD g_gMapSinceMs = 0;  // when this copy's level (g_gMap) began
DWORD g_lastSnapMs = 0, g_hideScanMs = 0, g_whoIsMs = 0;
bool g_active = false;
wire::HeldById g_heldAnnounces;  // announces that came while this level was loading (map gate closed)
std::map<uint16_t, std::pair<int, DWORD>> g_remakes;  // id -> (replicas made again, last ms) this level
std::set<uint16_t> g_givenUp;  // ids waiting after their last remake (wire::kReplicaGiveUp, logged once)
std::map<uint16_t, int> g_rosterAsks;  // id -> times asked for (WhoIs) because the roster has it and this copy does not
DWORD g_lifeCheckMs = 0;

void ResetGuest() {
    for (auto& kv : g_reps)
        if (kv.second.anim) FreeBodyAnim(kv.second.anim);
    g_reps.clear();
    g_byHostPath.clear();
    g_byActor.clear();
    g_hidden.clear();
    g_hiddenPath.clear();
    g_hiddenAtMs.clear();
    g_keptLocal.clear();
    g_hiddenColl.clear();
    g_botNoHavok.clear();
    g_remakes.clear();
    g_givenUp.clear();
    g_rosterAsks.clear();
    g_active = false;
    g_gMapSinceMs = GetTickCount();
}
// Another level instance here than the replicas belong to: they are forgotten (their actors went with that level).
void GuestLevelCheck() {
    if (RepLevelKey() == g_gMap) return;
    ResetGuest();
    g_gMap = RepLevelKey();
    // The object index can predate this level's load: the path matches missed the level's own cameras, turrets
    // and a security bot (Gulag 12-27 07:10, 8 spawned duplicates beside the level's own, which stayed live).
    InvalidateScanIndex();
}

// Map-placed enemies keep their own controller (destroying it crashed the next level load: the level's
// teardown freed something that still pointed at it). Their AI is turned down instead.
// Turned down is not off: at AILOD 0 a ShockAI's own brain (its CharacterAI resource, ticked by the pawn, not by the
// controller) still re-plans about once a second, and once it has a target it runs its attack actions. A guest's copy
// only shows the host's state, so a frozen one also gets the game's own ShockAI.DisableAI (round 19: Horde wave 10, a
// copy's MeleeThugAttackAction ran 85 times on it; EnableAI comes back with the one wake).
void SoftFreeze(void* a, bool freeze) {
    static unsigned brainOff = 0, brainOn = 0;
    if (!freeze && FunctionParmsSize(a, L"EnableAI") == 0 && CallFunction(a, L"EnableAI")) ++brainOn;
    uint8_t lod[4] = {static_cast<uint8_t>(freeze ? 0 : 3), 0, 0, 0};
    CallFunction(a, L"setAILOD", lod, sizeof(lod));
    int32_t vis = freeze ? 0 : 1;
    CallFunction(a, L"SetVisionState", &vis, sizeof(vis));
    const bool disabled = freeze && FunctionParmsSize(a, L"DisableAI") == 0 && CallFunction(a, L"DisableAI");
    if (disabled) NoteAiDisabled(a);
    if (disabled && (++brainOff <= 3 || brainOff % 50 == 0))
        Log("rep: %s frozen with its AI disabled (DisableAI; %u off, %u back on so far)", ObjectPath(a).c_str(), brainOff, brainOn);
}
// The collision an actor had before we hid it, put back as it was when it is shown. Showing used to force
// collide + block on: on actors that never collided (Gallery turrets, cameras, the scout) the native SetCollision
// then read a bad pointer (exe+0x3a0a0f, caught; 5 times on Gallery, each right after "host-controlled enemies OFF").
void Hide(void* a, bool hide) {
    const int collide = GetBoolProp(a, "bCollideActors"), block = GetBoolProp(a, "bBlockActors");
    SetBoolProp(a, "bHidden", hide);
    // Its held weapon with it: a hidden splicer's SMG stayed drawn and attached to a body no longer drawn (the guest
    // crashed at exe+0xa3dcf8, a render node leaving its freed parent's list, 2 s after "hid local enemy", 12:46).
    for (void* w : FindObjectsOfClass("Holdable", "", 2000))
        if (ActorLive(w) && (GetObjectProp(w, "Holder") == a || GetObjectProp(w, "Owner") == a)) SetBoolProp(w, "bHidden", hide);
    if (hide) {
        if (!g_hiddenColl.count(a)) g_hiddenColl[a] = {collide, block};
        if (collide == 1 || block == 1) ActorSetCollision(a, false, false);
        return;
    }
    CollState want{1, 1};
    auto it = g_hiddenColl.find(a);
    if (it != g_hiddenColl.end()) want = it->second, g_hiddenColl.erase(it);
    if (want.collide < 0 || want.block < 0) return;  // unreadable: leave it
    if (collide != want.collide || block != want.block) ActorSetCollision(a, want.collide == 1, want.block == 1);
}

void OnAnnounce(uint8_t, const uint8_t* d, size_t n) {
    if (IsHost() || n < sizeof(Announce) || !g_enabled) return;
    Announce a;
    memcpy(&a, d, sizeof(a));
    if (!wire::AllTerminated(a.cls, a.path, a.map, a.mesh, a.label, a.escort)) return;
    // This level is still loading (map gate closed: net messages are pumped during a load): a replica made now went into
    // a world that was not ready and stayed dead or frozen for the round (Ghetto tug 12-31 08:31:55, the sister replica
    // spawned 40 ms after the new pawn, 1 s before the gate opened). Kept, and made once the level is ready (GuestTick).
    if (!MapGateOpen()) {
        g_heldAnnounces.Hold(a.id, d, sizeof(Announce), GetTickCount());
        return;
    }
    const std::string map = CurrentMapName();
    if (map != a.map) return;
    // The level's first announces can come before the first guest tick of the level, whose level-change reset then
    // dropped them (Ghetto 20:10, BTGuest: 12 cameras/turrets matched, then "0 replicas" and all hidden as "not in the
    // host's game": a camera the host hacked stayed unhacked there). The reset happens here first instead.
    GuestLevelCheck();
    // Little Sisters follow their owner (the host by default) but are never frozen: a frozen sister never hears that her
    // Big Daddy died, so a guest could never adopt her when she became its turn (CanBeUsedNow stayed 0, 2026-12-24
    // 14:10-14:58). Her AI runs here; the host's position is applied each snapshot until she is this player's own
    // (world.cpp SisterOwner), then this copy drives her and the host's follows.
    const bool sister = strstr(a.cls, "Gatherer") != nullptr;
    if (g_reps.count(a.id) && ActorLive(g_reps[a.id].actor)) return;
    // Stale replica pointers first: a guest-local spawn that took a gone replica's memory must not count as taken
    // (Education 12-26 23:50:54: g1's own intro Big Sister sat in replica 15's memory, so host enemy 17 got a new one).
    DropStaleGuestPointers();
    // The host gave an enemy of this path a new id: its own level instance was reset (a save load of the same level,
    // which this copy did not reload: the level key has the map gate's generation since 6fe1d48). Live 12-31 11:44
    // (Ghetto, PTGTO0 loaded on the host): the old ids still held this copy's turrets and cameras, so the new
    // announces spawned second ones, and the level's own were hidden when the roster dropped the old ids. The replica
    // keeps its actor under the new id instead (wire::ReplicaTakesNewId).
    if (auto bp = g_byHostPath.find(a.path); bp != g_byHostPath.end() && bp->second != a.id) {
        auto old = g_reps.find(bp->second);
        if (old != g_reps.end()) {
            Replica& o = old->second;
            const bool live = o.actor && ActorLive(o.actor) && ObjectPath(o.actor) == o.actorPath;
            if (wire::ReplicaTakesNewId(live, o.killed, live && ClassName(o.actor) == a.cls)) {
                Replica moved = o;
                const uint16_t oldId = old->first;
                g_reps.erase(old);
                moved.hostHealth = -1.f;  // the new id's first snapshot sets it
                if (auto cur = g_reps.find(a.id); cur != g_reps.end() && cur->second.anim && cur->second.anim != moved.anim)
                    FreeBodyAnim(cur->second.anim);
                g_byHostPath[a.path] = a.id;
                g_byActor[moved.actor] = a.id;
                Log("rep: host enemy %u %s is host enemy %u again (the host's level was reset): %s kept", oldId, a.path, a.id,
                    ObjectPath(moved.actor).c_str());
                g_reps[a.id] = moved;
                return;
            }
        }
    }
    Replica r;
    r.hostPath = a.path;
    r.pos = r.target = a.pos;
    r.yaw = a.yaw;
    // Same path and class here (map-placed / saved enemies), else a spawn of that class.
    for (void* o : FindObjectsOfClass(a.cls, "", 400))
        if (ObjectPath(o) == a.path && ActorLive(o) && !IsBody(o) && !g_byActor.count(o) && (!a.label[0] || ActorLabel(o) == a.label))
            r.actor = o;
    static int pathDiag = 0;  // the first 20 per session
    if (!r.actor && pathDiag < 20)
        for (void* o : FindObjectsOfClass("Actor", a.path + std::string(a.path).rfind('.') + 1, 4))
            if (ObjectPath(o) == a.path && ++pathDiag)
                Log("rep: host enemy %u %s: this copy's actor of that path not taken (class %s, live %d, body %d, replica %d, "
                    "label '%s' vs host '%s')", a.id, a.path, ClassName(o).c_str(), ActorLive(o), IsBody(o), (int)g_byActor.count(o),
                    ActorLabel(o).c_str(), a.label);
    // A pair a host script spawned: found here by its label, or made here with that script's spawn action.
    if (!r.actor && a.label[0]) {
        r.actor = FindByLabel(a.cls, a.label, g_byActor);
        if (!r.actor && SpawnLinkedPairFor(a.label)) r.actor = FindByLabel(a.cls, a.label, g_byActor, true);
        if (r.actor) Log("rep: host enemy %u %s (label %s) -> this copy's %s", a.id, a.path, a.label, ObjectPath(r.actor).c_str());
    }
    // A scene that ran on both copies (a forwarded trigger, or a story script started on each) made the same enemy twice,
    // perhaps under another name or label: this copy's own local spawn of that class, hidden in the last 10 s and the
    // nearest within 3000 uu of the host's, becomes the replica instead of a new one.
    if (!r.actor && !sister) {
        float best = 3000.f * 3000.f;
        const DWORD nowMs = GetTickCount();
        for (void* o : FindObjectsOfClass(a.cls, "", 400)) {
            if (!ActorLive(o) || IsBody(o) || g_byActor.count(o) || !g_hidden.count(o) || g_keptLocal.count(o) || ClassName(o) != a.cls)
                continue;
            auto ht = g_hiddenAtMs.find(o);
            if (ht == g_hiddenAtMs.end() || nowMs - ht->second > 10000) continue;
            const FVector l = ActorLocation(o);
            const float dx = l.X - a.pos.X, dy = l.Y - a.pos.Y, dz = l.Z - a.pos.Z, d2 = dx * dx + dy * dy + dz * dz;
            if (d2 < best) best = d2, r.actor = o;
        }
        if (r.actor)
            Log("rep: host enemy %u %s (label %s) -> my own scene's %s (same class, hidden %u ms ago, %.0f uu)", a.id, a.path,
                a.label, ObjectPath(r.actor).c_str(), nowMs - g_hiddenAtMs[r.actor], sqrtf(best));
    }
    // A Little Sister is only ever matched to this copy's own (by path or label), never spawned: a spawned extra took the name
    // of a later one here (15:47: the host's Bouncer2 -> spawned "Bouncer1", Bouncer0 -> spawned "Bouncer2"), and the
    // sister turns go by name. Not found yet (level still loading): the next announce tries again.
    // But a sister the host's game made after the load (a vent or a sister spawner, a level script: Abyss PTABY2,
    // 12-27 04:11-04:29: the host had SloPro0/1, this copy none) never exists here, so after the level's first 20 s
    // (its own save-loaded and script sisters had their chance to match by path or label) she is spawned like any
    // other replica. The turns and the mirror find her by the host's name through the replica's host path.
    void* sisEscort = nullptr;
    if (!r.actor && sister) {
        if (GetTickCount() - g_gMapSinceMs < 20000) return;
        // this copy's own unmatched sister of that class first (its own vent or spawner made her under another name),
        // the nearest; her host name comes from the replica's host path
        float best = 1e30f;
        for (void* o : FindObjectsOfClass(a.cls, "", 64)) {
            if (!ActorLive(o) || g_byActor.count(o) || IsA(o, "GathererController") || SisterResolved(o) || ClassName(o) != a.cls) continue;
            const FVector l = ActorLocation(o);
            const float dx = l.X - a.pos.X, dy = l.Y - a.pos.Y, dz = l.Z - a.pos.Z, d2 = dx * dx + dy * dy + dz * dz;
            if (d2 < best) best = d2, r.actor = o;
        }
        if (r.actor) {
            g_hidden.erase(r.actor);
            SetBoolProp(r.actor, "bHidden", false);
            Log("rep: host sister %s has no copy of that name here: this copy's %s (%.0f uu) is hers", a.path,
                ObjectPath(r.actor).c_str(), sqrtf(best));
        } else {
            sisEscort = a.escort[0] ? RepFindByHostPath(a.escort) : nullptr;
            static std::set<std::string> said;
            if (said.insert(LevelKey() + "|" + a.path).second)
                Log("rep: host sister %s (%s) has no copy here: a replica is spawned (escort %s -> %s)", a.path, a.cls,
                    a.escort[0] ? a.escort : "none", sisEscort ? ObjectPath(sisEscort).c_str() : "none here");
            // a sister without her Big Daddy's link crashed this copy 7 s after the spawn (12-27 04:36:10,
            // exe+0x9fb203 reading 0x4bc): no spawn until her escort's replica is here (or she has none)
            if (a.escort[0] && !sisEscort) return;
        }
    }
    if (!r.actor) {
        void* cls = FindLoadedClass(a.cls);
        if (cls && !ClassIsChildOf(cls, "Pawn")) cls = nullptr;  // replicas are enemies: pawn classes only
        r.actor = cls ? SpawnActorOfClass(cls, a.pos, FRotator{0, a.yaw, 0}) : nullptr;
        r.spawned = r.actor != nullptr;
        if (r.actor) g_replicaMadePaths.insert(LevelKey() + "|" + ObjectPath(r.actor));
        if (!r.actor) {
            Log("rep: could not make a replica of %s (%s)", a.path, a.cls);
            return;
        }
    }
    // A direct spawn skips the spawning system that dresses the AI: use the host's mesh if it is
    // loaded here, else a splicer mesh of this map (as for player bodies).
    if (r.spawned && !GetObjectProp(r.actor, "Mesh")) {
        void* mesh = nullptr;
        if (a.mesh[0]) {
            const std::string mp = a.mesh;
            for (void* m : FindObjectsOfClass("SkeletalMesh", mp.substr(mp.find_last_of('.') + 1).c_str(), 8))
                if (ObjectPath(m) == mp) mesh = m;
        }
        if (!mesh) mesh = FallbackSplicerMesh();
        Log("rep: replica %u had no mesh -> %s (%d)", a.id, mesh ? ObjectPath(mesh).c_str() : "(none)", mesh ? SetPuppetMesh(r.actor, mesh) : 0);
    }
    // The escort / tug Little Sister (a host pawn in her mesh): a matched actor of that path keeps its own splicer mesh,
    // so hers is put on here too, before the body animation picks her clips. Not loaded here: the replica stays as is.
    if (!sister && r.actor) {
        void* cur = GetObjectProp(r.actor, "Mesh");
        if (ReplicaNeedsSisterMesh(a.mesh, cur ? ObjectPath(cur).c_str() : ""))
            if (void* m = SisterMesh())
                Log("rep: replica %u wears the host's Little Sister mesh -> %d", a.id, SetPuppetMesh(r.actor, m));
    }
    if (!sister && r.actor && a.mesh[0]) {
        void* cur = GetObjectProp(r.actor, "Mesh");
        if (!cur || ReplicaNeedsSisterMesh(a.mesh, ObjectPath(cur).c_str())) {
            r.meshWanted = a.mesh;
            Log("rep: replica %u has no %s yet: tried again each second", a.id, a.mesh);
        }
    }
    g_hidden.erase(r.actor);
    g_hiddenPath.erase(r.actor);
    g_hiddenAtMs.erase(r.actor);
    Hide(r.actor, false);
    // Like BS1: the replica keeps its own AI controller (its death, ragdoll and animation code need
    // it) but the AI is turned down; it is released right before it dies (ReleaseForDeath).
    r.sister = sister;
    // Sisters are never frozen here (the hide pass skips them), and never woken: waking a frozen sister (setAILOD 3)
    // crashed the copy seconds later at exe+0xa3fde7 three times (14:15, 14:41, 15:51).
    if (!sister) {
        SoftFreeze(r.actor, true);
        ActorSetPhysics(r.actor, 0);
        r.anim = NewBodyAnim(r.actor, a.pos);
    }
    if (sister && r.spawned) {
        // linked the way the level's pair spawn does it (SpawnLinkedPairFor): physical, no vent exit, her escort
        uint32_t one = 1;
        bool linked = false;
        if (sisEscort) {
            CallFunction(r.actor, L"BecomePhysical");
            CallFunction(r.actor, L"SetSkipExitFlag", &one, 4);
            CallFunction(r.actor, L"SetEscort", &sisEscort, 4);
            CallFunction(sisEscort, L"SetCurrentGatherer", &r.actor, 4);
            linked = GetObjectProp(r.actor, "ProtectorEscort") == sisEscort;
        } else {
            // A sister with no Big Daddy (an orphan on the host: her Big Daddy died before this copy joined, or a staged
            // one) crashed this copy on the next frame at exe+0x9fb203 reading 0x4bc (12-27 09:48:28, Ghetto
            // SpawnedGatherer_Rosie0, 34 ms after the spawn): her gatherer AI reads its escort. An orphan is stunned in the
            // game itself, but stunning the replica crashed the same way (09:54:02). The host's own spawn of her is a plain
            // spawn; the replica is left exactly so: no BecomePhysical, no SetSkipExitFlag (those are the linked pair's).
            Log("rep: sister replica %s has no escort: left as spawned (no pair setup)", ObjectPath(r.actor).c_str());
        }
        void* ctrl = GetObjectProp(r.actor, "Controller");
        Log("rep: spawned sister replica %s: controller %s, escort %s (linked %d)", ObjectPath(r.actor).c_str(),
            ctrl ? ObjectPath(ctrl).c_str() : "none", sisEscort ? ObjectPath(sisEscort).c_str() : "none", linked);
    }
    r.actorPath = ObjectPath(r.actor);
    g_byHostPath[r.hostPath] = a.id;
    g_byActor[r.actor] = a.id;
    Log("rep: host enemy %u %s -> %s %s", a.id, a.path, r.spawned ? "spawned" : "matched", ObjectPath(r.actor).c_str());
    if (auto it = g_reps.find(a.id); it != g_reps.end() && it->second.anim) FreeBodyAnim(it->second.anim);  // re-announce
    g_reps[a.id] = r;
}

void OnSnapshot(uint8_t, const uint8_t* d, size_t n) {
    if (IsHost() || n < 1 || !g_enabled) return;
    const size_t count = d[0];
    if (n < 1 + count * sizeof(SnapEntry)) return;
    g_lastSnapMs = GetTickCount();
    std::vector<uint16_t> unknown;
    for (size_t i = 0; i < count; ++i) {
        SnapEntry e;
        memcpy(&e, d + 1 + i * sizeof(SnapEntry), sizeof(e));
        auto it = g_reps.find(e.id);
        if (it == g_reps.end()) {
            unknown.push_back(e.id);
            continue;
        }
        Replica& r = it->second;
        r.target = e.pos;
        r.yaw = e.yaw;
        r.hostHealth = e.health > 0.f ? e.health : 0.f;
        r.hostMax = std::isfinite(e.maxHealth) && e.maxHealth > 0.f && e.maxHealth < 1e7f ? e.maxHealth : 0.f;
    }
    if (!unknown.empty() && GetTickCount() - g_whoIsMs > 1000) {
        g_whoIsMs = GetTickCount();
        SendMsg(kMsgWhoIs, unknown.data(), unknown.size() * 2, kToHost);
    }
}

void OnRoster(uint8_t, const uint8_t* d, size_t n) {
    if (IsHost() || !g_enabled || !MapGateOpen()) return;  // loading: the replicas' level is going or not here yet
    GuestLevelCheck();
    std::set<uint16_t> live;
    for (size_t i = 0; i + 2 <= n; i += 2) {
        uint16_t id;
        memcpy(&id, d + i, 2);
        live.insert(id);
    }
    for (auto it = g_reps.begin(); it != g_reps.end();) {
        if (!live.count(it->first)) {  // gone on the host (destroyed without a death we saw)
            Replica& r = it->second;
            if (r.spawned && ActorLive(r.actor) && ObjectPath(r.actor) == r.actorPath) DestroyActorClean(r.actor);  // with its weapon (exe+0xa3dcf8)
            if (r.anim) FreeBodyAnim(r.anim);
            g_byHostPath.erase(r.hostPath);
            g_byActor.erase(r.actor);
            it = g_reps.erase(it);
        } else {
            ++it;
        }
    }
    // Ids the host has and this copy has no replica of: asked for again (WhoIs). The host announces an enemy once, when
    // it first sees it, and again only when asked; a snapshot names only enemies within 6000 uu of a player. Live
    // 12-31 12:22 (release DLL, Ghetto): the guest's own load of the host's save (the join's LOADGAME) reset its level
    // 10 s after the first 14 announces, so it had 0 replicas and hid its own turrets and cameras as "not in the
    // host's game" until a player came near them. Each id is asked for at most wire::kMaxRosterAsks times per level.
    std::vector<uint16_t> ask;
    for (uint16_t id : live) {
        if (ask.size() >= 32) break;  // 32 per message (OnWhoIs): the rest with the next roster
        int& n = g_rosterAsks[id];
        if (!wire::RosterAskStep(g_reps.count(id) != 0, n)) continue;
        ++n;
        ask.push_back(id);
    }
    if (!ask.empty()) {
        static int said = 0;
        if (said++ < 20) Log("rep: the host's roster has %u enem%s with no replica here: asked for again", static_cast<unsigned>(ask.size()),
                             ask.size() == 1 ? "y" : "ies");
        SendMsg(kMsgWhoIs, ask.data(), ask.size() * 2, kToHost);
    }
}

void ReleaseForDeathImpl(void* actor) {
    auto it = g_byActor.find(actor);
    if (it == g_byActor.end()) return;
    auto r = g_reps.find(it->second);
    if (r == g_reps.end() || r->second.killed) return;
    r->second.killed = true;
    r->second.killedAt = GetTickCount();
    if (r->second.sister) return;  // never frozen, never woken
    SetBoolProp(actor, "bDoNotDieButTakeDamage", false);  // its death was held for the host: the host's has come
    if (!r->second.awake) SoftFreeze(actor, false);
    r->second.awake = true;
    ActorSetPhysics(actor, 1);  // PHYS_Walking: the death code takes it from here (ragdoll)
}
void ReleaseForDeath(void* actor) { ReleaseForDeathImpl(actor); }

// ---- enemy weapon fire -----------------------------------------------------------------------------
// GUEST: a soft-frozen turret, camera or bot still ran its own firing (sound, muzzle flash, tracers; the
// damage was already dropped). While the host runs the enemies, every weapon whose Holder is a replica or
// a hidden local enemy skips its firing functions. The host's enemies still hurt the guest through its
// body on the host (combat.cpp message 81).
// HOST: each Weapon.InitiateDamage of a host enemy (a shot or swing landing) is sent as a fire event (94);
// the guest plays it on the replica's weapon: "Fired" + "FiredSound" effect events, the fired emitters and
// a tracer to the host's trace end (BS1 rep.cpp PlayFire). Damage is never dealt by the replica.
const wchar_t* const kFireFns[] = {L"BeginFiring", L"InitiateDamage", L"SpawnOnFiredEmitters",
                                   L"PlayWeaponFiringAnimations", L"RunOnFiredEmitters"};
std::set<void*> g_fireHooked, g_initiateFns;
unsigned g_firesBlocked = 0, g_firesSent = 0, g_firesPlayed = 0;
bool g_playingFire = false;
struct PendingFire {
    void* weapon;
    uint16_t id;
    FVector prevEnd;
};
std::vector<PendingFire> g_pendingFires;
std::map<uint16_t, DWORD> g_lastFireMs;
void* WeaponHolder(void* w) {
    void* h = GetObjectProp(w, "Holder");
    if (!h) h = GetObjectProp(w, "Instigator");
    if (!h) h = GetObjectProp(w, "Owner");
    return h;
}
FVector VecProp(void* o, const char* name) {
    const int off = FindPropertyOffset(o, name);
    return off >= 0 ? *reinterpret_cast<FVector*>(static_cast<uint8_t*>(o) + off) : FVector{};
}
bool OnEnemyWeaponFire(void* self, void* func, void* /*parms*/) {
    if (!self || g_playingFire) return false;
    void* owner = WeaponHolder(self);
    if (!owner) return false;
    // A player's body never fires its own weapon (every copy, every mode): the body is a splicer pawn whose own
    // weapon kept firing its SMG stimuli at the local player every 1.6 s with no controller (17:02-17:12). The
    // real player's shots reach others through the damage messages only.
    if (IsBody(owner)) {
        static unsigned n = 0;
        if (n++ % 50 == 0) Log("rep: %s of player body %s skipped (%u so far)", ObjectPath(func).c_str(), ObjectPath(owner).c_str(), n);
        return true;
    }
    if (IsHost()) {
        if (!g_initiateFns.count(func)) return false;
        auto it = g_hIds.find(owner);
        if (it == g_hIds.end() || g_pendingFires.size() >= 64) return false;
        g_pendingFires.push_back({self, it->second, VecProp(self, "LastTraceFireEnd")});
        return false;
    }
    if (!g_active || (!g_byActor.count(owner) && !g_hidden.count(owner)) || g_keptLocal.count(owner)) return false;
    if (++g_firesBlocked % 50 == 1)
        Log("rep: firing of %s (enemy %s) blocked here (%u so far)", ObjectPath(self).c_str(), ObjectPath(owner).c_str(),
            g_firesBlocked);
    return true;
}
void FlushHostFires() {
    if (g_pendingFires.empty()) return;
    std::vector<PendingFire> v;
    v.swap(g_pendingFires);
    const DWORD now = GetTickCount();
    for (auto& f : v) {
        if (!g_hEnemies.count(f.id) || !ObjectInGObjects(f.weapon)) continue;
        DWORD& last = g_lastFireMs[f.id];
        if (now - last < 60) continue;
        last = now;
        FireMsg m{};
        m.id = f.id;
        m.end = VecProp(f.weapon, "LastTraceFireEnd");
        if (IsA(f.weapon, "AIMeleeWeapon")) m.flags |= 1;
        if ((m.end.X != f.prevEnd.X || m.end.Y != f.prevEnd.Y || m.end.Z != f.prevEnd.Z) && (m.end.X != 0.f || m.end.Y != 0.f))
            m.flags |= 2;
        SendMsg(kMsgFire, &m, sizeof(m), kToAll, false);
        if (++g_firesSent % 100 == 1) Log("rep: host enemy %u fired (%u fire events sent)", f.id, g_firesSent);
    }
}
bool TriggerFx(void* actor, const char* event, const FNameValue& tag, bool on) {
    FNameValue ev;
    if (!LookupName(event, ev)) return false;
    const wchar_t* fn = on ? L"TriggerEffectEvent" : L"UnTriggerEffectEvent";
    const int size = FunctionParmsSize(actor, fn);
    if (size < 16 || size > 128) return false;
    uint8_t parms[128] = {};
    memcpy(parms, &ev, 8);
    if (on) {
        if (size < 60) return false;
        const FVector l = ActorLocation(actor);
        memcpy(parms + 16, &l, 12);             // EventLocation
        memcpy(parms + 52, &tag, 8);            // ReferenceTag
    } else {
        memcpy(parms + 8, &tag, 8);             // ReferenceTag
    }
    return CallFunction(actor, fn, parms, static_cast<size_t>(size));
}
void* ReplicaWeapon(Replica& r) {
    if (r.weapon && ObjectInGObjects(r.weapon) && WeaponHolder(r.weapon) == r.actor) return r.weapon;
    r.weapon = nullptr;
    const DWORD now = GetTickCount();
    if (now - r.weaponScanMs < 2000) return nullptr;
    r.weaponScanMs = now;
    for (void* w : FindObjectsOfClass("Weapon", "", 600))
        if (WeaponHolder(w) == r.actor) return r.weapon = w;
    return nullptr;
}
void OnFire(uint8_t from, const uint8_t* d, size_t n) {
    if (IsHost() || from != 0 || n < sizeof(FireMsg) || !g_active) return;
    FireMsg m;
    memcpy(&m, d, sizeof(m));
    auto it = g_reps.find(m.id);
    if (it == g_reps.end() || it->second.killed || !ActorLive(it->second.actor)) return;
    Replica& r = it->second;
    if (m.flags & 1) return;  // melee: no muzzle effects
    void* w = ReplicaWeapon(r);
    if (!w) return;
    FNameValue tag{};
    if (void* ammo = GetObjectProp(w, "CurrentAmmoSelection")) {
        const std::string p = ObjectPath(ammo);
        LookupName(p.substr(p.find_last_of('.') + 1).c_str(), tag);
    }
    g_playingFire = true;
    if (r.fxUntilMs) TriggerFx(w, "Fired", r.fxTag, false);
    const bool a = TriggerFx(w, "Fired", tag, true);
    const bool b = TriggerFx(w, "FiredSound", tag, true);
    bool c = false, t = false;
    if (FunctionParmsSize(w, L"RunOnFiredEmitters") == 8) c = CallFunction(w, L"RunOnFiredEmitters", &tag, 8);
    if ((m.flags & 2) && FunctionParmsSize(w, L"RunTracerEmitters") == 32) {
        struct {
            FNameValue ammo;
            FVector s, e;
        } q{tag, ActorLocation(w), m.end};
        t = CallFunction(w, L"RunTracerEmitters", &q, sizeof(q));
    }
    g_playingFire = false;
    r.fxTag = tag;
    r.fxUntilMs = GetTickCount() + 120;
    if (++g_firesPlayed % 100 == 1)
        Log("rep: replica %u fired (%s): Fired=%d sound=%d emitters=%d tracer=%d (%u played)", m.id, ObjectPath(w).c_str(), a, b,
            c, t, g_firesPlayed);
}
void UntriggerFires() {
    const DWORD now = GetTickCount();
    for (auto& kv : g_reps) {
        Replica& r = kv.second;
        if (!r.fxUntilMs || static_cast<int>(now - r.fxUntilMs) < 0) continue;
        r.fxUntilMs = 0;
        if (r.weapon && ObjectInGObjects(r.weapon)) {
            g_playingFire = true;
            TriggerFx(r.weapon, "Fired", r.fxTag, false);
            g_playingFire = false;
        }
    }
}
bool g_fireHooksOn = true;  // !rep fires on|off (testing)
void HookEnemyWeapons() {
    static DWORD last = 0;
    const DWORD now = GetTickCount();
    static std::string level;
    static bool more = false;  // classes left over by the per-call budget: the next call comes at once
    if ((!more && now - last < 3000) || !EnsureScriptHook()) return;
    last = now;
    more = false;
    static std::set<void*> classesDone;  // one function lookup per weapon class (it was per weapon, 3.6 ms every 3 s)
    if (level != LevelKey()) level = LevelKey(), g_fireHooked.clear(), g_initiateFns.clear(), classesDone.clear();
    int newClasses = 0;
    for (void* w : FindObjectsOfClass("Weapon", "", 600)) {
        void* wc = nullptr;
        memcpy(&wc, static_cast<uint8_t*>(w) + 0x30, 4);  // UObject.Class (kObjClass)
        if (classesDone.count(wc)) continue;
        // at most 3 new weapon classes a call: a level's first call did them all in one frame (6-7 ms, round 10)
        if (newClasses >= 3) { more = true; break; }
        ++newClasses;
        classesDone.insert(wc);
        for (const wchar_t* fn : kFireFns) {
            void* f = FindFunctionObject(w, fn);
            if (!f || g_fireHooked.count(f)) continue;
            g_fireHooked.insert(f);
            if (wcscmp(fn, L"InitiateDamage") == 0) g_initiateFns.insert(f);
            HookScriptFunction(f, &OnEnemyWeaponFire);
            Log("rep: watching %s firing function %p (%ls)", ClassName(w).c_str(), f, fn);
        }
    }
}

bool IsMySummonImpl(void* e) {
    return e && !g_byActor.count(e) && (IsA(e, "InsectSwarm") || IsA(e, "DecoyHuman"));
}

double g_repMs[4] = {};  // guest tick cost: hide scan, replicas, other (stress test profiling)
void GuestTickImpl(float dt);
void GuestTick(float dt) {
    LARGE_INTEGER f, a, b;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&a);
    GuestTickImpl(dt);
    QueryPerformanceCounter(&b);
    g_repMs[3] += (b.QuadPart - a.QuadPart) * 1000.0 / f.QuadPart;
    static DWORD t0 = GetTickCount();
    if (GetTickCount() - t0 >= 30000) {
        Log("rep perf (ms/30 s): tick %.0f = hide scan %.0f + replicas %.0f (%u replicas)", g_repMs[3], g_repMs[0], g_repMs[1],
            static_cast<unsigned>(g_reps.size()));
        for (double& x : g_repMs) x = 0;
        t0 = GetTickCount();
    }
}
// GUEST: a replica or hidden actor whose memory now holds another actor (a destroyed enemy's address reused by a new
// spawn). Education 12-26 14:54:28: g1's script spawned the intro Big Sister where the splicer replica of host enemy 4
// had been; she counted as that replica (her firing was blocked, she was never hidden) and when the host's splicer died
// she was killed here as "host enemy 4", which completed EDU_KillBigSister in 6 s. The replica lets go of the memory
// (not driven, not killed or destroyed by host news); the new actor is scanned like any other.

// ---- script spawns from a guest's trigger (message 95) ---------------------------------------------------------------
// Education 12-26 14:54: g1 entered BigSisIntroTV; the host fired it too (d09cc34), but the intro's Big Sister existed on
// g1's copy only. A labelled enemy (a script spawn: SpawnScriptedAI gives it the action's label) that appears here within
// 30 s of a trigger this guest fired is reported to the host. The host waits 3 s for its own script to make it; if it has
// no actor with that label, it makes one with the level's own spawn action for that label (SpawningManager.SpawnScriptedAI,
// forced), else a plain spawn at the guest's place with the label set. Its announce carries the label, so this guest's
// own one becomes the replica (OnAnnounce: FindByLabel) and the other guests get one too.
std::set<std::string> g_spawnReported;
void MaybeReportScriptSpawn(void* e) {
    if (g_replicaMadePaths.count(LevelKey() + "|" + ObjectPath(e))) {
        Log("rep: %s is a replica I made for a host enemy, not my script's spawn: not reported", ObjectPath(e).c_str());
        return;
    }
    const std::string label = ActorLabel(e);
    const DWORD now = GetTickCount();
    if (label.empty() || label == "None" || now - g_gMapSinceMs < 20000 || TriggerSentAgeMs() > 30000) return;
    // Not Big Daddies (their pairs have their own path: SpawnLinkedPairFor) or Security Bots (alarms: message 105).
    const std::string cls = ClassName(e);
    for (const char* k : {"Bouncer", "Rosie", "Daddy", "Protector", "Rumbler", "Lancer", "Alpha", "Gatherer", "SecurityBot", "Turret", "Camera"})
        if (cls.find(k) != std::string::npos) return;
    const std::string path = ObjectPath(e);
    if (!g_spawnReported.insert(LevelKey() + "|" + path).second) return;
    ScriptSpawnMsg m{};
    if (!wire::Put(m.cls, ClassName(e)) || !wire::Put(m.label, label) || !wire::Put(m.map, CurrentMapName())) {
        LogWireSkip("rep script spawn class / label / map", label);  // never a cut name
        return;
    }
    wire::Put(m.path, path);  // for the host's log only: empty if it does not fit
    if (void* mesh = GetObjectProp(e, "Mesh")) wire::Put(m.mesh, ObjectPath(mesh));
    m.pos = ActorLocation(e);
    m.yaw = static_cast<uint16_t>(YawOf(e));
    SendMsg(kMsgScriptSpawn, &m, sizeof(m), kToHost);
    Log("rep: my level script spawned %s (label %s) %u ms after my trigger: asked the host to have it too", path.c_str(),
        label.c_str(), TriggerSentAgeMs());
}
struct PendingSpawn {
    ScriptSpawnMsg m;
    uint8_t from;
    DWORD atMs;
    bool farFromSender;  // not near its sender: only checked (my own script's copy), never made here
};
std::vector<PendingSpawn> g_pendingSpawns;
std::set<std::string> g_spawnsMade;  // level key | label: made once
bool AnyActorWithLabel(const std::string& label) {
    for (void* o : FindObjectsOfClass("BaseShockAI", "", 4000))
        if (ObjectInGObjects(o) && !IsBody(o) && ActorLabel(o) == label) return true;
    return false;
}
// The level's spawn action for this label: an Action* object with a NameProperty equal to it (not a location or group
// label) and an AI class property. Its spawn location label is the property of the same stem ending in
// "SpawnLocationLabel" (ProtectorLabel -> ProtectorSpawnLocationLabel), else any "*LocationLabel".
void* SpawnLikeLevelAction(const std::string& label, void* fallbackCls, std::string& how) {
    const std::string pre = CurrentMapName() + ".";
    for (void* act : FindObjectsOfClass("Object", "Action", 40000)) {
        if (ObjectName(act).rfind("Action", 0) != 0 || ObjectPath(act).compare(0, pre.size(), pre) != 0) continue;
        std::vector<std::pair<std::string, std::string>> props;  // name, type
        for (const std::string& d : DescribeProperties(act, "")) {
            const size_t dot = d.find('.'), sp = d.find(' ');
            if (dot == std::string::npos || sp == std::string::npos || sp < dot) continue;
            props.push_back({d.substr(dot + 1, sp - dot - 1), d.substr(sp + 1, d.find(' ', sp + 1) - sp - 1)});
        }
        std::string labelProp;
        for (auto& pr : props)
            if (pr.second == "NameProperty" && pr.first.find("Label") != std::string::npos && pr.first.find("Location") == std::string::npos &&
                pr.first.find("Group") == std::string::npos && NameEntryText(NameField(act, pr.first.c_str())) == label)
                labelProp = pr.first;
        if (labelProp.empty()) continue;
        void* cls = nullptr;
        for (int pass = 0; pass < 2 && !cls; ++pass)  // an AI class property ("...ToSpawn", "...Type", "AIClass") first
            for (auto& pr : props)
                if (pr.second == "ClassProperty" && !cls &&
                    (pass == 1 || pr.first.find("Spawn") != std::string::npos || pr.first.find("Type") != std::string::npos ||
                     pr.first.find("AIClass") != std::string::npos))
                    cls = ObjField(act, pr.first.c_str());
        if (!cls) cls = fallbackCls;
        const std::string stem = labelProp.substr(0, labelProp.rfind("Label"));
        FNameValue loc{}, group{};
        bool haveLoc = false;
        for (auto& pr : props) {
            if (pr.second != "NameProperty") continue;
            if (pr.first == stem + "SpawnLocationLabel" || (!haveLoc && pr.first.find("LocationLabel") != std::string::npos))
                loc = NameField(act, pr.first.c_str()), haveLoc = true;
            if (pr.first == stem + "GroupLabel") group = NameField(act, pr.first.c_str());
        }
        void* level = ObjField(ObjField(act, "parentScript"), "Level");
        void* mgr = ObjField(level, "SpawningManager");
        if (!mgr) {
            for (void* m : FindObjectsOfClass("SpawningManager", "", 16))
                if (ObjectPath(m).compare(0, pre.size(), pre) == 0) mgr = m;
        }
        if (!mgr || !cls) continue;
        void* got = SpawnScripted(mgr, cls, loc, NameField(act, labelProp.c_str()), group, nullptr, 0);
        how = ObjectPath(act) + "." + labelProp + " (location " + NameEntryText(loc) + ")";
        if (got) return got;
    }
    return nullptr;
}
void OnScriptSpawnMsg(uint8_t from, const uint8_t* d, size_t n) {
    if (!IsHost() || n < sizeof(ScriptSpawnMsg) || g_pendingSpawns.size() > 16) return;
    PendingSpawn p{};
    memcpy(&p.m, d, sizeof(p.m));
    if (!wire::AllTerminated(p.m.cls, p.m.label, p.m.path, p.m.map, p.m.mesh)) return;
    if (!wire::SaneState(p.m.pos.X, p.m.pos.Y, p.m.pos.Z, 0, 0, 0)) return;
    {
        // Near the guest that reports it (its own level script), and at most 48 per player and level.
        bool nearSender = false;
        for (const PlayerState& r : RemotePlayers())
            if (r.id == from) {
                const float dx = r.location.X - p.m.pos.X, dy = r.location.Y - p.m.pos.Y, dz = r.location.Z - p.m.pos.Z;
                nearSender = dx * dx + dy * dy + dz * dz <= 12000.f * 12000.f;
            }
        static std::string level;
        static std::map<uint8_t, int> count;
        if (level != LevelKey()) level = LevelKey(), count.clear();
        if (++count[from] > 48) {
            Log("rep: player %u's script spawn %s refused (too many on this level)", from, p.m.path);
            return;
        }
        // A level script spawns at its own marker, which can be far from the player who set it off (Ghetto's market
        // brute, 12-30 18:50): checked like any other (my own script's copy is the usual outcome), never made here.
        p.farFromSender = !nearSender;
    }
    p.from = from;
    p.atMs = GetTickCount();
    Log("rep: player %u's level script spawned %s (label %s): checked here in 3 s", from, p.m.path, p.m.label);
    g_pendingSpawns.push_back(p);
}
// A live host enemy of that class first seen in the 15 s before the guest's message (or up to its 3 s wait).
// Within 6000 uu of the guest's spawn (the same scene's marker; not an unrelated enemy of that class elsewhere).
const HostEnemy* MySceneSpawnOfClass(const char* cls, DWORD atMs, const FVector& at) {
    for (auto& kv : g_hEnemies) {
        const HostEnemy& h = kv.second;
        if (h.cls != cls || !h.seenMs || !ActorLive(h.actor) || IsBody(h.actor)) continue;
        const FVector l = ActorLocation(h.actor);
        const float dx = l.X - at.X, dy = l.Y - at.Y, dz = l.Z - at.Z;
        if (dx * dx + dy * dy + dz * dz > 6000.f * 6000.f) continue;
        const int age = static_cast<int>(atMs - h.seenMs);
        if (age >= -3500 && age <= 15000) return &h;
    }
    return nullptr;
}
// Host: one actor per scripted label, whoever's scene runs first (live 12-30 Prelude-2: the host made g1's Big Sister
// 3 s after g1's report, and its own scene, run from g1's forwarded trigger, made a second one about 19 s later. The
// two fought, and the scene's end destroyed the one g1 had killed: exe+0xa3dcf8 in ShockAI.DestroyCommander, a host
// crash). The other direction is AnyActorWithLabel below. Here: the host's own SpawningManager.SpawnScriptedAI for a
// label whose actor was made for a guest, still alive, is skipped and hands back that actor (by identity, not timing).
std::map<std::string, void*> g_madeForGuest;  // LevelKey|label -> the actor made here for a guest's script
bool g_inOwnSpawn = false;                     // our own SpawnScripted call for a guest
bool OnSpawnScriptedAI(void*, void*, void* parms) {
    if (g_inOwnSpawn || !parms || !IsHost()) return false;
    FNameValue lb{};
    memcpy(&lb, static_cast<uint8_t*>(parms) + 12, sizeof(lb));
    const std::string label = NameEntryText(lb);
    if (label.empty() || label == "None") return false;
    auto it = g_madeForGuest.find(LevelKey() + "|" + label);
    if (it == g_madeForGuest.end()) return false;
    void* a = it->second;
    if (!a || !ObjectInGObjects(a) || !ActorLive(a) || ActorLabel(a) != label) {
        g_madeForGuest.erase(it);
        return false;
    }
    memcpy(static_cast<uint8_t*>(parms) + 80, &a, 4);
    Log("rep: my scene's spawn of label %s skipped: %s, made for a guest's script, stands in", label.c_str(), ObjectPath(a).c_str());
    return true;
}
void HookSpawnScriptedAI(void* mgr) {
    static void* hooked = nullptr;
    if (!mgr || !EnsureScriptHook() || FunctionParmsSize(mgr, L"SpawnScriptedAI") != 84) return;
    void* f = FindFunctionObject(mgr, L"SpawnScriptedAI");
    if (!f || f == hooked) return;
    hooked = f;
    HookScriptFunction(f, &OnSpawnScriptedAI);
    Log("rep: watching %s for scripted spawns made for guests", ObjectPath(f).c_str());
}
void HostPendingSpawns() {
    const DWORD now = GetTickCount();
    for (auto it = g_pendingSpawns.begin(); it != g_pendingSpawns.end();) {
        if (now - it->atMs < 3000) {
            ++it;
            continue;
        }
        const ScriptSpawnMsg m = it->m;
        const uint8_t from = it->from;
        const DWORD it_atMs = it->atMs;
        const bool it_far = it->farFromSender;
        it = g_pendingSpawns.erase(it);
        const std::string label = m.label, key = LevelKey() + "|" + label;
        if (CurrentMapName() != m.map || ModesAny()) {
            Log("rep: player %u's spawn %s: not on this map / a mode is running", from, m.path);
        } else if (AnyActorWithLabel(label)) {
            Log("rep: player %u's spawn %s (label %s): my own script made it too", from, m.path, label.c_str());
        } else if (const HostEnemy* mine = MySceneSpawnOfClass(m.cls, it_atMs, m.pos)) {
            // The trigger ran here too (8610889 forwards guest fires) and my scene made that enemy under its own label:
            // the guest's copy matches it (OnAnnounce, same class), so a second one is not made.
            Log("rep: player %u's spawn %s (label %s): my own scene made %s (same class) %u ms before: not made again", from,
                m.path, label.c_str(), mine->path.c_str(), it_atMs - mine->seenMs);
        } else if (it_far) {
            Log("rep: player %u's spawn %s (label %s): far from that player and not made by my own script: not made here", from,
                m.path, label.c_str());
        } else if (!g_spawnsMade.insert(key).second) {
            Log("rep: player %u's spawn %s (label %s): made here once already on this level", from, m.path, label.c_str());
        } else {
            void* cls = FindLoadedClass(m.cls);
            if (cls && !ClassIsChildOf(cls, "Pawn")) {
                Log("rep: player %u's spawn %s names class %s, not a pawn: not made", from, m.path, m.cls);
                cls = nullptr;
            }
            std::string how = "a plain spawn";
            g_inOwnSpawn = true;
            void* got = SpawnLikeLevelAction(label, cls, how);
            g_inOwnSpawn = false;
            // The level's action can place it at "Player", the host's own pawn (Education 17:32:55: the intro Big Sister
            // came at the host's place, 2900+ uu from g1, who had entered BigSisIntroTV). It goes where the guest's
            // script put it.
            if (got) {
                const FVector at = ActorLocation(got);
                const float dx = at.X - m.pos.X, dy = at.Y - m.pos.Y, dz = at.Z - m.pos.Z;
                if (dx * dx + dy * dy + dz * dz > 1000.f * 1000.f) {
                    const bool mv = MoveActorTo(got, m.pos, false) || MoveActorTo(got, m.pos, true);
                    Log("rep: player %u's spawn %s came %.0f uu from that player's: moved there -> %d", from, m.path,
                        sqrtf(dx * dx + dy * dy + dz * dz), mv);
                }
            }
            if (!got && cls) {
                how = "a plain spawn at the guest's place";
                got = SpawnActorOfClass(cls, m.pos, FRotator{0, m.yaw, 0});
                FNameValue nv;
                const int off = got ? CheckedPropOffset(got, "Label", "NameProperty", sizeof(nv)) : -1;
                if (off >= 0 && LookupName(label.c_str(), nv)) memcpy(static_cast<uint8_t*>(got) + off, &nv, sizeof(nv));
                if (got && !GetObjectProp(got, "Mesh")) {  // the guest's mesh if it is loaded here
                    void* mesh = nullptr;
                    const std::string mp = m.mesh;
                    if (!mp.empty())
                        for (void* o : FindObjectsOfClass("SkeletalMesh", mp.substr(mp.find_last_of('.') + 1).c_str(), 8))
                            if (ObjectPath(o) == mp) mesh = o;
                    if (!mesh && cls && std::string(m.cls).find("Spawned") == 0 && std::string(m.cls).find("Human") != std::string::npos)
                        mesh = FallbackSplicerMesh();
                    if (mesh) SetPuppetMesh(got, mesh);
                }
            }
            Log("rep: player %u's level script spawned %s (label %s), my script did not: made here by %s -> %s", from, m.path,
                label.c_str(), how.c_str(), got ? ObjectPath(got).c_str() : "(failed)");
            if (got) {
                InvalidateScanIndex();
                g_madeForGuest[key] = got;
                for (void* mg : FindObjectsOfClass("SpawningManager", "", 16)) HookSpawnScriptedAI(mg);
            }
        }
    }
}
// GUEST: this player's own adopted Little Sister set down at a corpse (deployed, not done): the splicers that come for her
// are the gather wave of this copy's level script; the host's game has no such wave (her gather runs here). Hiding them
// ("not in the host's game") left the gather unfinished: 12-26 coop_59812 / coop_9728, "hid local enemy
// SpawnedCeilingCrawler_Gallery_Harlequin0" right after the deploy, then "did not finish". A new local enemy within
// 4000 uu of her while she gathers is kept here and fights this player (the other copies do not see it).
void* MyGatheringSisterNear(void* e) {
    const FVector el = ActorLocation(e);
    for (void* g : FindObjectsOfClass("Gatherer", "", 32)) {
        if (!ActorLive(g) || SisterOwner(ObjectName(g)) != LocalPlayerId()) continue;
        if (GetBoolProp(g, "bIsBeingCarried") == 1 || !GetObjectProp(g, "AdoptionDeployedBooty") ||
            GetBoolProp(g, "bDoneDeployedGathering") == 1)
            continue;
        const FVector l = ActorLocation(g);
        const float dx = l.X - el.X, dy = l.Y - el.Y, dz = l.Z - el.Z;
        if (dx * dx + dy * dy + dz * dz < 4000.f * 4000.f) return g;
    }
    return nullptr;
}
void DropStaleGuestPointers() {
    for (auto& kv : g_reps) {
        Replica& r = kv.second;
        if (!r.actor || r.actorPath.empty() || !ActorLive(r.actor)) continue;
        const std::string now_path = ObjectPath(r.actor);
        if (now_path == r.actorPath) continue;
        Log("rep: replica %s of host enemy %u is gone; %s now holds its memory: let go", r.actorPath.c_str(), kv.first,
            now_path.c_str());
        // Only if that memory is still registered as this replica: it can hold another host enemy's new replica (Education
        // 12-26 23:50:54: replica 17's Big Sister was made where replica 4's splicer had been; erasing its entry here made it
        // a "local enemy", hidden and reported to the host as this guest's script spawn: two Big Sisters everywhere).
        auto ba = g_byActor.find(r.actor);
        if (ba != g_byActor.end() && ba->second == kv.first) g_byActor.erase(ba);
        if (r.anim) FreeBodyAnim(r.anim), r.anim = nullptr;
        r.actor = nullptr;
        // Dead on the host: left dead. Alive there: no actor here, so the life check makes it again.
        if (r.hostHealth == 0.f) r.killed = true;
    }
    for (auto it = g_hidden.begin(); it != g_hidden.end();) {
        auto p = g_hiddenPath.find(*it);
        if (p != g_hiddenPath.end() && ActorLive(*it) && ObjectPath(*it) != p->second) {
            Log("rep: hidden %s is gone; %s now holds its memory: scanned again", p->second.c_str(), ObjectPath(*it).c_str());
            g_hiddenPath.erase(p);
            g_keptLocal.erase(*it);
            it = g_hidden.erase(it);
        } else {
            ++it;
        }
    }
}
// Replicas the host still has whose actor here is gone (freed, deleted, or in a level instance that was replaced):
// dropped and asked for again (93), so the host's announce makes them anew in this level (wire::ReplicaLifeStep).
// Before, such a replica stayed in the table for the round: never moved, never made again ("live 0", 12-31 tug).
void CheckReplicaLife(DWORD now) {
    if (now - g_lifeCheckMs < 500) return;
    g_lifeCheckMs = now;
    LocalPlayer me = ReadLocalPlayer();
    void* myLevel = me.pawn ? ActorXLevel(me.pawn) : nullptr;
    if (!myLevel) return;
    std::vector<uint16_t> ask;
    for (auto it = g_reps.begin(); it != g_reps.end();) {
        Replica& r = it->second;
        const bool live = r.actor && ActorLive(r.actor);
        const bool here = live && ActorXLevel(r.actor) == myLevel;
        auto& rm = g_remakes[it->first];
        const wire::ReplicaLife step = wire::ReplicaLifeStep(live, here, r.killed, rm.first, now - rm.second);
        if (step == wire::kReplicaGiveUp && g_givenUp.insert(it->first).second)
            Log("rep: replica %u %s is gone here again after %d remakes: waits, made again %u s after the last", it->first,
                r.hostPath.c_str(), rm.first, wire::kReplicaRetryMs / 1000);
        if (step == wire::kReplicaRetry && ask.size() < 32) {
            g_givenUp.erase(it->first);
            Log("rep: replica %u %s: a new round of remakes", it->first, r.hostPath.c_str());
            rm.first = 0;
        }
        if ((step != wire::kReplicaRemake && step != wire::kReplicaRetry) || ask.size() >= 32) {  // 32 per message (OnWhoIs): the rest next time
            ++it;
            continue;
        }
        Log("rep: replica %u %s is gone here (%s) but not on the host: made again", it->first, r.hostPath.c_str(),
            !live ? "actor not live" : "actor in another level");
        ++rm.first;
        rm.second = now;
        if (r.anim) FreeBodyAnim(r.anim);
        auto hp = g_byHostPath.find(r.hostPath);
        if (hp != g_byHostPath.end() && hp->second == it->first) g_byHostPath.erase(hp);
        auto ba = g_byActor.find(r.actor);
        if (ba != g_byActor.end() && ba->second == it->first) g_byActor.erase(ba);
        ask.push_back(it->first);
        it = g_reps.erase(it);
    }
    if (!ask.empty()) SendMsg(kMsgWhoIs, ask.data(), ask.size() * 2, kToHost);
}
void GuestTickImpl(float dt) {
    LARGE_INTEGER qf, qa, qb;
    QueryPerformanceFrequency(&qf);
    const DWORD now = GetTickCount();
    const std::string map = CurrentMapName();
    GuestLevelCheck();
    // Announces held while the level loaded: made now that it is ready.
    if (g_heldAnnounces.Size()) {
        const auto held = g_heldAnnounces.Take(now);
        Log("rep: %u host enemy announce(s) held while this level loaded: applied now", static_cast<unsigned>(held.size()));
        for (const auto& m : held) OnAnnounce(0, m.data(), m.size());
    }
    CheckReplicaLife(now);
    const bool active = g_lastSnapMs && now - g_lastSnapMs < 3000;
    if (active != g_active) {
        g_active = active;
        Log("rep: host-controlled enemies %s (%u replicas)", active ? "ON" : "OFF", static_cast<unsigned>(g_reps.size()));
    }
    static DWORD offSince = 0;
    if (!active) {
        if (!offSince) offSince = now;
        // Shown again but not woken (the freeze rule, docs/progress.md: a frozen actor is never woken except to
        // die): they stay where they are, inert, until the host's enemies come back. Only after 10 s without
        // snapshots: a host hitch (save, load of a stream) gave 3 s gaps, and they were hidden again 0.3 s later.
        if (now - offSince > 10000 && !g_hidden.empty()) {
            Log("rep: no host snapshots for 10 s: showing %u hidden local enemies", static_cast<unsigned>(g_hidden.size()));
            for (void* a : g_hidden)
                if (ActorLive(a)) Hide(a, false);
            g_hidden.clear();
            g_hiddenPath.clear();
            g_keptLocal.clear();
        }
        return;
    }
    offSince = 0;
    // The guest's own enemies (not replicas) are hidden and frozen.
    QueryPerformanceCounter(&qa);
    if (now - g_hideScanMs > 1000) {
        PERF_SCOPE("rep.hidescan");
        g_hideScanMs = now;
        DropStaleGuestPointers();
        int hiddenNow = 0;  // a level start hid ~20 at once in one frame (11-13 ms): 6 a pass, the next pass in 100 ms
        for (void* e : LevelEnemies(map)) {
            if (g_byActor.count(e) || g_hidden.count(e)) continue;
            if (hiddenNow >= 6) {
                g_hideScanMs = now - 900;
                break;
            }
            // Its host path already has a replica (a spawned one: this actor was not matched to it): a stray copy of a
            // host enemy. Gulag 12-27 06:57: the host's SecurityBot_Gulag0 got a spawned replica and the guest's own
            // Gulag0 stayed live and unfrozen for the whole level, fighting replicas with its own AI.
            if (auto hp = g_byHostPath.find(ObjectPath(e)); hp != g_byHostPath.end()) {
                auto rp = g_reps.find(hp->second);
                if (rp == g_reps.end() || !rp->second.actor || rp->second.actor == e || !ActorLive(rp->second.actor)) continue;
                Log("rep: local %s is not the replica of the host's (that is %s): hidden as a stray copy", ObjectPath(e).c_str(),
                    ObjectPath(rp->second.actor).c_str());
            }
            if (IsA(e, "Gatherer")) {
                // sisters: matched by path or handled by parity (gone ones hidden). One whose Big Daddy is a local
                // enemy hidden here is a pair the guest's own level script made (Gallery 2026-12-26 10:08: the guest's
                // TurnOnBigDaddyScenes ran when GAL_MeetStanley completed, Bouncer2-4 with their sisters; the
                // host has none): hidden with him, not frozen (freezing sisters crashed guests, exe+0xa3dcf8).
                void* esc = GetObjectProp(e, "ProtectorEscort");
                if (esc && g_hidden.count(esc) && !g_byActor.count(esc)) {
                    Hide(e, true);
                    g_hidden.insert(e), g_hiddenPath[e] = ObjectPath(e);
                    Log("rep: hid local sister %s with her Big Daddy %s (not in the host's game)", ObjectPath(e).c_str(), ObjectPath(esc).c_str());
                }
                continue;
            }
            // This player's own plasmid summons (Swarm insects, a Decoy): not host enemies (Ghetto 20:29, a guest's Swarm
            // was hidden the moment it spawned and never hit anything). They stay, and their hits count as this player's.
            if (IsMySummonImpl(e)) {
                g_keptLocal.insert(e), g_hidden.insert(e), g_hiddenPath[e] = ObjectPath(e);  // not scanned again (and not hidden: Hide is never called on it)
                Log("rep: kept my own summon %s", ObjectPath(e).c_str());
                continue;
            }
            if (void* sis = now - g_gMapSinceMs > 20000 ? MyGatheringSisterNear(e) : nullptr) {
                g_hidden.insert(e), g_hiddenPath[e] = ObjectPath(e);  // not scanned again; never hidden
                g_keptLocal.insert(e);
                Log("rep: kept local enemy %s: the gather wave of my Little Sister %s", ObjectPath(e).c_str(), ObjectPath(sis).c_str());
                continue;
            }
            Hide(e, true);
            SoftFreeze(e, true);
            ++hiddenNow;
            g_hidden.insert(e), g_hiddenPath[e] = ObjectPath(e), g_hiddenAtMs[e] = now;
            Log("rep: hid local enemy %s (not in the host's game)", ObjectPath(e).c_str());
            MaybeReportScriptSpawn(e);
        }
    }
    // A Little Sister gather's ambush here picks the nearest enemy as its menacer. A frozen one (this copy's own hidden
    // local enemy, or a host replica) never walks up or dies here, and the gather stayed interrupted for good (Abyss
    // 12-27 05:01-05:20: MenaceAI = the hidden Doctor3, bGatherInterrupted 1, IsAmbushPaused 1). It is dropped
    // (RemoveCurrentMenacer) the moment the ambush names it, so the ambush picks a live one of its own wave.
    static DWORD ambushAt = 0;
    if (now - ambushAt > 250) {
        ambushAt = now;
        for (void* am : FindObjectsOfClass("AmbushManager", "", 8)) {
            void* m = GetObjectProp(am, "MenaceAI");
            if (!m) continue;
            const bool frozen = g_byActor.count(m) || (g_hidden.count(m) && !g_keptLocal.count(m));
            if (!frozen) continue;
            const bool ok = CallFunction(am, L"RemoveCurrentMenacer");
            static int said = 0;
            if (said++ < 12) Log("rep: the gather ambush named %s %s as its menacer: dropped (RemoveCurrentMenacer %d)", ObjectPath(m).c_str(),
                g_byActor.count(m) ? "(a host replica)" : "(hidden here)", ok);
        }
    }
    QueryPerformanceCounter(&qb);
    g_repMs[0] += (qb.QuadPart - qa.QuadPart) * 1000.0 / qf.QuadPart;
    qa = qb;
    const float k = (std::min)(1.f, dt * 10.f);
    // Stress test check (2026-12-24): does an awake (once-hit) replica move by itself between our placements? Its AI
    // runs here; its place is reset each frame. Counted per 30 s: frames where it was found 40+ uu (2D) from where it
    // was put.
    static DWORD driftT0 = now;
    static unsigned driftN = 0, awakeSeen = 0;
    static float driftMax = 0.f;
    static std::set<uint16_t> awakeIds;
    for (auto& kv : g_reps) {
        Replica& r = kv.second;
        if (!ActorLive(r.actor)) continue;
        const float dx = r.target.X - r.pos.X, dy = r.target.Y - r.pos.Y, dz = r.target.Z - r.pos.Z;
        if (dx * dx + dy * dy + dz * dz > 512.f * 512.f) r.pos = r.target;
        else r.pos = FVector{r.pos.X + dx * k, r.pos.Y + dy * k, r.pos.Z + dz * k};
        if (r.killed) continue;
        // Held or just thrown by this player's Telekinesis: its physics is this copy's for now (the host follows it).
        if (IsMyTkObject(r.actor)) continue;
        if (r.sister) {
            // Hers to drive here once she is this player's turn; else she stays where the host's copy is.
            if (SisterOwner(ObjectName(r.actor)) == LocalPlayerId() || r.hostHealth < 0.f) continue;
            const FVector l = ActorLocation(r.actor);
            const float ex = l.X - r.target.X, ey = l.Y - r.target.Y, ez = l.Z - r.target.Z;
            if (ex * ex + ey * ey + ez * ez > 120.f * 120.f) MoveActorTo(r.actor, r.target, true);
            continue;
        }
        // Its own fall: host-driven, so a falling frozen one goes back to PHYS_None and an awake one's fall speed never
        // builds up between placements (wire::ReplicaPhysicsStep; TDM 12-31: bots moved closer onto a ledge fell here, put
        // back each time with the speed kept, until they went through the floor and this copy's KillZ destroyed them).
        const wire::ReplicaPhysicsFix pf = wire::ReplicaPhysicsStep(r.awake, ActorPhysics(r.actor));
        if (pf != wire::kReplicaPhysOk || r.fellOut) {
            if (pf == wire::kReplicaPhysNone) ActorSetPhysics(r.actor, wire::kPhysNone);
            ActorStopMotion(r.actor);
            if (r.fellOut) r.fellOut = false, r.placed = false;  // put back where the host has it now
            if (!r.physSaid && pf == wire::kReplicaPhysNone) {
                r.physSaid = true;
                static int said = 0;
                if (said++ < 20) Log("rep: replica %u %s was falling here: back to no physics (host-driven)", kv.first, ObjectPath(r.actor).c_str());
            }
        }
        const float hp = EnemyHealth(r.actor);
        if (r.hostHealth < 0.f) continue;  // not in a snapshot yet: leave it where it was announced
        if (r.hostHealth == 0.f) {
            if (hp > 0.f && ObjectPath(r.actor) != r.actorPath) continue;  // a new actor in a freed one's memory (DropStale)
            if (hp > 0.f) {
                if (g_botNoHavok.erase(r.actor)) CallFunction(r.actor, L"HavokInitActor");
                ReleaseForDeath(r.actor);
                KillEnemyLocally(r.actor);
                Log("rep: host enemy %u died: killed replica (health now %.1f)", kv.first, EnemyHealth(r.actor));
            }
            continue;  // dead bodies are left to the death code (ragdoll)
        }
        if (r.awake) {
            awakeIds.insert(kv.first);
            if (r.placed) {
                const FVector l = ActorLocation(r.actor);
                const float ex = l.X - r.lastSet.X, ey = l.Y - r.lastSet.Y, d = sqrtf(ex * ex + ey * ey);
                if (d > 40.f) ++driftN, driftMax = (std::max)(driftMax, d);
            }
        }
        // A frozen replica (PHYS_None, no AI) stays where it was put: moved only when the host's place changed (stress test:
        // FarMoveActor for every replica every frame was most of the guests' rep cost, 6-7 s per 30 s with 4 players).
        bool still = !r.awake && r.placed && fabsf(r.lastSet.X - r.pos.X) < 0.5f && fabsf(r.lastSet.Y - r.pos.Y) < 0.5f &&
                     fabsf(r.lastSet.Z - r.pos.Z) < 0.5f && r.yaw == r.lastYaw;
        // A Security Bot's place is its Havok body's (RedLight 2026-12-26: the host's woken bot flew to (-6104, -658, -441),
        // the guests' replicas stayed at (-5860, -264, -631): FarMoveActor moved them, and Havok put them back the next
        // tick; ResetHavokLocationAndRotation and HavokFreeze did not help). The replica leaves Havok (HavokQuitActor)
        // once: its place is then the host's. Havok comes back before its death (HavokInitActor, the death code's
        // ragdoll). Checked again when it drifts.
        const bool bot = IsA(r.actor, "SecurityBot");
        if (bot && !g_botNoHavok.count(r.actor)) {
            g_botNoHavok.insert(r.actor);
            const bool q = CallFunction(r.actor, L"HavokQuitActor");
            Log("rep: bot replica %s left Havok (%d): placed where the host's is", ObjectPath(r.actor).c_str(), q);
        }
        // Any frozen replica found away from where it was put is put back (round 17, Abyss: the guest's level Big Daddy
        // of the sister pair stood 1600 uu from the host's still one for minutes; once placed it was never checked again,
        // and the guest's shots at it never reached the host's). Logged once per replica.
        if (still) {
            const FVector l = ActorLocation(r.actor);
            const float ex = l.X - r.pos.X, ey = l.Y - r.pos.Y, ez = l.Z - r.pos.Z;
            if (ex * ex + ey * ey + ez * ez > 60.f * 60.f) {
                still = false;
                if (!bot && !r.driftSaid) {
                    r.driftSaid = true;
                    Log("rep: replica %u %s was %.0f uu from the host's place: put back", kv.first, ObjectPath(r.actor).c_str(),
                        sqrtf(ex * ex + ey * ey + ez * ez));
                }
            }
        }
        if (!still) {
            MoveActorTo(r.actor, r.pos, true);
            if (r.awake && ActorPhysics(r.actor) == wire::kPhysFalling) ActorStopMotion(r.actor);
            r.lastSet = r.awake ? ActorLocation(r.actor) : r.pos;
            r.placed = true;
            r.lastYaw = r.yaw;
            SetActorRotation(r.actor, FRotator{0, r.yaw, 0});
        }
        if (!r.meshWanted.empty() && now - r.meshRetryMs >= 1000) RetryReplicaMesh(kv.first, r);
        if (r.anim) StepBodyAnim(r.anim, r.pos, r.yaw, dt);
        MirrorHostHealth(kv.first, r);
        if (hp > 0.f && fabsf(hp - r.hostHealth) > 0.01f) SetEnemyHealth(r.actor, r.hostHealth);  // host's number
        // This guest's own hits drove a live replica to 0 before the host's number came back (12-26 00:15, a guest Drill:
        // host 12, the guest's replica 0 for good, still standing). Alive on the host = alive here: its health is the host's.
        else if (hp <= 0.f && !r.killed && ActorLive(r.actor)) {
            SetEnemyHealth(r.actor, r.hostHealth);
            static DWORD lastZ = 0;
            if (GetTickCount() - lastZ > 2000)
                lastZ = GetTickCount(), Log("rep: replica %u at 0 here but alive on the host (%.1f): host's health put back", kv.first, r.hostHealth);
        }
    }
    QueryPerformanceCounter(&qb);
    g_repMs[1] += (qb.QuadPart - qa.QuadPart) * 1000.0 / qf.QuadPart;
    if (now - driftT0 >= 30000) {
        awakeSeen = static_cast<unsigned>(awakeIds.size());
        if (awakeSeen) Log("rep: awake replicas %u: %u self-moves of 40+ uu between placements (max %.0f uu) in 30 s", awakeSeen, driftN, driftMax);
        driftT0 = now, driftN = 0, driftMax = 0.f, awakeIds.clear();
    }
}
// The FellOutOfWorld filter (engine.cpp, game thread): a live host replica here is never destroyed for this copy's KillZ.
// Its place is the host's (put back at the next tick); a replica dead on the host is left to the game.
bool KeepReplicaFromKillZ(void* obj) {
    if (IsHost() || !obj) return false;
    auto ba = g_byActor.find(obj);
    if (ba == g_byActor.end()) return false;
    auto it = g_reps.find(ba->second);
    if (it == g_reps.end() || it->second.actor != obj || it->second.killed) return false;
    it->second.fellOut = true;
    static DWORD said = 0;
    static unsigned n = 0;
    ++n;
    if (GetTickCount() - said > 5000)
        said = GetTickCount(), Log("rep: FellOutOfWorld on replica %u %s dropped (the host's; %u so far): put back", ba->second,
                                   ObjectPath(obj).c_str(), n);
    return true;
}
}  // namespace

void StartRep() {
    SetNoFallFilter(&KeepReplicaFromKillZ);
    RegisterMsgHandler(kMsgAnnounce, &OnAnnounce);
    RegisterMsgHandler(kMsgSnapshot, &OnSnapshot);
    RegisterMsgHandler(kMsgRoster, &OnRoster);
    RegisterMsgHandler(kMsgWhoIs, &OnWhoIs);
    RegisterMsgHandler(kMsgFire, &OnFire);
    RegisterMsgHandler(kMsgScriptSpawn, &OnScriptSpawnMsg);
}

void DebugRepState() {  // !rep dump: host-side view of this level's enemies
    const std::string map = CurrentMapName();
    Log("repdump: map %s key %s hmap %s, %u known, next id %u", map.c_str(), LevelKey().c_str(), g_hMap.c_str(),
        static_cast<unsigned>(g_hEnemies.size()), g_hNext);
    for (const PlayerState& r : RemotePlayers()) Log("repdump: remote %u map '%s'", r.id, r.map.c_str());
    if (!IsHost()) {  // guest: replicas against the host's numbers (desync check)
        unsigned live = 0, off = 0;
        for (auto& kv : g_reps) {
            const Replica& r = kv.second;
            const bool l = ActorLive(r.actor);
            const float hp = l ? EnemyHealth(r.actor) : -1.f;
            if (l && hp > 0.f) ++live;
            const bool bad = l && r.hostHealth >= 0.f && !r.killed && fabsf(hp - r.hostHealth) > 1.f;
            if (bad) ++off;
            const float mx = l ? EnemyMaxHealth(r.actor) : -1.f;
            const bool badMax = l && r.hostMax > 0.f && !r.killed && fabsf(mx - r.hostMax) > 1.f;
            Log("repdump: replica %u %s live %d hp %.1f host %.1f max %.0f host %.0f held %d killed %d awake %d%s%s", kv.first,
                r.hostPath.c_str(), l, hp, r.hostHealth, mx, r.hostMax, l ? GetBoolProp(r.actor, "bDoNotDieButTakeDamage") : -1, r.killed,
                r.awake, bad ? " HEALTH DIFFERS" : "", badMax ? " MAX DIFFERS" : "");
        }
        Log("repdump: %u replicas, %u alive here, %u with health off the host's", static_cast<unsigned>(g_reps.size()), live, off);
        return;
    }
    for (void* o : FindObjectsOfClass("BaseShockAI", "", 4000)) {
        const std::string p = ObjectPath(o);
        if (p.compare(0, map.size() + 1, map + ".") != 0) continue;
        Log("repdump: %s live %d body %d id %d hp %.1f", p.c_str(), ActorLive(o), IsBody(o),
            g_hIds.count(o) ? g_hIds[o] : -1, EnemyHealth(o));
    }
}

void UpdateRep(float dt) {
    if (!IsNetActive()) return;
    LocalPlayer me = ReadLocalPlayer();
    if (!me.pawn) return;
    if (g_fireHooksOn) { PERF_SCOPE("rep.hookweapons"); HookEnemyWeapons(); }  // also with enemy replication off: bodies' weapons stay silent
    if (!g_enabled) return;
    if (IsHost()) { { PERF_SCOPE("rep.hosttick"); HostTick(); } FlushHostFires(); PERF_SCOPE("rep.pendingspawns"); HostPendingSpawns(); }
    else { { PERF_SCOPE("rep.guesttick"); GuestTick(dt); } UntriggerFires(); }
}

bool RepActive() { return !IsHost() && g_active; }

std::string RepWirePath(void* actor) {
    auto it = g_byActor.find(actor);
    if (it != g_byActor.end()) {
        auto r = g_reps.find(it->second);
        if (r != g_reps.end()) return r->second.hostPath;
    }
    return ObjectPath(actor);
}

bool IsMySummon(void* e) { return IsMySummonImpl(e); }
bool RepIsReplica(void* actor) { return actor && g_byActor.count(actor) != 0; }
bool RepIsHiddenLocal(void* actor) { return actor && g_hidden.count(actor) && !g_keptLocal.count(actor) && !g_byActor.count(actor); }
void* RepFindByHostPath(const std::string& path) {
    auto it = g_byHostPath.find(path);
    if (it == g_byHostPath.end()) return nullptr;
    auto r = g_reps.find(it->second);
    return r != g_reps.end() && ActorLive(r->second.actor) ? r->second.actor : nullptr;
}

void RepBeforeLocalHit(void* actor) {
    if (IsHost()) return;
    auto it = g_byActor.find(actor);
    if (it == g_byActor.end()) return;
    auto r = g_reps.find(it->second);
    if (r == g_reps.end() || r->second.killed || r->second.awake) return;
    // A hit that kills it runs the death code (ragdoll) on a live AI: woken for the first local hit, and never frozen
    // again (the freeze rule: no freeze after a wake; four crashes on 12-24 came from freeze/wake cycles). Its place,
    // facing and health stay the host's (snapshots), its firing stays blocked here (fire hooks).
    r->second.awake = true;
    SoftFreeze(actor, false);
    ActorSetPhysics(actor, 1);
    Log("rep: replica %u woken for a hit here (stays awake, host-driven)", it->second);
}
bool RepDeathHeld(void* actor) {
    if (IsHost() || !actor) return false;
    auto it = g_byActor.find(actor);
    if (it == g_byActor.end()) return false;
    auto r = g_reps.find(it->second);
    if (r == g_reps.end() || r->second.killed || r->second.sister) return false;
    MirrorHostHealth(it->second, r->second);  // right before the hit: the host's health and max
    if (r->second.hostHealth > 0.f && EnemyHealth(actor) > 0.f) SetEnemyHealth(actor, r->second.hostHealth);
    return GetBoolProp(actor, "bDoNotDieButTakeDamage") == 1;
}
void RepAfterLocalHit(void* actor) {
    if (IsHost()) return;
    auto it = g_byActor.find(actor);
    if (it == g_byActor.end()) return;
    auto r = g_reps.find(it->second);
    if (r == g_reps.end() || r->second.killed) return;
    if (EnemyHealth(actor) > 0.f) {
        // Not frozen again (see RepBeforeLocalHit).
    } else {
        r->second.killed = true;
        r->second.killedAt = GetTickCount();
        Log("rep: replica %u killed by a hit here", it->second);
    }
}

void RepReleaseForDeath(void* actor) {
    if (!IsHost()) ReleaseForDeath(actor);
}

void SetRepFireHooks(bool on) {
    g_fireHooksOn = on;
    Log("rep: enemy weapon fire hooks %s for new weapons", on ? "on" : "off");
}
void SetRepEnabled(bool on) {
    g_enabled = on;
    Log("rep: %s", on ? "enabled" : "disabled");
}
}  // namespace coop
