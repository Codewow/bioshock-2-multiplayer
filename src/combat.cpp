// M6 step 1: shared enemy damage and deaths (after BioShock 1's combat.cpp, simplified).
//
// Every copy runs its own enemy AI (both loaded the host's save, so map-placed enemies have the same
// object paths everywhere). What is shared is the damage players deal:
//   - ShockPawn.TakeDamage and its subclass overrides on enemies are watched before and after the call.
//     A hit whose Damager chain (the actor, its Instigator, its Owner) leads to the local pawn is
//     local damage: its health delta goes to everyone (message 80, reliable) with the enemy's and
//     the stimuli set's object paths and the hit vectors.
//   - A receiving copy replays the same TakeDamage on its copy of that enemy with the shooter's body
//     as Damager and bDoNotTakeAnyDamage set: hit reactions, effects and AI alerting happen, Health
//     does not change. Health is then lowered by exactly the shooter's delta. A killing hit is
//     replayed without the flag at 1 health, so the enemy dies its normal death; if it still lives,
//     Health is set to 0 and the hit is replayed once more.
// Enemies spawned by local spawners can have different paths on each copy; those hits are logged and
// skipped (full host-authoritative enemies, as BS1's rep.cpp, is the next step).
#include "combat.h"
#include "modewire.h"

#include <windows.h>
#include <MinHook.h>
#include <cmath>

#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "engine.h"
#include "gamesync.h"
#include "config.h"
#include "log.h"
#include "modes.h"
#include "nametags.h"
#include "net.h"
#include "puppets.h"
#include "rep.h"
#include "wire_policy.h"
#include "world.h"
#include "autopilot.h"
#include "triggers.h"
#include "wire_str.h"
#include <cstddef>

namespace coop {
namespace {
constexpr uint8_t kMsgDamage = 80;
constexpr uint8_t kMsgBodyHit = 81;  // an enemy hit player N's body on this copy -> N applies it
constexpr uint8_t kMsgPvp = 82;      // host -> all: {on}
constexpr uint8_t kMsgKill = 83;     // victim -> all: {killer id, victim id}
bool g_pvp = false;                  // players can hurt each other (the host decides)
#pragma pack(push, 1)
struct DamageMsg {
    char enemy[160];
    char stimuli[160];  // the stimuli set's archetype path when the set itself is transient (Transient.None)
    float delta;        // health lost on the shooter's copy
    float healthAfter;  // the shooter's health for the enemy after the hit
    FVector hitLocation, hitNormal, impulse;
    float critChance, attenuation;
    uint8_t melee;
    uint8_t plasmid;  // 1: a plasmid/effect hit (seen through OnDamaged, not TakeDamage): the receiver lets
                      // its TakeDamage run for real so the effect (shock, fire) starts there too
};
#pragma pack(pop)

// ShockPawn.TakeDamage parameters (layout checked by ParmsSize == 80 before use).
struct TakeDamageParms {
    void* stimuli;
    float critChance;
    void* damager;
    FVector hitLocation, hitNormal, impulse;
    FNameValue effectEvent;
    float attenuation;
    FNameValue highBone, lowBone;
    int32_t melee;
};
static_assert(sizeof(TakeDamageParms) == 80, "TakeDamage layout");

const char* const kTakeDamageFns[] = {
    "ShockGame.ShockPawn.TakeDamage",
    "ShockGame.ShockPlayer.TakeDamage",
    "ShockAI.ShockAI.TakeDamage",
    "ShockGame.BaseShockAI.TakeDamage",
    "ShockAI.Aggressor.TakeDamage",
};

bool g_applying = false;  // replaying a remote hit: do not report it
// Other players' hits uncapped here (wire_policy CoopHitCap, the damage budget, the match table caps): decided by this
// copy alone, from its own coop.ini ([Testing] UncappedPeerHits=1) and its own test-copy switch (-coopap /
// -coopnofocus), for test runs whose bots' assist hits are larger than a player's. Off in the release coop.ini.
bool PeerHitsUncapped() {
    static const bool on = wire::PeerHitsUncapped(Cfg().uncappedPeerHits, wcsstr(GetCommandLineW(), L"-coopap") != nullptr ||
                                                                             wcsstr(GetCommandLineW(), L"-coopnofocus") != nullptr);
    return on;
}
int g_healthOff = -1;
struct Pending {
    void* enemy;
    float before;
    bool local;
    int body = -1;       // player id when obj is a remote player's body
    int flagWas = 0;     // its bDoNotTakeAnyDamage before we cleared it
    bool pvp = false;    // the local player hit a friend's body with PvP on
    int mode = 0;        // match modes: 1 the local player was hit (10000-HP buffer), 2 a bot was hit (buffer)
    int attacker = -1;   // modes: participant id of the attacker (modes.h)
    float maxWas = -1.f; // a body's MaxHealth, raised for the hit (its TakeDamage clamps Health to it)
    bool block = false;  // another player's Telekinesis prop hit it here: dropped (the thrower's copy sends the hit)
    bool held = false;   // guest: a replica whose death is held for the host (bDoNotDieButTakeDamage, rep.cpp)
    float dealt = 0.f;   // the game's own damage number for this hit (ShockAI.OnDamaged inside it), 0 if none
};
constexpr float kModeBuffer = 10000.f;  // the game's damage code runs on this much extra health: it can never kill
bool PvpActive() { return g_pvp || ModesPvpOn(); }
#pragma pack(push, 1)
struct BodyHitMsg {
    char stimuli[64];
    char attacker[160];
    float delta;
    FVector hitLocation, hitNormal, impulse;
    float attenuation;
    uint8_t melee;
    uint8_t pvp;  // 1: the sender's own player made this hit (PvP); the receiver uses the sender's body
    uint8_t head;  // modes: a head/neck bone was hit (delta is already the table's)
};
#pragma pack(pop)
static_assert(sizeof(BodyHitMsg) == wire::kBodyHitBytes && offsetof(BodyHitMsg, delta) == wire::kBodyHitDelta &&
                  offsetof(BodyHitMsg, hitLocation) == wire::kBodyHitVectors &&
                  offsetof(BodyHitMsg, attenuation) == wire::kBodyHitAtten && offsetof(BodyHitMsg, melee) == wire::kBodyHitMelee &&
                  offsetof(BodyHitMsg, pvp) == wire::kBodyHitPvp,
              "BodyHitMsg layout = wire_policy's (the host checks PvP hits in the relay)");
// Hack and Hold (host): a held turret's shot at a remote player, made by the mode. The turret's own bullets never
// reach a player body (19:38 live: 100 fire events at the Blue guest's body, no TakeDamage on it), so the mode sends
// the hit like any host enemy hit; the victim's copy checks the team rule again (ModesLocalHit).
}  // namespace
void SendMachineHit(uint8_t player, void* machine, float dmg, const char* stimuli) {
    if (!machine || !(dmg > 0.f)) return;
    BodyHitMsg m{};
    wire::Put(m.stimuli, stimuli ? stimuli : "");  // does not fit: empty, never cut
    wire::Put(m.attacker, ObjectPath(machine).c_str());  // does not fit: empty, never cut
    m.delta = (std::min)(dmg, wire::kMaxPvpHit);
    m.hitLocation = ActorLocation(machine);
    m.attenuation = 1.f;
    SendMsg(kMsgBodyHit, &m, sizeof(m), player);
}
namespace {
int BodyOwner(void* actor) {
    return PuppetOwnerOf(actor);
}
std::vector<Pending> g_stack;  // nested TakeDamage calls (before -> after)

int g_healthIsInt = -1;  // Pawn.Health: IntProperty or FloatProperty (checked once)
bool HealthOff(void* pawn) {
    if (!pawn || !IsA(pawn, "Pawn")) return false;  // turrets/cameras: no Pawn.Health
    if (g_healthOff < 0) {
        void* prop = FindPropertyObject(pawn, "Health");
        g_healthIsInt = prop && ClassName(prop) == "IntProperty" ? 1 : 0;
        g_healthOff = CheckedPropOffset(pawn, "Health", "IntProperty|FloatProperty", 4);
        Log("combat: Pawn.Health @%#x (%s)", g_healthOff, g_healthIsInt ? "int" : "float");
    }
    return g_healthOff >= 0;
}
float Health(void* pawn) {
    if (!HealthOff(pawn)) return 0.f;
    auto* a = static_cast<uint8_t*>(pawn) + g_healthOff;
    return g_healthIsInt ? static_cast<float>(*reinterpret_cast<int32_t*>(a)) : *reinterpret_cast<float*>(a);
}
void SetHealth(void* pawn, float h) {
    if (!HealthOff(pawn)) return;
    auto* a = static_cast<uint8_t*>(pawn) + g_healthOff;
    if (g_healthIsInt) *reinterpret_cast<int32_t*>(a) = static_cast<int32_t>(h + (h > 0.f ? 0.5f : -0.5f));
    else *reinterpret_cast<float*>(a) = h;
}

// Pawn.MaxHealth (FloatProperty, checked once): a pawn's TakeDamage clamps Health to it.
int g_maxHealthOff = -2;
int MaxHealthOff(void* pawn) {
    if (!pawn || !IsA(pawn, "Pawn")) return -1;
    if (g_maxHealthOff == -2) g_maxHealthOff = CheckedPropOffset(pawn, "MaxHealth", "FloatProperty", 4);
    return g_maxHealthOff;
}

bool IsEnemy(void* pawn) {
    if (!pawn || !IsA(pawn, "BaseShockAI")) return false;
    return PuppetOwnerOf(pawn) < 0;
}

std::string StimuliId(void* stimuli);
// An object property of that name, or null (no such property, or not an object property).
static void* ObjPropIfAny(void* o, const char* n) {
    void* pr = o ? FindPropertyObject(o, n) : nullptr;
    return pr && ClassName(pr) == "ObjectProperty" ? GetObjectProp(o, n) : nullptr;
}
bool FromLocalPlayer(void* damager, void* me) {
    // Guest: a Cyclone Trap's hits are the host's to make (world.cpp mirrors every trap to the host's copy).
    if (!IsHost() && IsNetActive() && IsTrapActor(damager)) return false;
    for (int i = 0; damager && i < 4; ++i) {
        // Hack and Hold: a turret the host's team holds is hacked to the host's pawn (SetHacked), so its Instigator is
        // the host. Its hits are the turret's own (team rule in hackhold.cpp), not the host's friendly fire (19:25 live:
        // 200 shots at the Blue guest's body, none reached the guest).
        if (ModesHackHoldMachine(damager)) return false;
        if (damager == me) return true;
        if (!IsHost() && IsMySummon(damager)) return true;  // my Swarm (its hits on replicas go to the host as mine)
        if (IsMyTkObject(damager)) return true;             // what my Telekinesis holds or just threw
        void* inst = GetObjectProp(damager, "Instigator");
        if (inst == me) return true;
        // Plasmid actors (traps, abilities) name their caster (2026-12-25: a guest's Cyclone Trap was nobody's).
        if (!IsA(damager, "Pawn"))
            for (const char* pn : {"Player", "Caster", "Thrower", "OwningPlayer", "TKGrabber"})
                if (ObjPropIfAny(damager, pn) == me) return true;
        damager = GetObjectProp(damager, "Owner");
    }
    return false;
}
// The damager chain as text (diagnostics): "A(Class) < B(Class) ...".
static std::string DamagerChain(void* d) {
    std::string s;
    for (int i = 0; d && i < 4; ++i) {
        if (!s.empty()) s += " < ";
        s += ObjectName(d) + "(" + ClassName(d) + ")";
        void* inst = GetObjectProp(d, "Instigator");
        d = inst && inst != d ? inst : GetObjectProp(d, "Owner");
    }
    return s.empty() ? "none" : s;
}
// Guest: a hit on a replica that is not this player's is not sent (the host's own world makes its hits). Logged once a
// second so a plasmid or prop whose hits are missed shows its damager.
static void LogUnsentReplicaHit(const char* how, void* obj, void* damager, void* stimuli) {
    if (IsHost() || !RepIsReplica(obj)) return;
    static DWORD last = 0;
    if (GetTickCount() - last < 1000) return;
    last = GetTickCount();
    Log("combat: %s on replica %s by %s with %s: not this player's, not sent", how, ObjectName(obj).c_str(), DamagerChain(damager).c_str(),
        stimuli ? StimuliId(stimuli).c_str() : "-");
}

// Damage stimuli sets are runtime objects ("Transient.None", no archetype); StimuliSet.StimuliSetName
// (e.g. "FragGrenade_Cluster_StimuliSet") names them on every copy.
std::string StimuliId(void* stimuli) {
    const int off = FindPropertyOffset(stimuli, "StimuliSetName");
    if (off < 0) return ObjectPath(stimuli);
    return NameEntryText(*reinterpret_cast<FNameValue*>(static_cast<uint8_t*>(stimuli) + off));
}
std::map<std::string, void*> g_stimuli;
wire::MissCache g_stimuliMiss;  // names from the wire not found: no rescan for each repeat
void* FindStimuli(const std::string& id) {
    if (id.empty()) return nullptr;
    auto it = g_stimuli.find(id);
    if (it != g_stimuli.end() && ObjectInGObjects(it->second) && StimuliId(it->second) == id) return it->second;
    if (g_stimuliMiss.Recent(id, GetTickCount())) return nullptr;
    g_stimuli.clear();
    for (void* o : FindObjectsOfClass("DamageStimuliSet", "", 20000)) {
        const std::string n = StimuliId(o);
        if (!n.empty() && !g_stimuli.count(n)) g_stimuli[n] = o;
    }
    it = g_stimuli.find(id);
    if (it == g_stimuli.end()) g_stimuliMiss.Add(id, GetTickCount());
    return it != g_stimuli.end() ? it->second : nullptr;
}

std::string StimuliId(void* stimuli);
// The pawn behind a damager (weapon/projectile -> its Instigator/Owner).
void* AttackerPawn(void* att) {
    for (int i = 0; att && i < 3 && !IsA(att, "Pawn"); ++i) {
        void* inst = GetObjectProp(att, "Instigator");
        att = inst ? inst : GetObjectProp(att, "Owner");
    }
    return att;
}
// Modes participant id of a damager seen on this copy: the local player, a body's player, a bot, else AI/world.
int ModeAttackerId(void* damager) {
    LocalPlayer me = ReadLocalPlayer();
    if (me.pawn && FromLocalPlayer(damager, me.pawn)) return IsNetActive() ? LocalPlayerId() : 0;
    void* pawn = AttackerPawn(damager);
    if (!pawn) return kModeWorld;
    const int body = BodyOwner(pawn);
    if (body >= 0) return body;
    const int bot = ModesBotIdOf(pawn);
    return bot >= 0 ? bot : kModeAi;
}
void BeforeTakeDamage(void* obj, void* parms) {
    Pending p{obj, 0.f, false};
    if (!g_applying && IsNetActive() && (p.body = BodyOwner(obj)) >= 0) {
        // Let the hit land on the body once so its size is known; it is undone right after.
        auto* tp = static_cast<TakeDamageParms*>(parms);
        LocalPlayer me = ReadLocalPlayer();
        if (BodyOwner(tp->damager) >= 0) p.body = -1;
        else if (me.pawn && FromLocalPlayer(tp->damager, me.pawn)) {
            if (PvpActive()) p.pvp = true;  // PvP: the hit goes to that player like an enemy's
            else p.body = -1;               // no friendly fire
        }
        if (p.body >= 0 && ModesAny()) {  // teams, spawn protection, countdown
            p.attacker = ModeAttackerId(tp->damager);
            if (!ModesAllowHit(p.attacker, p.body)) p.body = -1;
        }
        // A hit on a player's body that does not count (no friendly fire, a mode's rules): dropped and undone here.
        // It used to go on as an enemy hit: the body's 100000 health made it a 99850 "hit" that the host refused as
        // out of range (Abyss 12-30 20:32).
        if (p.body < 0) {
            p.block = true;
            p.before = Health(obj);
            p.flagWas = GetBoolProp(obj, "bDoNotTakeAnyDamage");
            g_stack.push_back(p);
            return;
        }
        if (p.body >= 0) {
            p.before = Health(obj);
            p.flagWas = GetBoolProp(obj, "bDoNotTakeAnyDamage");
            SetBoolProp(obj, "bDoNotTakeAnyDamage", false);
            // The body's health is kept at 100000 but its TakeDamage clamps Health to MaxHealth (150) first: every
            // hit measured 99850 (17:22), which put a guest without the stimuli at 1 HP at once. MaxHealth is raised
            // for the hit and put back after it.
            const int mo = CheckedPropOffset(obj, "MaxHealth", "FloatProperty", 4);
            if (mo >= 0) {
                float& mh = *reinterpret_cast<float*>(static_cast<uint8_t*>(obj) + mo);
                p.maxWas = mh;
                if (mh < p.before) mh = p.before;
            }
        }
        g_stack.push_back(p);
        return;
    }
    LocalPlayer me0 = ReadLocalPlayer();
    if (!g_applying && (IsNetActive() || ModesAny()) && obj && obj == me0.pawn) {
        // Hits on me. With host-controlled enemies on (guest), only forwarded hits count: hits from this
        // copy's own enemies (replicas are inert, but hazards/turret code may still fire) are dropped.
        auto* tp = static_cast<TakeDamageParms*>(parms);
        void* att = tp->damager;
        for (int i = 0; att && i < 3 && !IsA(att, "Pawn"); ++i) {
            void* inst = GetObjectProp(att, "Instigator");
            att = inst ? inst : GetObjectProp(att, "Owner");
        }
        const bool fromEnemy = att && IsEnemy(att);
        // Another player's body here is no enemy: without PvP its hits do nothing (17:02-17:06: the guest's body
        // hit the host every 1.6 s, with god mode off the host died in 30 s; the guest likewise from the host's).
        const bool fromBody = !PvpActive() && !ModesAny() &&
                              (BodyOwner(tp->damager) >= 0 || (att && BodyOwner(att) >= 0));
        p.body = -2;
        p.flagWas = GetBoolProp(obj, "bDoNotTakeAnyDamage");
        p.before = Health(obj);
        p.local = (fromEnemy && RepActive()) || fromBody;
        if (p.local) SetBoolProp(obj, "bDoNotTakeAnyDamage", true);
        else if (ModesAny()) {  // the mode applies the damage itself; the game's code runs on a buffer it cannot empty
            p.mode = 1;
            p.attacker = ModeAttackerId(tp->damager);
            SetHealth(obj, p.before + kModeBuffer);
        }
        static DWORD last = 0;
        if (GetTickCount() - last > 1000) {
            last = GetTickCount();
            Log("combat: I was hit by %s (%s) with %s (%s) at %.0f uu%s", tp->damager ? ObjectPath(tp->damager).c_str() : "-",
                att ? ObjectPath(att).c_str() : "-", tp->stimuli ? StimuliId(tp->stimuli).c_str() : "-",
                NameEntryText(tp->effectEvent).c_str(),
                att ? sqrtf((ActorLocation(att).X - me0.location.X) * (ActorLocation(att).X - me0.location.X) +
                            (ActorLocation(att).Y - me0.location.Y) * (ActorLocation(att).Y - me0.location.Y)) : -1.f,
                fromBody ? ": dropped (another player's body, no PvP)" : p.local ? ": dropped (host runs the enemies)" : "");
        }
        g_stack.push_back(p);
        return;
    }
    if (!g_applying && (IsNetActive() || ModesAny()) && IsEnemy(obj)) {
        auto* tp = static_cast<TakeDamageParms*>(parms);
        LocalPlayer me = ReadLocalPlayer();
        // Another player's Telekinesis prop (only moved here, from its messages): its impact is the thrower's copy's, which
        // sends the hit. Its collision here would hurt the enemy a second time (BS1 2026-12-24, the same rule).
        if (tp->damager && IsRemoteTkObject(tp->damager)) {
            p.block = true;
            p.flagWas = GetBoolProp(obj, "bDoNotTakeAnyDamage");
            p.before = Health(obj);
            SetBoolProp(obj, "bDoNotTakeAnyDamage", true);
            static DWORD lastB = 0;
            if (GetTickCount() - lastB > 2000)
                lastB = GetTickCount(), Log("combat: hit on %s by %s (another player's Telekinesis prop) dropped here: the thrower's copy sends it",
                                            ObjectName(obj).c_str(), ObjectName(tp->damager).c_str());
            g_stack.push_back(p);
            return;
        }
        // Escort / tug of war: the Little Sister of the mode takes no hit from anyone (the mode keeps her health).
        if (ModesAny() && ModesProtectedActor(obj)) {
            p.block = true;
            p.flagWas = GetBoolProp(obj, "bDoNotTakeAnyDamage");
            p.before = Health(obj);
            SetBoolProp(obj, "bDoNotTakeAnyDamage", true);
            g_stack.push_back(p);
            return;
        }
        // An enemy my Telekinesis holds or threw: its impact hits are mine (the damager is the world or itself).
        p.local = me.pawn && (FromLocalPlayer(tp->damager, me.pawn) || IsMyTkObject(obj));
        if (!p.local) LogUnsentReplicaHit("TakeDamage", obj, tp->damager, tp->stimuli);
        p.before = Health(obj);
        if (ModesAny()) {
            p.attacker = ModeAttackerId(tp->damager);
            const int bot = ModesBotIdOf(obj);
            if (bot >= 0 || (p.local && ModesLocalDown())) {
                // Bots share the players' damage table: the game's code runs on a buffer, the table decides.
                p.mode = 2;
                p.flagWas = bot;
                SetHealth(obj, p.before + kModeBuffer);
            }
            if (p.local || IsHost()) ModesNoteEnemyHit(obj, p.attacker, 0.f);
        }
        if (p.local) {
            RepBeforeLocalHit(obj);  // guest: the replica's health and max are the host's, its death held for the host
            if (p.mode == 0 && RepDeathHeld(obj)) p.held = true, p.before = Health(obj);
        }
    }
    g_stack.push_back(p);
}

void AfterTakeDamage(void* obj, void* parms) {
    if (g_stack.empty()) return;
    Pending p = g_stack.back();
    g_stack.pop_back();
    if (p.block && p.enemy == obj) {
        SetBoolProp(obj, "bDoNotTakeAnyDamage", p.flagWas == 1);
        if (Health(obj) < p.before) SetHealth(obj, p.before);
        return;
    }
    if (p.body == -2) {
        if (p.local && p.enemy == obj) {
            SetBoolProp(obj, "bDoNotTakeAnyDamage", p.flagWas == 1);
            if (Health(obj) < p.before) SetHealth(obj, p.before);
        }
        if (p.mode == 1 && p.enemy == obj) {
            const float measured = p.before + kModeBuffer - Health(obj);
            SetHealth(obj, p.before);
            auto* tp = static_cast<TakeDamageParms*>(parms);
            bool head = false;
            const std::string sid = tp->stimuli ? StimuliId(tp->stimuli) : "";
            const float dmg = ModesDamage(sid, tp->highBone, tp->lowBone, tp->melee != 0, measured, &head, p.attacker);
            void* att = tp->damager;
            for (int i = 0; att && i < 3 && !IsA(att, "Pawn"); ++i) {
                void* inst = GetObjectProp(att, "Instigator");
                att = inst ? inst : GetObjectProp(att, "Owner");
            }
            if (measured > 0.f || dmg > 0.f) ModesLocalHit(dmg, p.attacker, head, sid.c_str(), att ? att : tp->damager, false);
            if (measured > 0.f || dmg > 0.f) ModesNoteEnemyHitPlayer(att);  // Horde: in contact (stuck-enemy rescue)
        }
        return;
    }
    if (p.body >= 0 && p.enemy == obj) {
        float delta = p.before - Health(obj);
        SetHealth(obj, p.before);
        if (p.maxWas >= 0.f) {
            const int mo = CheckedPropOffset(obj, "MaxHealth", "FloatProperty", 4);
            if (mo >= 0) *reinterpret_cast<float*>(static_cast<uint8_t*>(obj) + mo) = p.maxWas;
        }
        SetBoolProp(obj, "bDoNotTakeAnyDamage", p.flagWas == 1);
        auto* tp = static_cast<TakeDamageParms*>(parms);
        bool head = false;
        if (ModesAny()) {  // the shared table, the same number for every player and bot
            const std::string sid = tp->stimuli ? StimuliId(tp->stimuli) : "";
            delta = ModesDamage(sid, tp->highBone, tp->lowBone, tp->melee != 0, delta, &head, p.attacker);
            static DWORD lastB = 0;
            if (GetTickCount() - lastB > 1000) {
                lastB = GetTickCount();
                Log("combat: mode hit on player %d's body by %d: %s bones %s/%s -> %.0f%s", p.body, p.attacker, sid.c_str(),
                    NameEntryText(tp->highBone).c_str(), NameEntryText(tp->lowBone).c_str(), delta, head ? " [head]" : "");
            }
        }
        if (delta <= 0.f && !(p.pvp && tp->stimuli)) return;  // PvP: effect-only hits (shock) go too
        BodyHitMsg m{};
        wire::Put(m.stimuli, tp->stimuli ? StimuliId(tp->stimuli).c_str() : "");  // does not fit: empty, never cut
        void* att = tp->damager;
        for (int i = 0; att && i < 3 && !IsA(att, "Pawn"); ++i) {  // weapon/projectile -> its instigator
            void* inst = GetObjectProp(att, "Instigator");
            att = inst ? inst : GetObjectProp(att, "Owner");
        }
        if (!p.pvp && att) ModesNoteEnemyHitPlayer(att);
        // A woken pre-hacked bot (RedLight SecurityBot_RedLight0, StartPreHacked) is friendly through CurrentOwner with
        // bIsHacked 0: its hits on g2's body went through (12-26 11:06:05, 8.0 and 10.8). IsHacked() counts too.
        if (!p.pvp && att && ModesAny() && ModesMachineOwned(att)) {
            // Hack and Hold: a held machine's hit on a body counts by the mode's rule (the other team only); the
            // body's own copy checks it again (ModesLocalHit) and applies it.
        } else if (!p.pvp && att && IsA(att, "SecurityElement") && (GetBoolProp(att, "bIsHacked") == 1 || HackedState(att) == 1)) {
            // A hacked turret/bot is on the players' side (it was hacked on every copy): it spares bodies.
            static DWORD lastH = 0;
            if (GetTickCount() - lastH > 2000) {
                lastH = GetTickCount();
                Log("combat: hacked %s hit player %d's body: dropped (hacked security spares players)", ObjectPath(att).c_str(), p.body);
            }
            return;
        }
        wire::Put(m.attacker, att ? ObjectPath(att).c_str() : "");  // does not fit: empty, never cut
        m.delta = delta;
        m.hitLocation = tp->hitLocation;
        m.hitNormal = tp->hitNormal;
        m.impulse = tp->impulse;
        m.attenuation = tp->attenuation;
        m.melee = tp->melee ? 1 : 0;
        m.pvp = p.pvp ? 1 : 0;
        m.head = head ? 1 : 0;
        if (p.pvp) m.attacker[0] = 0;
        SendMsg(kMsgBodyHit, &m, sizeof(m), static_cast<uint8_t>(p.body));
        static DWORD last = 0;
        if (GetTickCount() - last > 1000) {
            last = GetTickCount();
            Log("combat: %s hit player %d's body for %.1f (%s)", m.attacker[0] ? m.attacker : "I (PvP)", p.body, delta, m.stimuli);
        }
        return;
    }
    if (p.mode == 2 && p.enemy == obj) {
        auto* tp0 = static_cast<TakeDamageParms*>(parms);
        const float measured = p.before + kModeBuffer - Health(obj);
        bool head = false;
        const std::string sid = tp0->stimuli ? StimuliId(tp0->stimuli) : "";
        float dmg = ModesDamage(sid, tp0->highBone, tp0->lowBone, tp0->melee != 0, measured, &head, p.attacker);
        if (!ModesAllowHit(p.attacker, p.flagWas) || (p.local && ModesLocalDown())) dmg = 0.f;
        if (dmg > 0.f && p.attacker == kModeAi && IsHost()) {  // Hack and Hold: a held turret hits the other team's bots only
            void* att = tp0->damager;
            for (int i = 0; att && i < 3 && !IsA(att, "Pawn"); ++i) {
                void* inst = GetObjectProp(att, "Instigator");
                att = inst ? inst : GetObjectProp(att, "Owner");
            }
            if (att && ModesMachineOwned(att) && !ModesMachineMayHitBot(att, p.flagWas)) dmg = 0.f;
            else if (att && ModesMachineOwned(att)) ModesNoteMachineHit(obj, att);
        }
        const float nh = p.before - dmg;
        SetHealth(obj, nh > 0.f ? nh : (IsHost() ? 0.5f : p.before));
        if (dmg > 0.f) {
            static DWORD lastT = 0;
            if (GetTickCount() - lastT > 500 || nh <= 0.f) {
                lastT = GetTickCount();
                Log("combat: bot %d hit by %d: %s bones %s/%s -> %.0f%s, %.0f -> %.0f", p.flagWas, p.attacker, sid.c_str(),
                    NameEntryText(tp0->highBone).c_str(), NameEntryText(tp0->lowBone).c_str(), dmg, head ? " [head]" : "",
                    p.before, nh > 0.f ? nh : 0.f);
            }
        }
        if (IsHost() && nh <= 0.f) {  // the table's lethal hit: the bot dies its own death here (host runs the bots)
            KillEnemyLocally(obj);
            return;
        }
        if (!p.local) return;
        if (nh <= 0.f) SetHealth(obj, p.before);  // guest: the host applies the kill
        RepAfterLocalHit(obj);
        if (dmg <= 0.f) return;
        DamageMsg m{};
        if (!wire::Put(m.enemy, RepWirePath(obj))) {  // bound wire strings: never a cut enemy path
            LogWireSkip("combat damage enemy path", RepWirePath(obj));
            return;
        }
        wire::Put(m.stimuli, sid.c_str());  // does not fit: empty, never cut
        m.delta = dmg;
        m.healthAfter = nh;
        m.hitLocation = tp0->hitLocation;
        m.hitNormal = tp0->hitNormal;
        m.impulse = tp0->impulse;
        m.attenuation = tp0->attenuation;
        m.melee = tp0->melee ? 1 : 0;
        SendMsg(kMsgDamage, &m, sizeof(m), kToAll);
        return;
    }
    if (!p.local && p.enemy == obj && IsHost()) {
        // Test copies: who hurt a host enemy that no player hit (RedLight 12-26: test splicers read 0 hp seconds after
        // their spawn with no player hit logged). Once a second per enemy, and always for the lethal hit.
        static const bool test = wcsstr(GetCommandLineW(), L"-coopap") || wcsstr(GetCommandLineW(), L"-coopnofocus");
        const float after = Health(obj);
        static std::map<void*, DWORD> lastD;
        if (test && after < p.before && (after <= 0.f || GetTickCount() - lastD[obj] > 1000)) {
            lastD[obj] = GetTickCount();
            auto* td = static_cast<TakeDamageParms*>(parms);
            Log("combat: diag: %s lost %.1f (%.1f -> %.1f) to %s with %s", ObjectName(obj).c_str(), p.before - after, p.before, after,
                DamagerChain(td->damager).c_str(), td->stimuli ? StimuliId(td->stimuli).c_str() : "-");
        }
    }
    if (!p.local || p.enemy != obj) return;
    RepAfterLocalHit(obj);
    const float after = Health(obj);
    // A replica's hit (guest): its health and max were the host's, so the health it lost is the weapon's damage. A hit
    // that would have killed it is held at the floor for the host: sent as a lethal claim, the replica dies when the
    // host's copy does (rep.cpp snapshot), never on this copy's own number.
    const wire::ReplicaHit rh = wire::GuestReplicaHit(p.before, after, p.held, p.dealt);
    const float delta = p.held ? rh.delta : p.before - after;
    // A replica whose host object is a player's body (100000 health, puppets.cpp; Gulag 12-31 04:35: g1's replica of
    // the host's body for g1, SpawnedHumanAggressorSMG0, took the bot's rivets as "99850" hits the host refused as out
    // of range): no enemy. The hit is undone here and not sent.
    if (p.before >= 50000.f) {
        const int ho = CheckedPropOffset(obj, "Health", "FloatProperty", 4);
        if (ho >= 0) memcpy(static_cast<uint8_t*>(obj) + ho, &p.before, 4);
        static DWORD said = 0;
        if (GetTickCount() - said > 10000)
            said = GetTickCount(), Log("combat: hit on %s (a player's body, health %.0f): no enemy, not sent", ObjectName(obj).c_str(), p.before);
        return;
    }
    auto* tp = static_cast<TakeDamageParms*>(parms);
    // No health lost: an effect-only hit (Electro Bolt stuns for 0). Sent as a plasmid hit so the host's
    // TakeDamage runs for real and starts the effect (at most every 150 ms per enemy).
    const bool effectOnly = delta <= 0.f;
    if (effectOnly) {
        static std::map<void*, DWORD> lastFx;
        if (!tp->stimuli || GetTickCount() - lastFx[obj] < 150) return;
        lastFx[obj] = GetTickCount();
    }
    DamageMsg m{};
    // Plasmids hit with the player pawn itself as the damager (weapons: the weapon or projectile).
    m.plasmid = (effectOnly || tp->damager == ReadLocalPlayer().pawn) ? 1 : 0;
    if (!wire::Put(m.enemy, RepWirePath(obj))) {  // bound wire strings: never a cut enemy path
        LogWireSkip("combat damage enemy path", RepWirePath(obj));
        return;
    }
    wire::Put(m.stimuli, tp->stimuli ? StimuliId(tp->stimuli).c_str() : "");  // does not fit: empty, never cut
    m.delta = delta > 0.f ? delta : 0.f;
    m.healthAfter = p.held ? rh.healthAfter : after;
    m.hitLocation = tp->hitLocation;
    m.hitNormal = tp->hitNormal;
    m.impulse = tp->impulse;
    m.critChance = tp->critChance;
    m.attenuation = tp->attenuation;
    m.melee = tp->melee ? 1 : 0;
    SendMsg(kMsgDamage, &m, sizeof(m), kToAll);
    char game[48] = "";
    if (p.dealt > 0.f) snprintf(game, sizeof(game), ", game's number %.1f", p.dealt);
    Log("combat: hit %s for %.1f (%.1f -> %.1f%s) with %s (max %.0f%s)", m.enemy, m.delta, p.before, after,
        rh.lethal && p.held ? ", lethal: held for the host" : "", m.stimuli, EnemyMaxHealth(obj), game);
}

// Object path -> object for enemies and stimuli sets (rebuilt on a miss, at most every 2 s).
std::map<std::string, void*> g_paths;
DWORD g_pathsMs = 0;
std::string g_pathsMap;
void* FindByPath(const std::string& path) {
    if (void* rep = RepFindByHostPath(path)) return rep;
    const std::string map = LevelKey();
    if (map != g_pathsMap) {
        g_paths.clear();
        g_pathsMap = map;
        g_pathsMs = 0;
    }
    auto it = g_paths.find(path);
    if (it != g_paths.end() && ObjectInGObjects(it->second) && ObjectPath(it->second) == path) return it->second;
    if (GetTickCount() - g_pathsMs < 2000) return nullptr;
    g_pathsMs = GetTickCount();
    g_paths.clear();
    for (void* o : FindObjectsOfClass("BaseShockAI", "", 4000)) g_paths[ObjectPath(o)] = o;
    it = g_paths.find(path);
    return it != g_paths.end() ? it->second : nullptr;
}

bool CallTakeDamage(void* enemy, const DamageMsg& m, void* stimuli, void* damager) {
    TakeDamageParms tp{};
    tp.stimuli = stimuli;
    tp.critChance = 0.f;  // no second roll: the shooter's delta already includes a crit
    tp.damager = damager;
    tp.hitLocation = m.hitLocation;
    tp.hitNormal = m.hitNormal;
    tp.impulse = m.impulse;
    tp.attenuation = m.attenuation;
    tp.melee = m.melee;
    return CallFunction(enemy, L"TakeDamage", &tp, sizeof(tp));
}

// The weapon a weapon stimuli set belongs to ("" = plasmid, melee or unknown: kept as is).
const char* WeaponForStimuli(const std::string& id) {
    static const struct { const char* key; const char* weapon; } k[] = {
        {"MachineGun", "PlayerMachineGun"}, {"Rivet", "PlayerRivetGun"}, {"Spear", "PlayerSpearGun"},
        {"RPG", "PlayerLauncher"}, {"Rocket", "PlayerLauncher"}, {"Grenade", "PlayerLauncher"}, {"Buck", "PlayerShotgun"},
        {"Shotgun", "PlayerShotgun"}, {"Slug", "PlayerShotgun"}, {"Drill", "PlayerDrill"}};
    for (const auto& e : k)
        if (id.find(e.key) != std::string::npos) return e.weapon;
    return "";
}
bool IHoldWeapon(void* pawn, const char* weapon) {
    for (void* h : FindObjectsOfClass("Holdable", weapon, 64))
        if (ActorLive(h) && GetObjectProp(h, "Holder") == pawn) return true;
    return false;
}

void OnDamage(uint8_t from, const uint8_t* d, size_t n) {
    if (n < sizeof(DamageMsg)) return;
    DamageMsg m;
    memcpy(&m, d, sizeof(m));
    if (!wire::AllTerminated(m.enemy, m.stimuli)) return;
    if (!wire::PlausibleCoopDamage(m.delta, m.healthAfter, m.critChance, m.attenuation) || !wire::FiniteVec(&m.hitLocation.X, 9)) {
        static wire::RejectLog rejects;
        uint32_t count = 0;
        if (rejects.Note(from, GetTickCount(), count)) Log("combat: player %u's damage message refused: numbers out of range (%u)", from, count);
        return;
    }
    void* enemy = FindByPath(m.enemy);
    if (!enemy || !ActorLive(enemy)) {
        Log("combat: player %u hit %s (%.1f): not on this copy", from, m.enemy, m.delta);
        return;
    }
    if (ModesAny() && ModesProtectedActor(enemy)) return;  // the mode's Little Sister takes no hits
    const float h = Health(enemy);
    if (h <= 0.f) return;  // already dead here
    const uint32_t now = GetTickCount();
    // The host's hits are the authority's own; another player's must come from near the enemy: in weapon range, or in
    // reach for a melee or drill hit.
    const bool checked = from != LocalPlayerId() && from != 0;
    if (checked) {
        const FVector at = ActorLocation(enemy);
        const bool close = m.melee || wire::ClassifyHit(m.stimuli, false) == wire::HitFamily::Drill ||
                           wire::ClassifyHit(m.stimuli, false) == wire::HitFamily::Melee;
        const char* why = "no place known for that player";
        for (const PlayerState& r : RemotePlayers()) {
            if (r.id != from) continue;
            const float dx = r.location.X - at.X, dy = r.location.Y - at.Y, dz = r.location.Z - at.Z;
            why = !wire::WithinReach(dx, dy, dz, wire::kCoopClaimRange) ? "out of range"
                  : close && !wire::WithinReach(dx, dy, dz, wire::kCoopMeleeReach) ? "melee out of reach"
                                                                                  : nullptr;
        }
        if (why) {
            static wire::RejectLog rejects;
            uint32_t count = 0;
            if (rejects.Note(from, now, count)) Log("combat: player %u's hit on %s refused: %s (%u)", from, m.enemy, why, count);
            return;
        }
    }
    // The authoritative copy honours the game's own no-damage gates: the replay below runs TakeDamage with
    // bDoNotTakeAnyDamage set (or no TakeDamage at all when the host lacks the weapon) and then sets Health, which
    // skipped them. RedLight's scripted underwater walker (Script915) went 2000 -> 147.5 from guest machine-gun hits.
    wire::HitGate gate = wire::HitGate::Apply;
    if (IsHost()) {
        void* ctl = GetObjectProp(enemy, "Controller");
        wire::EnemyDamageFlags f;
        f.pawnVulnerable = GetBoolProp(enemy, "bIsVulnerable");
        f.controllerVulnerable = ctl ? GetBoolProp(ctl, "bIsVulnerable") : -1;
        f.doNotTakeAnyDamage = GetBoolProp(enemy, "bDoNotTakeAnyDamage");
        f.doNotDie = GetBoolProp(enemy, "bDoNotDieButTakeDamage");
        f.godMode = ctl ? GetBoolProp(ctl, "bGodMode") : -1;
        gate = wire::GateRemoteEnemyHit(f);
        if (gate == wire::HitGate::Refuse) {
            static std::map<void*, DWORD> lastR;
            if (lastR.size() > 256) lastR.clear();
            if (GetTickCount() - lastR[enemy] > 3000) {
                lastR[enemy] = GetTickCount();
                Log("combat: player %u hit %s (%.1f): not applied, the game has it invulnerable here (bIsVulnerable %d/%d "
                    "bDoNotTakeAnyDamage %d god %d bInvulnerableBody %d), health stays %.1f", from, m.enemy, m.delta,
                    f.pawnVulnerable, f.controllerVulnerable, f.doNotTakeAnyDamage, f.godMode,
                    GetBoolProp(enemy, "bInvulnerableBody"), h);
            }
            return;
        }
    }
    // The health this hit may take: the weapon or plasmid family's cap (a match-mode bot: the mode's damage table), and
    // the peer's damage budget for this second. The shooter's own result (healthAfter) never takes more than that.
    float cap = h;
    if (checked && !PeerHitsUncapped()) {
        cap = ModesAny() && ModesBotIdOf(enemy) >= 0 ? wire::ModeHitCap(m.stimuli, m.melee != 0) : wire::CoopHitCap(m.stimuli, m.melee != 0);
        static wire::DamageBudget budget;
        const float wants = h - wire::CoopHitResult(h, m.delta, m.healthAfter, cap);
        const float may = budget.Charge(from, now, wants);
        if (may < wants) cap = may;
        if (h - wire::CoopHitResult(h, m.delta, m.healthAfter, h) > cap + 0.01f) {
            static wire::RejectLog capped;
            uint32_t count = 0;
            if (capped.Note(from, now, count))
                Log("combat: player %u's hit on %s capped: %.1f -> %.1f claimed, %.1f taken at most (%s; %u such)", from, m.enemy, h,
                    wire::CoopHitResult(h, m.delta, m.healthAfter, h), cap, m.stimuli, count);
        }
    }
    ModesNoteEnemyHit(enemy, from, m.delta);
    if (FunctionParmsSize(enemy, L"TakeDamage") != static_cast<int>(sizeof(TakeDamageParms))) return;
    void* stimuli = FindStimuli(m.stimuli);
    // The damager is the host's own pawn, not the guest's body: TakeDamage keeps it in the enemy's damage/AI records
    // and the save code follows them. With the body (destroyed and respawned on reloads and before saves) or null
    // (no body) the host's save read freed memory or null+0x10/0x29 and the copy crashed (2026-12-23 Education:
    // every failed save came after guest hits had been applied here; none without).
    void* damager = ReadLocalPlayer().pawn;
    if (!damager) return;
    // A weapon's stimuli applied with a damager that doesn't hold that weapon crashed the host in the death code
    // (exe+0x99d2f0 reading null+0x12C: 20:34 RocketSpear on a Brute, 22:22 the guest's machine-gun kill of a Doorman).
    // Such hits use the drill's (every player has the drill) or no stimuli.
    {
        const char* w = WeaponForStimuli(m.stimuli);
        if (*w && !IHoldWeapon(damager, w)) {
            void* alt = IHoldWeapon(damager, "PlayerDrill") ? FindStimuli("DrillSpin_StimuliSet") : nullptr;
            Log("combat: %s is %s's; I don't hold it: %s instead", m.stimuli, w, alt ? "DrillSpin_StimuliSet" : "health only");
            stimuli = alt;
        }
    }
    float target = wire::GatedHealth(gate, h, wire::CoopHitResult(h, m.delta, m.healthAfter, cap));
    // Another guest's lethal hit seen on a guest's copy: held for the host, whose snapshot kills the replica here when
    // its own copy dies (deaths are the host's alone).
    if (!IsHost() && from != 0 && target <= 0.f && RepIsReplica(enemy)) target = h < wire::kHeldDeathFloor ? h : wire::kHeldDeathFloor;
    // Turrets, cameras and bots (SecurityElement, no Controller): a replayed TakeDamage ran their damage and death
    // code on the frozen replica and crashed the guest 10-70 ms later in its physics tick, reading
    // Controller(null)+0x490 at exe+0x5bfa61 (Education SMGTurret 12-23 17:11, Abyss RPGTurret 12-24 05:53).
    // Their damage lands after TakeDamage returns, so the host's delta is 0 and every hit came as "effect-only"
    // (bDoNotTakeAnyDamage off). Here they get a plain health set; their death is the snapshot's (rep.cpp),
    // the path every turret and bot death took without a crash.
    if (IsA(enemy, "SecurityElement") || !GetObjectProp(enemy, "Controller")) {
        if (target > 0.f && target < h) SetHealth(enemy, target);
        else if (target <= 0.f) {
            RepReleaseForDeath(enemy);
            KillEnemyLocally(enemy);
        }
        static DWORD lastS = 0;
        if (GetTickCount() - lastS > 1000) {
            lastS = GetTickCount();
            Log("combat: player %u hit %s: %.1f -> %.1f (security/no controller: health only, no TakeDamage)", from, m.enemy, h, Health(enemy));
        }
        return;
    }
    g_applying = true;
    if (target > 0.f) {
        const int was = GetBoolProp(enemy, "bDoNotTakeAnyDamage");
        // Plasmids: the game's own TakeDamage runs so the effect starts (only a plasmid family's stimuli: any other runs as
        // a weapon hit, its health from the message).
        if (!m.plasmid || !wire::PlasmidEffectStimuli(m.stimuli)) SetBoolProp(enemy, "bDoNotTakeAnyDamage", true);
        if (stimuli) CallTakeDamage(enemy, m, stimuli, damager);
        SetBoolProp(enemy, "bDoNotTakeAnyDamage", was == 1);
        if (Health(enemy) > 0.f) SetHealth(enemy, target);
        Log("combat: player %u hit %s: %.1f -> %.1f%s (%s)", from, m.enemy, h, Health(enemy), m.plasmid ? " [plasmid]" : "", m.stimuli);
    } else {
        RepReleaseForDeath(enemy);
        if (!stimuli) {  // no stimuli this copy may use: the death the local kill code gives
            KillEnemyLocally(enemy);
            Log("combat: player %u killed %s (no usable stimuli: local kill, health now %.1f)", from, m.enemy, Health(enemy));
            g_applying = false;
            return;
        }
        SetHealth(enemy, 1.f);
        if (stimuli) CallTakeDamage(enemy, m, stimuli, damager);
        if (Health(enemy) > 0.f) {
            SetHealth(enemy, 0.f);
            if (stimuli) CallTakeDamage(enemy, m, stimuli, damager);
        }
        Log("combat: player %u killed %s (health now %.1f, stimuli %s)", from, m.enemy, Health(enemy),
            stimuli ? "found" : "missing");
    }
    g_applying = false;
}
// ShockAI.OnDamaged(DamageStimuli, TotalDamageDealt, Damager, HitLocation, HitNormal, HitImpulseDirection, ...):
// plasmids (Electro Bolt, Incinerate...) damage through effects and never call TakeDamage through
// ProcessEvent; this event follows every hit. Hits already seen inside a TakeDamage are skipped.
struct OnDamagedParms {
    void* stimuli;
    float total;
    void* damager;
    FVector hitLocation, hitNormal, impulse;
};
// A shock (Electro Bolt) on another player's body never reaches OnDamaged there: the body takes no damage
// (bDoNotTakeAnyDamage), so only the shocked state is acquired (FFA 12-27: 0 hits from the host's Electro Bolt at g1,
// twice). ShockPlayer.OnDealtDamage(DamageStimuli, TotalDamageDealt, Damagee, HitLocation, HitNormal, Impulse) on the
// local player still names the body: a shock is sent from here like the other plasmid hits (one per 0.4 s a body).
static DWORD g_bodyOnDamagedAt[256];
void LocalDealtDamage(void* obj, void* parms) {
    if (g_applying || !IsNetActive() || !obj || !parms || !PvpActive()) return;
    LocalPlayer me = ReadLocalPlayer();
    if (obj != me.pawn) return;
    auto* p = static_cast<uint8_t*>(parms);
    void* stim = *reinterpret_cast<void**>(p);
    void* damagee = *reinterpret_cast<void**>(p + 8);
    if (!damagee || !stim) return;
    const int body = BodyOwner(damagee);
    if (body < 0 || body > 255) return;
    if (GetTickCount() - g_bodyOnDamagedAt[body] < 300) return;  // OnDamaged sent it already
    const std::string sid = StimuliId(stim);
    if (sid.find("Electro") == std::string::npos) return;
    float delta = *reinterpret_cast<float*>(p + 4);
    bool head = false;
    if (ModesAny()) {
        const int att = LocalPlayerId();
        if (!ModesAllowHit(att, body)) return;
        static std::map<int, DWORD> lastAt;
        if (GetTickCount() - lastAt[body] < 400) return;
        lastAt[body] = GetTickCount();
        delta = ModesDamage(sid, FNameValue{}, FNameValue{}, false, delta, &head, att);
    }
    BodyHitMsg m{};
    wire::Put(m.stimuli, sid.c_str());  // does not fit: empty, never cut
    m.delta = delta;
    m.head = head ? 1 : 0;
    m.hitLocation = *reinterpret_cast<FVector*>(p + 12);
    m.hitNormal = *reinterpret_cast<FVector*>(p + 24);
    m.impulse = *reinterpret_cast<FVector*>(p + 36);
    m.pvp = 1;
    SendMsg(kMsgBodyHit, &m, sizeof(m), static_cast<uint8_t>(body));
    Log("combat: my shock hit player %d's body for %.1f (%s, from OnDealtDamage)", body, delta, sid.c_str());
}
void AfterOnDamaged(void* obj, void* parms) {
    if (g_applying || !IsNetActive() || !obj || !parms) return;
    for (Pending& q : g_stack)
        if (q.enemy == obj) {  // inside a TakeDamage we already handle: the game's number is kept for it
            const float t = static_cast<OnDamagedParms*>(parms)->total;
            if (std::isfinite(t) && t > 0.f) q.dealt += t;
            return;
        }
    auto* op = static_cast<OnDamagedParms*>(parms);
    LocalPlayer me = ReadLocalPlayer();
    if (!me.pawn) return;
    if (!FromLocalPlayer(op->damager, me.pawn) && !IsMyTkObject(obj)) {
        LogUnsentReplicaHit("OnDamaged", obj, op->damager, op->stimuli);
        return;
    }
    const std::string sid = op->stimuli ? StimuliId(op->stimuli) : "";
    const int body = BodyOwner(obj);
    if (body >= 0) {
        // PvP from co-op (!pvp) or a match mode (FFA/TDM: ModesPvpOn). Only g_pvp was checked, so in FFA every plasmid
        // hit on a body was dropped (2026-12-26 RedlightChurch: Incineration g1->host, ElectroBolt g2->g1, 0 hits).
        if (!PvpActive()) return;
        float delta = op->total;
        bool head = false;
        if (ModesAny()) {  // teams, spawn protection, countdown; the shared damage table
            const int att = ModeAttackerId(op->damager);
            if (!ModesAllowHit(att, body)) return;
            // A burn or shock reports OnDamaged every frame or so (often for 0): the table's number once per 0.4 s a body.
            static std::map<int, DWORD> lastAt;
            if (GetTickCount() - lastAt[body] < 400) return;
            lastAt[body] = GetTickCount();
            delta = ModesDamage(sid, FNameValue{}, FNameValue{}, false, delta, &head, att);
        }
        if (delta <= 0.f && sid.empty()) return;
        BodyHitMsg m{};
        wire::Put(m.stimuli, sid.c_str());  // does not fit: empty, never cut
        m.delta = delta;
        m.head = head ? 1 : 0;
        m.hitLocation = op->hitLocation;
        m.hitNormal = op->hitNormal;
        m.impulse = op->impulse;
        m.pvp = 1;
        SendMsg(kMsgBodyHit, &m, sizeof(m), static_cast<uint8_t>(body));
        if (body >= 0 && body < 256) g_bodyOnDamagedAt[body] = GetTickCount();
        Log("combat: my plasmid hit player %d's body for %.1f (%s)", body, delta, sid.c_str());
        return;
    }
    if (!IsEnemy(obj)) return;
    DamageMsg m{};
    if (!wire::Put(m.enemy, RepWirePath(obj))) {  // bound wire strings: never a cut enemy path
        LogWireSkip("combat damage enemy path", RepWirePath(obj));
        return;
    }
    wire::Put(m.stimuli, sid.c_str());  // does not fit: empty, never cut
    m.delta = op->total;
    m.healthAfter = Health(obj);
    m.hitLocation = op->hitLocation;
    m.hitNormal = op->hitNormal;
    m.impulse = op->impulse;
    m.plasmid = 1;
    SendMsg(kMsgDamage, &m, sizeof(m), kToAll);
    Log("combat: plasmid hit %s for %.1f (health now %.1f) with %s", m.enemy, m.delta, m.healthAfter, m.stimuli);
}

std::string PlayerLabel(uint8_t id) {
    if (id == LocalPlayerId()) return "You";
    for (const PlayerState& r : RemotePlayers())
        if (r.id == id) return r.name.empty() ? "Player " + std::to_string(id) : r.name;
    return "Player " + std::to_string(id);
}
void OnKill(uint8_t from, const uint8_t* d, size_t n) {
    if (n < 2 || d[1] != from) return;  // the victim reports its own death
    PostFeed(PlayerLabel(d[0]) + " killed " + PlayerLabel(d[1]));
}
void SetPvp(bool on, bool announce) {
    if (on != g_pvp || announce) PostFeed(on ? "PvP ON: players can hurt each other" : "PvP OFF");
    g_pvp = on;
}
void OnPvp(uint8_t from, const uint8_t* d, size_t n) {
    if (from != 0 || IsHost() || n < 1) return;
    if ((d[0] != 0) != g_pvp) SetPvp(d[0] != 0, false);
}
void OnBodyHit(uint8_t from, const uint8_t* d, size_t n) {
    if (n < sizeof(BodyHitMsg)) return;
    BodyHitMsg m;
    memcpy(&m, d, sizeof(m));
    if (!wire::AllTerminated(m.stimuli, m.attacker)) return;
    if (!std::isfinite(m.delta) || m.delta < 0.f || m.delta > wire::kMaxPvpHit || !wire::FiniteVec(&m.hitLocation.X, 9) ||
        !std::isfinite(m.attenuation))
        return;
    if (!m.pvp && from != 0 && ModesAny()) return;  // match modes: enemies and bots run on the host only
    if (m.pvp && ModesAny() && !PeerHitsUncapped()) {
        // Match modes: the sender took the shared damage table's number; never more than the table gives that stimuli.
        const float cap = wire::ModeHitCap(m.stimuli, m.melee != 0);
        if (m.delta > cap) {
            static wire::RejectLog capped;
            uint32_t count = 0;
            if (capped.Note(from, GetTickCount(), count))
                Log("combat: player %u's hit on me capped: %.1f -> %.1f (%s, the table's most; %u such)", from, m.delta, cap, m.stimuli, count);
            m.delta = cap;
        }
    }
    // Co-op: an enemy's hit on this player's body seen on another player's copy. Its health-only form never takes more
    // than an enemy's hardest hit could (Big Daddy and Big Sister hits are a few hundred at most).
    if (!m.pvp && from != 0 && m.delta > wire::kMaxEnemyBodyHit && !PeerHitsUncapped()) m.delta = wire::kMaxEnemyBodyHit;
    LocalPlayer me = ReadLocalPlayer();
    if (!me.pawn || me.health <= 0.f) return;
    if (m.pvp && !PvpActive()) return;  // PvP was switched off meanwhile
    void* stimuli = FindStimuli(m.stimuli);
    void* attacker = m.pvp ? PuppetActor(from) : m.attacker[0] ? FindByPath(m.attacker) : nullptr;
    const float before = Health(me.pawn);
    if (ModesAny()) {
        // Match modes: the sender's copy already took the table's number. The hit reaction plays (no damage from the
        // game's code), then the mode applies it (death -> respawn / down, never the game's death).
        if (stimuli && attacker && FunctionParmsSize(me.pawn, L"TakeDamage") == static_cast<int>(sizeof(TakeDamageParms))) {
            DamageMsg dm{};
            dm.hitLocation = m.hitLocation;
            dm.hitNormal = m.hitNormal;
            dm.impulse = m.impulse;
            dm.attenuation = m.attenuation;
            dm.melee = m.melee;
            const int was = GetBoolProp(me.pawn, "bDoNotTakeAnyDamage");
            SetBoolProp(me.pawn, "bDoNotTakeAnyDamage", true);
            g_applying = true;
            CallTakeDamage(me.pawn, dm, stimuli, attacker);
            g_applying = false;
            SetBoolProp(me.pawn, "bDoNotTakeAnyDamage", was == 1);
            if (Health(me.pawn) != before) SetHealth(me.pawn, before);
        }
        const int att = m.pvp ? from : ModesBotIdByHostPath(m.attacker);
        ModesLocalHit(m.delta, att >= 0 ? att : kModeAi, m.head != 0, m.stimuli, m.pvp ? nullptr : attacker, true);
        return;
    }
    if (stimuli && attacker && FunctionParmsSize(me.pawn, L"TakeDamage") == static_cast<int>(sizeof(TakeDamageParms))) {
        DamageMsg dm{};
        dm.hitLocation = m.hitLocation;
        dm.hitNormal = m.hitNormal;
        dm.impulse = m.impulse;
        dm.attenuation = m.attenuation;
        dm.melee = m.melee;
        g_applying = true;
        CallTakeDamage(me.pawn, dm, stimuli, attacker);  // armor, difficulty, HUD and death all run
        g_applying = false;
        static DWORD said = 0;
        if (GetTickCount() - said > 1000)
            said = GetTickCount(), Log("combat: body hit on me (%s): measured on player %u's copy %.1f, my health %.1f -> %.1f (my own tonics)",
                                       m.stimuli, from, m.delta, before, Health(me.pawn));
    } else if (!(me.controller && GetBoolProp(me.controller, "bGodMode") == 1)) {  // god mode (test copies) holds
        SetHealth(me.pawn, before - m.delta > 1.f ? before - m.delta : 1.f);
    }
    // The player's own state effects (shock / fire screen and sounds) do not start from a splicer damager's
    // plasmid stimuli: start them directly (ShockPlayer.SetShocked / SetBurning(Effectiveness, Instigator)).
    if (m.pvp) {
        const char* fn = strstr(m.stimuli, "Electro") ? "SetShocked"
                         : (strstr(m.stimuli, "Incinerat") || strstr(m.stimuli, "Fire")) ? "SetBurning" : nullptr;
        static std::map<std::string, DWORD> lastState;
        if (fn && GetTickCount() - lastState[fn] > 1000) {
            lastState[fn] = GetTickCount();
            struct { float eff; void* inst; } sp{1.f, attacker};
            std::wstring wfn(fn, fn + strlen(fn));
            const bool ok = FunctionParmsSize(me.pawn, wfn.c_str()) == static_cast<int>(sizeof(sp)) &&
                            CallFunction(me.pawn, wfn.c_str(), &sp, sizeof(sp));
            Log("combat: PvP %s on me -> %d", fn, ok ? 1 : 0);
        }
    }
    if (m.pvp && Health(me.pawn) >= before && !(me.controller && GetBoolProp(me.controller, "bGodMode") == 1)) {
        // The player's TakeDamage ignores player-weapon stimuli from a splicer damager (no damage at all):
        // apply the measured amount; a lethal one goes through the game's own death (suicide -> Vita-Chamber).
        if (before - m.delta > 0.5f) {
            SetHealth(me.pawn, before - m.delta);
        } else {
            SetHealth(me.pawn, 0.5f);
            ExecConsole(L"suicide");
        }
    }
    if (m.pvp && before > 0.f && Health(me.pawn) <= 0.5f) {
        const uint8_t k[2] = {from, LocalPlayerId()};
        SendMsg(kMsgKill, k, sizeof(k), kToAll);
        PostFeed(PlayerLabel(from) + " killed " + PlayerLabel(LocalPlayerId()));
    }
    static DWORD last = 0;
    if (GetTickCount() - last > 1000) {
        last = GetTickCount();
        Log("combat: hit by %s through player %u's copy: health %.1f -> %.1f (%s)", m.attacker[0] ? m.attacker : "that player (PvP)", from, before,
            Health(me.pawn), stimuli && attacker ? "TakeDamage" : "health only");
    }
}
}  // namespace

// !dbgdirect <s>: for s seconds, log the native callers of PlayerStatsManager.PlayerDirectHit and OnDamaged (test copies;
// the weapon path that ends before the enemy's TakeDamage).
static DWORD g_dbgDirectUntil = 0;
static void DbgHitStack(const char* what) {
    if (!g_dbgDirectUntil || GetTickCount() > g_dbgDirectUntil) return;
    void* fr[40] = {};
    const USHORT n = CaptureStackBackTrace(0, 40, fr, nullptr);
    std::string s;
    const uintptr_t b = ExeBase();
    for (USHORT i = 0; i < n; ++i) {
        const uintptr_t a = reinterpret_cast<uintptr_t>(fr[i]);
        if (a >= b && a < b + 0x3000000) { char t[16]; snprintf(t, sizeof(t), "%x ", static_cast<unsigned>(a - b)); s += t; }
    }
    Log("dbg: %s from exe+ %s", what, s.c_str());
}
static void DbgDirectHit(void*, void*) { DbgHitStack("PlayerDirectHit"); }
static void DbgOnDamaged(void*, void*) { DbgHitStack("OnDamaged"); }
void DebugDirectHits(unsigned seconds) {
    g_dbgDirectUntil = GetTickCount() + seconds * 1000u;
    Log("dbg: hit stacks for %u s", seconds);
}
// --- Story destructibles (2026-12-31) -----------------------------------------------------------------------------
// A level ReactiveActor the story waits on (labeled, and a level script on MessageRAReacted is started by that label)
// that a player breaks (a hit takes its health to 0 / runs its Died reactions) is broken on every copy. Gulag's
// GUL_DestroyPipes ends on DockTube1/2's Died reactions (Script536 'Pillar3ReactScript' -> FinalEscapeScript): a guest's
// grenade broke its own copy only (12-31 03:41), the host's stayed at 200 and the escape never ran there; the quest
// came only by quest sync. A guest reports its own break to the host (msg 125); the host checks it (the actor is here,
// unbroken, not invulnerable here, the guest is near it, once per actor and a per-peer budget each level), breaks its
// own copy with a hit from its own pawn (its Died reactions and scripts run here) and shares it on; the host's own
// breaks go to every guest. Each copy breaks its copy at most once.
namespace {
constexpr uint8_t kMsgBreak = 125;
#pragma pack(push, 1)
struct BreakMsg {
    char path[160];
    char stimuli[96];  // kind 0: the breaking hit's stimuli set name (StimuliSetName); kind 1: the new resistance set
    uint8_t kind;      // 0 broken, 1 resistance set changed (made damageable by a level script)
};
enum : uint8_t { kBreakBroken = 0, kBreakResistance = 1 };
#pragma pack(pop)
struct BreakBefore {
    void* obj;
    float health;
    int diedPending;
};
std::vector<BreakBefore> g_breakStack;  // TakeDamage can nest (a radius hit propagating)
std::string g_breakMap;
std::map<std::string, int> g_storyBreakable;  // label -> 1 a reaction script waits on it, 0 not (per level)
wire::OnceGate g_brokenHere;                  // paths broken here (own or replayed): never twice, never sent back
wire::EnterBudget g_breakBudget(48);          // host: a peer's break claims per level
bool g_applyingBreak = false;
void BreakLevelCheck() {
    const std::string m = CurrentMapName();
    if (m == g_breakMap) return;
    g_breakMap = m, g_storyBreakable.clear(), g_brokenHere.Reset(), g_breakBudget.Reset(), g_breakStack.clear();
}
float ActorFloat(void* a, const char* n, float dflt) {
    const int off = a ? CheckedPropOffset(a, n, "FloatProperty", 4) : -1;
    float f = dflt;
    if (off >= 0) memcpy(&f, static_cast<uint8_t*>(a) + off, 4);
    return f;
}
std::string ActorLabel(void* a, const char* prop = "Label") {
    const int off = a ? CheckedPropOffset(a, prop, "NameProperty", 8) : -1;
    const std::string v = off >= 0 ? NameEntryText(*reinterpret_cast<FNameValue*>(static_cast<uint8_t*>(a) + off)) : "";
    return v == "None" ? "" : v;
}
// Its Died / Destroyed reactions (array<...>): a switch with 1 health and none (Gulag Switch18, "broken" by a Big Daddy's
// shotgun on the host, 12-31 04:21) is no destructible.
int ReactionCount(void* a, const char* prop) {
    const int off = a ? FindPropertyOffset(a, prop) : -1;
    if (off < 0) return 0;
    int32_t num = 0;
    memcpy(&num, static_cast<uint8_t*>(a) + off + 4, 4);
    return num > 0 && num < 1024 ? num : 0;
}
// A level reactive actor by its exact path (FindByPath knows enemies only).
void* FindReactive(const std::string& path) {
    const size_t dot = path.find_last_of('.');
    if (dot == std::string::npos || dot + 1 >= path.size()) return nullptr;
    for (void* o : FindObjectsOfClass("ReactiveActor", path.c_str() + dot + 1, 16))
        if (ObjectPath(o) == path) return o;
    return nullptr;
}
// A story destructible: a level reactive actor (no pawn, pickup, ice, machine, turret, camera or bot: those have their
// own sync) whose label starts a MessageRAReacted script.
bool StoryBreakable(void* a) {
    if (!a || !IsA(a, "ReactiveActor") || IsA(a, "Pawn") || IsA(a, "Pickup")) return false;
    const std::string cls = ClassName(a);
    for (const char* k : {"IceMeltable", "IcicleMeltable", "Turret", "Camera", "Bot", "Machine", "Station", "Container", "Vent"})
        if (cls.find(k) != std::string::npos) return false;
    BreakLevelCheck();
    const std::string pre = g_breakMap + ".";
    if (ObjectPath(a).compare(0, pre.size(), pre) != 0) return false;
    const std::string l = ActorLabel(a);
    if (l.empty() || l == "None") return false;
    if (!ReactionCount(a, "DiedReactions") && !ReactionCount(a, "DestroyedReactions")) return false;
    auto it = g_storyBreakable.find(l);
    if (it != g_storyBreakable.end()) return it->second == 1;
    int yes = 0;
    for (void* sc : FindObjectsOfClass("Script", "", 40000)) {
        void* smc = GetObjectProp(sc, "scriptMessageClass");
        if (!smc || ObjectName(smc) != "MessageRAReacted" || ObjectPath(sc).compare(0, pre.size(), pre) != 0) continue;
        for (const std::string& b : ScriptTriggeredBy(sc))
            if (_stricmp(b.c_str(), l.c_str()) == 0) yes = 1;
        if (yes) break;
    }
    if (g_storyBreakable.size() < 1024) g_storyBreakable[l] = yes;
    return yes == 1;
}
bool Unbroken(void* a) { return ActorLive(a) && ActorFloat(a, "Health", 0.f) > 0.f && GetBoolProp(a, "HasNotExecutedDiedReactions") != 0; }
std::string ResistanceOf(void* a) {
    const int off = a ? CheckedPropOffset(a, "DamageResistanceSetName", "NameProperty", 8) : -1;
    return off >= 0 ? NameEntryText(*reinterpret_cast<FNameValue*>(static_cast<uint8_t*>(a) + off)) : "";
}
// Breaks this copy's actor: health 1, then one hit from this copy's pawn (the reported stimuli first, then common
// ones the actor's resistance set may let through).
bool BreakHere(void* a, const char* stimuli) {
    void* me = ReadLocalPlayer().pawn;
    const int ho = CheckedPropOffset(a, "Health", "FloatProperty", 4);
    if (!me || ho < 0 || FunctionParmsSize(a, L"TakeDamage") != static_cast<int>(sizeof(TakeDamageParms))) return false;
    const float one = 1.f;
    memcpy(static_cast<uint8_t*>(a) + ho, &one, 4);
    g_applyingBreak = true;
    for (const char* st : {stimuli, "FragGrenadeStimuliSet", "RPGStimuliSet", "ElectroBoltBasicStimuliSet", "DrillSpin_StimuliSet"}) {
        void* set = st && *st ? FindStimuli(st) : nullptr;
        if (!set) continue;
        DamageMsg m{};
        m.hitLocation = ActorLocation(a);
        m.attenuation = 1.f;
        CallTakeDamage(a, m, set, me);
        if (!Unbroken(a)) break;
    }
    g_applyingBreak = false;
    return !Unbroken(a);
}
// Resistance changes. A level script's ActionChangeResistanceSet that ran on one copy only left the actor invulnerable
// on the others (Gulag 12-31: Script642 'DockClampScript', the lever's reaction, made DockTube1/2
// ReactiveActorResistanceSet on whichever copy had it on; the other copy's pipes could not be broken at all). Every
// copy watches the actors the level's ActionChangeResistanceSet actions name; a change away from
// InvulnerableResistanceSet goes out (guest -> host -> all), and a copy where that actor is still invulnerable runs the
// level's own action for that label and set (never a set the level does not name for it).
struct ResWatch {
    void* actor;
    std::string path, last;
};
std::vector<ResWatch> g_resWatch;
std::string Lower(std::string v) {
    for (char& c : v) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return v;
}
std::string g_resMap;
void* g_resPawn = nullptr;
std::set<std::string> g_resApplied;  // path|set applied here for another player: not sent back
void* LevelResistanceAction(const std::string& label, const std::string& set) {
    const std::string pre = g_breakMap + ".";
    for (void* a : FindObjectsOfClass("ActionChangeResistanceSet", "", 256)) {
        if (ObjectPath(a).compare(0, pre.size(), pre) != 0) continue;
        const int to = CheckedPropOffset(a, "Target", "NameProperty", 8), ro = CheckedPropOffset(a, "ResistanceSetName", "NameProperty", 8);
        if (to < 0 || ro < 0) continue;
        const std::string t = NameEntryText(*reinterpret_cast<FNameValue*>(static_cast<uint8_t*>(a) + to));
        const std::string r = NameEntryText(*reinterpret_cast<FNameValue*>(static_cast<uint8_t*>(a) + ro));
        if (_stricmp(t.c_str(), label.c_str()) == 0 && _stricmp(r.c_str(), set.c_str()) == 0) return a;
    }
    return nullptr;
}
void UpdateResistanceWatch() {
    static DWORD last = 0;
    if (GetTickCount() - last < 1000) return;
    last = GetTickCount();
    BreakLevelCheck();
    void* pawn = ReadLocalPlayer().pawn;
    if (!pawn) return;
    if (g_resMap != g_breakMap || g_resPawn != pawn) {  // a new level or a reload: the list again, no sends for it
        g_resMap = g_breakMap, g_resPawn = pawn, g_resWatch.clear(), g_resApplied.clear();
        std::set<std::string> labels;
        const std::string pre = g_breakMap + ".";
        for (void* a : FindObjectsOfClass("ActionChangeResistanceSet", "", 256)) {
            const int to = CheckedPropOffset(a, "Target", "NameProperty", 8);
            if (to >= 0 && ObjectPath(a).compare(0, pre.size(), pre) == 0)
                labels.insert(Lower(NameEntryText(*reinterpret_cast<FNameValue*>(static_cast<uint8_t*>(a) + to))));
        }
        if (!labels.empty())
            for (void* o : FindObjectsOfClass("ReactiveActor", "", 40000)) {
                if (g_resWatch.size() >= 64 || ObjectPath(o).compare(0, pre.size(), pre) != 0 || IsA(o, "Pawn")) continue;
                // ActionChangeResistanceSet names a Label or a GroupLabel (Script642: "DockTubes", DockTube1/2's group)
                const std::string l = Lower(ActorLabel(o)), gl = Lower(ActorLabel(o, "GroupLabel"));
                if ((!l.empty() && labels.count(l)) || (!gl.empty() && labels.count(gl))) g_resWatch.push_back({o, ObjectPath(o), ResistanceOf(o)});
            }
        Log("break: watching %u actors whose resistance a level script changes", static_cast<unsigned>(g_resWatch.size()));
        return;
    }
    for (ResWatch& w : g_resWatch) {
        if (!ObjectInGObjects(w.actor) || ObjectPath(w.actor) != w.path) continue;
        const std::string now = ResistanceOf(w.actor);
        if (now == w.last) continue;
        const std::string was = w.last;
        w.last = now;
        if (was != "InvulnerableResistanceSet" || now.empty() || now == "InvulnerableResistanceSet") continue;
        if (g_resApplied.count(w.path + "|" + now)) continue;
        BreakMsg m{};
        m.kind = kBreakResistance;
        if (!wire::Put(m.path, w.path) || !wire::Put(m.stimuli, now)) continue;
        SendMsg(kMsgBreak, &m, sizeof(m), IsHost() ? kToAll : kToHost);
        Log("break: %s ('%s') went %s -> %s here -> %s", w.path.c_str(), ActorLabel(w.actor).c_str(), was.c_str(), now.c_str(),
            IsHost() ? "sent to the guests" : "sent to the host");
    }
}
const char* const kAlreadyChanged = "already changed here";
void OnResistanceMsg(uint8_t from, const BreakMsg& m) {
    void* a = FindReactive(m.path);
    const char* why = nullptr;
    void* act = nullptr;
    if (!a) why = "no such actor here";
    else if (ResistanceOf(a) != "InvulnerableResistanceSet") why = kAlreadyChanged;
    else if (!(act = LevelResistanceAction(ActorLabel(a), m.stimuli)) && !(act = LevelResistanceAction(ActorLabel(a, "GroupLabel"), m.stimuli)))
        why = "the level makes no such change to it";
    if (!why && IsHost()) {
        if (from == 0) return;
        bool inReach = false;
        const FVector at = ActorLocation(a);
        for (const PlayerState& r : RemotePlayers())
            if (r.id == from) inReach = wire::BreakReachOk(r.location.X - at.X, r.location.Y - at.Y, r.location.Z - at.Z);
        if (!inReach) why = "that player is not near it";
        else if (!g_breakBudget.Allow(from)) why = "over the break budget for this level";
    }
    if (why) {
        static wire::RejectLog said;
        uint32_t k = 0;
        if (said.Note(from, GetTickCount(), k))
            Log("break: player %u's resistance change of %s to %s: %s (%s; %u such)", from, m.path, m.stimuli,
                IsHost() && why != kAlreadyChanged ? "refused" : "nothing to do here", why, k);
        return;
    }
    if (g_resApplied.size() < 256) g_resApplied.insert(std::string(m.path) + "|" + m.stimuli);
    uint8_t parms[32] = {};
    const int size = FunctionParmsSize(act, L"latentExecute");
    const bool ok = size >= 0 && size <= 32 && CallFunction(act, L"latentExecute", parms, static_cast<size_t>(size));
    Log("break: player %u's %s went to %s: ran the level's %s here -> %d, now %s", from, m.path, m.stimuli, ObjectPath(act).c_str(), ok,
        ResistanceOf(a).c_str());
    if (IsHost() && ok) SendMsg(kMsgBreak, &m, sizeof(m), kToAll);
}
void BeforeReactiveHit(void* obj, void* parms) {
    if (!IsNetActive() || ModesAny() || g_breakStack.size() > 16) return;
    g_breakStack.push_back({obj, ActorFloat(obj, "Health", 0.f), GetBoolProp(obj, "HasNotExecutedDiedReactions")});
}
void AfterReactiveHit(void* obj, void* parms) {
    if (g_breakStack.empty() || g_breakStack.back().obj != obj) return;
    const BreakBefore b = g_breakStack.back();
    g_breakStack.pop_back();
    if (g_applyingBreak || !parms || !IsNetActive() || ModesAny()) return;
    const bool broke = (b.health > 0.f && ActorFloat(obj, "Health", 0.f) <= 0.f) || (b.diedPending == 1 && GetBoolProp(obj, "HasNotExecutedDiedReactions") == 0);
    if (!broke || !StoryBreakable(obj)) return;
    const std::string path = ObjectPath(obj);
    if (g_brokenHere.Seen(path)) return;
    void* stimuli = *static_cast<void**>(parms);
    void* damager = *reinterpret_cast<void**>(static_cast<uint8_t*>(parms) + 8);
    void* me = ReadLocalPlayer().pawn;
    // A guest reports only its own player's breaks (an enemy's hit on a guest's copy is the host's to make).
    if (!IsHost() && !(me && FromLocalPlayer(damager, me))) return;
    g_brokenHere.First(path);
    NoteReactSource(LocalPlayerId(), obj);  // its reaction scripts may go to the host too (triggers.cpp)
    BreakMsg m{};
    if (!wire::Put(m.path, path)) return;
    wire::Put(m.stimuli, stimuli ? StimuliId(stimuli) : std::string());
    SendMsg(kMsgBreak, &m, sizeof(m), IsHost() ? kToAll : kToHost);
    Log("break: I broke %s ('%s') with %s -> %s", path.c_str(), ActorLabel(obj).c_str(), m.stimuli, IsHost() ? "sent to the guests" : "sent to the host");
}
void OnBreakMsg(uint8_t from, const uint8_t* d, size_t n) {
    if (n < sizeof(BreakMsg) || ModesAny()) return;
    BreakMsg m;
    memcpy(&m, d, sizeof(m));
    if (!wire::AllTerminated(m.path, m.stimuli) || m.kind > kBreakResistance) return;
    BreakLevelCheck();
    if (m.kind == kBreakResistance) {
        OnResistanceMsg(from, m);
        return;
    }
    void* a = FindReactive(m.path);
    const char* why = nullptr;
    if (!a || !StoryBreakable(a)) why = "no such story destructible here";
    else if (g_brokenHere.Seen(m.path) || !Unbroken(a)) why = "broken here already";
    if (!why && IsHost()) {
        if (from == 0) return;
        bool inReach = false;
        const FVector at = ActorLocation(a);
        for (const PlayerState& r : RemotePlayers())
            if (r.id == from) inReach = wire::BreakReachOk(r.location.X - at.X, r.location.Y - at.Y, r.location.Z - at.Z);
        if (!inReach) why = "that player is not near it";
        else if (ResistanceOf(a) == "InvulnerableResistanceSet") why = "it is invulnerable here";
        else if (!g_breakBudget.Allow(from)) why = "over the break budget for this level";
    }
    if (why) {
        static wire::RejectLog said;
        uint32_t k = 0;
        if (said.Note(from, GetTickCount(), k)) Log("break: player %u broke %s: %s (%s; %u such)", from, m.path,
                                                    IsHost() && strcmp(why, "broken here already") != 0 ? "refused" : "nothing to do here", why, k);
        return;
    }
    g_brokenHere.First(m.path);
    if (IsHost()) NoteReactSource(from, a);
    const bool ok = BreakHere(a, m.stimuli);
    Log("break: player %u broke %s ('%s', %s) -> broken here %d", from, m.path, ActorLabel(a).c_str(), m.stimuli, ok);
    if (IsHost() && ok) SendMsg(kMsgBreak, &m, sizeof(m), kToAll);
}
}  // namespace

void StartCombatSync() {
    g_pvp = Cfg().pvp;  // host's setting; a guest follows the host's 82
    RegisterMsgHandler(kMsgPvp, &OnPvp);
    RegisterMsgHandler(kMsgKill, &OnKill);
    RegisterMsgHandler(kMsgBodyHit, &OnBodyHit);
    RegisterMsgHandler(kMsgDamage, &OnDamage);
    RegisterMsgHandler(kMsgBreak, &OnBreakMsg);
    RegisterEventHook("VengeanceShared.ReactiveActor.TakeDamage", &BeforeReactiveHit, true);
    RegisterEventHook("VengeanceShared.ReactiveActor.TakeDamage", &AfterReactiveHit, false);
    for (const char* f : kTakeDamageFns) {
        RegisterEventHook(f, &BeforeTakeDamage, true);
        RegisterEventHook(f, &AfterTakeDamage, false);
    }
    RegisterEventHook("ShockAI.ShockAI.OnDamaged", &AfterOnDamaged, false);
    RegisterEventHook("ShockGame.ShockPlayer.OnDealtDamage", &LocalDealtDamage, false);
    RegisterEventHook("ShockGame.PlayerStatsManager.PlayerDirectHit", &DbgDirectHit, true);
    RegisterEventHook("ShockAI.ShockAI.OnDamaged", &DbgOnDamaged, true);
}

// Host: tells everyone the PvP setting every 3 s (late joiners, toggles).
void UpdateNoChamberWait();
// ShockGameInfo keeps the players' weapon damage in a deferred list (native: TArray at GameInfo+0x76c, 0x5c-byte entries:
// +0 target, +4 stimuli instance, +8 damage, +0xc damager) and applies one entry per tick (exe+0x8302e0). Eden's
// Fire_Medium10 burns dyn_gurney0, which the level puts 33 uu from it: about 2 zero-damage entries a frame, so the list
// grew past 28000 and no later hit (rivets, drill, plasmids, by any player) was ever applied (2026-12-26: host and guest
// rivets on Eden did nothing; a !hurt TakeDamage did). Zero-damage entries with no damager for a target that already
// has one waiting are dropped here; the first one stays, so the fire still reaches the prop.
static void PruneDeferredDamage() {
    static DWORD last = 0;
    if (GetTickCount() - last < 250) return;
    last = GetTickCount();
    LocalPlayer me = ReadLocalPlayer();
    void* lvl = me.pawn ? GetObjectProp(me.pawn, "Level") : nullptr;
    void* game = lvl ? GetObjectProp(lvl, "Game") : nullptr;
    if (!game || !IsA(game, "ShockGameInfo") || !CheckedNativeRange(game, 0x76c, 12, "deferred damage list")) return;
    struct Arr { uint8_t* data; int32_t num, max; };
    auto* a = reinterpret_cast<Arr*>(static_cast<uint8_t*>(game) + 0x76c);
    if (!a->data || a->num < 16 || a->num > a->max || a->max > 4000000) return;
    constexpr int kEntry = 0x5c;
    void* first = *reinterpret_cast<void**>(a->data);
    if (!ObjectInGObjects(first)) return;  // not the layout we know
    std::map<void*, int> zeroSeen;
    int out = 0, dropped = 0;
    void* top = nullptr;
    int topN = 0;
    for (int i = 0; i < a->num; ++i) {
        uint8_t* e = a->data + i * kEntry;
        void* target = *reinterpret_cast<void**>(e);
        float dmg = 0.f;
        memcpy(&dmg, e + 8, 4);
        void* damager = *reinterpret_cast<void**>(e + 0xc);
        if (i > 0 && target && !damager && dmg <= 0.f && zeroSeen[target]++ > 0) {
            ++dropped;
            if (zeroSeen[target] > topN) topN = zeroSeen[target], top = target;
            continue;
        }
        if (target && !damager && dmg <= 0.f && i == 0) zeroSeen[target]++;
        if (out != i) memmove(a->data + out * kEntry, e, kEntry);
        ++out;
    }
    if (!dropped) return;
    const int was = a->num;
    a->num = out;
    static int said = 0;
    if (said++ < 20 || was > 200)
        Log("combat: deferred damage list had %d entries: %d zero-damage repeats dropped (most for %s), %d left", was, dropped,
            top ? ObjectPath(top).c_str() : "-", out);
}
// A hacked turret is on the players' side, but it kept shooting a player body (Ghetto SMGTurret_Ghetto0, 2026-12-23
// 01:37: hits on player 1's body every 2 s after the hack). Turret::GetTargetPriority (exe+0x978840) ranks the
// commander's current AttackTarget at 4 whenever the target is not IsPlayer (+0x144), before the hacked check that
// spares pawns perceived as players (+0x4e0, which bodies answer 1). A body stays IsPlayer 0 (see puppets.cpp), so a
// turret that was attacking a body when it was hacked never let go. Its target is cleared here, and it looks again.
static void ReleaseHackedTurretTargets() {
    static DWORD last = 0;
    if (GetTickCount() - last < 500) return;
    last = GetTickCount();
    for (void* ca : FindObjectsOfClass("TurretCommanderAction", "", 64)) {
        void* t = GetObjectProp(ca, "AttackTarget");
        if (!t || PuppetOwnerOf(t) < 0) continue;
        void* tur = GetObjectProp(ca, "MyTurret");
        if (!tur || GetBoolProp(tur, "bIsHacked") != 1) continue;
        if (ModesHackHoldRunning()) continue;  // the mode's team rule owns machine targets (hackhold.cpp FilterTargets)
        const int off = CheckedPropOffset(ca, "AttackTarget", "ObjectProperty", 4);
        if (off < 0) continue;
        *reinterpret_cast<void**>(static_cast<uint8_t*>(ca) + off) = nullptr;
        const bool other = CallFunction(ca, L"CheckForOtherAvailableTargets");
        static DWORD lastLog = 0;
        if (GetTickCount() - lastLog > 2000) {
            lastLog = GetTickCount();
            Log("combat: hacked %s was attacking player %d's body: target cleared (looks again %d)", ObjectPath(tur).c_str(),
                PuppetOwnerOf(t), other);
        }
    }
}
void UpdateCombat() {
    UpdateNoChamberWait();
    if (IsNetActive() && !ModesAny()) UpdateResistanceWatch();
    if (IsNetActive() || ModesAny()) PruneDeferredDamage();
    if (IsNetActive() && !g_pvp) ReleaseHackedTurretTargets();
    static DWORD last = 0;
    if (!IsHost() || !IsNetActive() || GetTickCount() - last < 3000) return;
    last = GetTickCount();
    const uint8_t on = g_pvp ? 1 : 0;
    SendMsg(kMsgPvp, &on, 1, kToAll);
}
void DebugPvp(int on) {  // !pvp on|off (host)
    if (!IsHost()) {
        Log("pvp: only the host decides (now %d)", g_pvp);
        return;
    }
    SetPvp(on != 0, true);
    const uint8_t v = g_pvp ? 1 : 0;
    SendMsg(kMsgPvp, &v, 1, kToAll);
}
bool PvpOn() { return g_pvp; }
// !pvp <arg> (BS1 18a9930): only on/1/off/0 change PvP. "!pvp scores" from a command file switched PvP off, because
// anything but on/1 meant off.
void PvpCommand(const char* arg) {
    switch (ParsePvpArg(arg)) {
        case kPvpArgOn: DebugPvp(1); break;
        case kPvpArgOff: DebugPvp(0); break;
        case kPvpArgScores:
            if (ModesAny()) ModesCommand("match status");
            else Log("pvp: scores: co-op PvP keeps no scores (PvP %s); match modes: !match status", g_pvp ? "on" : "off");
            break;
        case kPvpArgReset: Log("pvp: reset: co-op PvP keeps no scores; nothing changed (PvP %s)", g_pvp ? "on" : "off"); break;
        case kPvpArgStatus: Log("pvp: %s", g_pvp ? "on" : "off"); break;
        default: Log("pvp: usage: !pvp on|off|status|scores|reset ('%s' changes nothing; PvP stays %s)", arg ? arg : "", g_pvp ? "on" : "off"); break;
    }
}

float EnemyHealth(void* pawn) { return Health(pawn); }
void SetEnemyHealth(void* pawn, float h) { SetHealth(pawn, h); }
float EnemyMaxHealth(void* pawn) {
    const int off = MaxHealthOff(pawn);
    return off >= 0 ? *reinterpret_cast<const float*>(static_cast<uint8_t*>(pawn) + off) : 0.f;
}
void SetEnemyMaxHealth(void* pawn, float h) {
    const int off = MaxHealthOff(pawn);
    if (off >= 0 && std::isfinite(h) && h > 0.f) *reinterpret_cast<float*>(static_cast<uint8_t*>(pawn) + off) = h;
}
// Kills an enemy on this copy through its own death code (a lethal TakeDamage at 1 health).
void KillEnemyLocally(void* enemy) {
    void* st = FindStimuli("StandardRivet_StimuliSet");
    if (!st) {
        for (void* o : FindObjectsOfClass("DamageStimuliSet", "", 20000))
            if (!StimuliId(o).empty()) { st = o; break; }
    }
    DamageMsg m{};
    m.hitLocation = ActorLocation(enemy);
    m.attenuation = 1.f;
    LocalPlayer me = ReadLocalPlayer();
    g_applying = true;
    SetBoolProp(enemy, "bDoNotTakeAnyDamage", false);
    if (!IsHost() && RepIsReplica(enemy)) SetBoolProp(enemy, "bDoNotDieButTakeDamage", false);  // its held death (rep.cpp)
    SetHealth(enemy, 1.f);
    if (st) CallTakeDamage(enemy, m, st, me.pawn);
    if (Health(enemy) > 0.f) {
        SetHealth(enemy, 0.f);
        if (st) CallTakeDamage(enemy, m, st, me.pawn);
    }
    g_applying = false;
}

// !ap killseq <enemy>: the host's kill sequence for a guest's lethal hit (OnDamage), run locally (testing).
void DebugKillSequence(void* enemy) {
    void* st = FindStimuli("MagnumRivet_StimuliSet");
    LocalPlayer me = ReadLocalPlayer();
    if (!st || !me.pawn || !enemy) return;
    DamageMsg m{};
    m.hitLocation = ActorLocation(enemy);
    m.attenuation = 1.f;
    g_applying = true;
    SetHealth(enemy, 1.f);
    CallTakeDamage(enemy, m, st, me.pawn);
    const float after1 = Health(enemy);
    if (Health(enemy) > 0.f) {
        SetHealth(enemy, 0.f);
        CallTakeDamage(enemy, m, st, me.pawn);
    }
    g_applying = false;
    Log("killseq: %s health after first hit %.1f, now %.1f", ObjectPath(enemy).c_str(), after1, Health(enemy));
}

// !ap die: the local player takes a lethal enemy hit through its own TakeDamage (the game's death, then its Vita-Chamber
// respawn; tests). Console "suicide" left a 0-health pawn that never died (09:01). An enemy's stimuli and a live AI as
// the damager: the player's TakeDamage ignores player-weapon stimuli from a splicer.
void DebugKillLocalPlayer() {
    LocalPlayer me = ReadLocalPlayer();
    if (!me.pawn) return;
    void* st = FindStimuli("HumanAggressorSMGWeaponHardStimuliSet");
    if (!st) st = FindStimuli("HumanAggressorSMGWeaponStimuliSet");
    void* by = nullptr;
    for (void* a : FindObjectsOfClass("BaseShockAI", "", 2000))
        if (ActorLive(a) && Health(a) > 0.f && PuppetOwnerOf(a) < 0 && GetBoolProp(a, "bHidden") != 1 &&
            ClassName(a).find("Helpless") == std::string::npos && (IsA(a, "Aggressor") || IsA(a, "MadDaddy") || IsA(a, "Protector"))) { by = a; break; }  // not a Scout (did 0, 09:09)
    // RedLight 12-26 01:32: no live splicer at the time (spawned ones died at once) -> nothing done. Any other AI then, a hidden
    // one included (a guest's own hidden enemies, a corpse-free test spawn): the damager only names who hit.
    if (!by)
        for (void* a : FindObjectsOfClass("BaseShockAI", "", 2000))
            if (ActorLive(a) && PuppetOwnerOf(a) < 0 && (IsA(a, "Aggressor") || IsA(a, "MadDaddy") || IsA(a, "Protector"))) { by = a; break; }
    if (!st || !by) return Log("die: stimuli %p damager %p: nothing done", st, by);
    DamageMsg m{};
    m.hitLocation = ActorLocation(me.pawn);
    m.attenuation = 1.f;
    // As an applied hit: on a guest, hits from this copy's own (host-run) enemies are dropped by the pre-hook.
    // BS2's low-health grace (ShockPlayer.LowHealthInvulnerabilityTime / ...LevelTime) kept every hit at 1 HP (12-26 00:24: three
    // players, health 1 for good, all god flags off): both are 0 for this test hit and put back after it.
    float* grace[2] = {};
    float graceWas[2] = {};
    const char* graceNames[2] = {"LowHealthInvulnerabilityTime", "LowHealthInvulnerabilityLevelTime"};
    for (int i = 0; i < 2; ++i) {
        const int off = CheckedPropOffset(me.pawn, graceNames[i], "FloatProperty", 4);
        if (off < 0) continue;
        grace[i] = reinterpret_cast<float*>(static_cast<uint8_t*>(me.pawn) + off);
        graceWas[i] = *grace[i], *grace[i] = 0.f;
    }
    g_applying = true;
    SetHealth(me.pawn, 1.f);
    for (int i = 0; i < 5 && Health(me.pawn) > 0.f; ++i) CallTakeDamage(me.pawn, m, st, by);
    // A damager whose hits do nothing (Gulag 12-31 03:15: SpawnedAssassin_Gulag_Helpless14, health stayed 1): the next
    // live splicer (up to 8 tried).
    if (Health(me.pawn) > 0.f) {
        int tried = 0;
        for (void* a : FindObjectsOfClass("BaseShockAI", "", 2000)) {
            if (Health(me.pawn) <= 0.f || tried >= 8) break;
            if (a == by || !ActorLive(a) || Health(a) <= 0.f || PuppetOwnerOf(a) >= 0 || !IsA(a, "Aggressor") ||
                ClassName(a).find("Helpless") != std::string::npos)
                continue;
            ++tried, by = a;
            for (int i = 0; i < 5 && Health(me.pawn) > 0.f; ++i) CallTakeDamage(me.pawn, m, st, by);
        }
    }
    g_applying = false;
    for (int i = 0; i < 2; ++i)
        if (grace[i]) *grace[i] = graceWas[i];
    Log("die: hit by %s with %s: health now %.1f", ObjectPath(by).c_str(), StimuliId(st).c_str(), Health(me.pawn));
}

// !ammo [n]: fill the current weapon's magazine (or set it to n rounds) and EVE (test copies).
void DebugAmmo(int set) {
    LocalPlayer me = ReadLocalPlayer();
    if (!me.pawn) return;
    void* w = GetObjectProp(me.pawn, "CrtWeapon");
    const int rounds = w ? CheckedPropOffset(w, "RoundsRemaining", "IntProperty", 4) : -1,
              mag = w ? CheckedPropOffset(w, "BaseMagazineSize", "IntProperty", 4) : -1;
    if (rounds >= 0 && mag >= 0) {
        auto* b = static_cast<uint8_t*>(w);
        *reinterpret_cast<int32_t*>(b + rounds) = set >= 0 ? set : *reinterpret_cast<int32_t*>(b + mag);
    }
    // BS2 keeps each ammo type's loaded rounds in PlayerWeapon.AmmoRoundsRemaining (the drill's fuel is [0]); n sets [0].
    const int ao = w && set >= 0 ? CheckedPropOffset(w, "AmmoRoundsRemaining", "ArrayProperty", 12) : -1;
    if (ao >= 0) {
        struct { int32_t* data; int32_t num, max; } a{};
        memcpy(&a, static_cast<uint8_t*>(w) + ao, sizeof(a));
        if (a.data && a.num > 0) a.data[0] = set;
    }
    float eve = 100.f;
    CallFunction(me.pawn, L"AddBioAmmo", &eve, sizeof(eve));
    Log("ammo: %s rounds %d", w ? ObjectPath(w).c_str() : "(no weapon)",
        rounds >= 0 ? *reinterpret_cast<int32_t*>(static_cast<uint8_t*>(w) + rounds) : -1);
}

// Autopilot test cheat: one player hit on this enemy with the rivet gun's stimuli (found once), through the same
// TakeDamage path as a real hit (so it is shared like one).
bool AutopilotHit(void* enemy, bool fire) {
    LocalPlayer me = ReadLocalPlayer();
    if (!me.pawn || !enemy || !ActorLive(enemy)) return false;
    if (IsA(enemy, "Pawn")) {
        if (Health(enemy) <= 0.f) return false;
    } else {
        // A reactive actor shot for a quest (Abyss's speakers, SecurityHackUnit: Health 1): only with the same
        // TakeDamage layout as a pawn's.
        float h = 0.f;
        const int off = CheckedPropOffset(enemy, "Health", "FloatProperty", 4);
        if (off >= 0) h = *reinterpret_cast<const float*>(static_cast<uint8_t*>(enemy) + off);
        if (off < 0 || h <= 0.f || FunctionParmsSize(enemy, L"TakeDamage") != sizeof(TakeDamageParms)) {
            static void* said = nullptr;
            if (said != enemy) said = enemy, Log("autopilot hit: %s not hit (health %.0f, TakeDamage parms %d)", ObjectPath(enemy).c_str(), h,
                                                 FunctionParmsSize(enemy, L"TakeDamage"));
            return false;
        }
    }
    // Incinerate's stimuli (a plasmid every player starts with): weapon hits did 0 to Abyss's Big Daddy
    // (SpawnedMadDaddy_Abyss_Launcher0 1800 -> 1800, MadDaddyResistanceSet) while the guest's fire took Big Sisters down.
    if (fire) {
        static void* fs = nullptr;
        if (!fs || !ObjectInGObjects(fs)) {
            fs = nullptr;
            for (void* o : FindObjectsOfClass("DamageStimuliSet", "", 20000))
                if (StimuliId(o) == "FireStimuliSet") fs = o;
            Log("autopilot hit: FireStimuliSet %s", fs ? "found" : "not found");
        }
        if (!fs) return false;
        DamageMsg m{};
        m.hitLocation = ActorLocation(enemy);
        m.attenuation = 1.f;
        CallTakeDamage(enemy, m, fs, me.pawn);
        return true;
    }
    // A rotation of weapon stimuli: repeated hits of one kind did ~0 to the first Bouncer after a few (11:33, 18.8 -> 0.1).
    // Only the player's starting weapons (rivet gun, drill): a RocketSpear / RPG hit on Ghetto's intro Brute was
    // followed 0.6 s later by a host crash at a bad address (20:34, effects of weapons not on the map).
    static const char* kIds[] = {"MagnumRivet_StimuliSet", "DrillSpin_StimuliSet", "MagnumRivet_StimuliSet",
                                 "DrillSpin_StimuliSet", "MagnumRivet_StimuliSet", "DrillSpin_StimuliSet"};
    static void* stim[6] = {};
    static size_t next = 0;
    if (!stim[0] || !ObjectInGObjects(stim[0])) {
        for (auto& x : stim) x = nullptr;
        for (void* o : FindObjectsOfClass("DamageStimuliSet", "", 20000)) {
            const std::string id = StimuliId(o);
            for (int k = 0; k < 6; ++k)
                if (!stim[k] && id == kIds[k]) stim[k] = o;
        }
        int n = 0;
        for (auto* x : stim) n += x != nullptr;
        Log("autopilot hit: %d of 6 stimuli found", n);
    }
    void* st = nullptr;
    for (int k = 0; k < 6 && !st; ++k, ++next) st = stim[next % 6];
    if (!st) return false;
    DamageMsg m{};
    m.hitLocation = ActorLocation(enemy);
    m.attenuation = 1.f;
    CallTakeDamage(enemy, m, st, me.pawn);
    return true;
}

// !phit <player id> <stimuli substring> [bone]: the local player hits that player's body (PvP / modes tests; same hooks
// as a real hit). bone: a bone name for highBone (e.g. a head bone for headshot tests).
void DebugHitBody(int id, const char* stimuliSub, const char* bone) {
    LocalPlayer me = ReadLocalPlayer();
    void* body = id >= 0 && id < 255 ? PuppetActor(static_cast<uint8_t>(id)) : nullptr;
    void* st = nullptr;
    for (void* o : FindObjectsOfClass("DamageStimuliSet", "", 20000))
        if (StimuliId(o).find(stimuliSub) != std::string::npos) { st = o; break; }
    if (!me.pawn || !body || !st) return Log("phit: no body %d or stimuli '%s'", id, stimuliSub);
    TakeDamageParms tp{};
    tp.stimuli = st;
    tp.damager = me.pawn;
    tp.hitLocation = ActorLocation(body);
    tp.attenuation = 1.f;
    if (bone && *bone) LookupName(bone, tp.highBone), tp.lowBone = tp.highBone;
    const bool ok = CallFunction(body, L"TakeDamage", &tp, sizeof(tp));
    Log("phit: body %d (%s) with %s bone '%s' -> %d", id, ObjectPath(body).c_str(), StimuliId(st).c_str(), bone ? bone : "", ok);
}

// !hurt <name substring> <damage stimuli substring>: the local player hits the nearest matching enemy
// (test of the damage path; goes through the same hooks as a real hit).
void DebugHurt(const char* enemySub, const char* stimuliSub) {
    LocalPlayer me = ReadLocalPlayer();
    if (!me.pawn) return;
    void* best = nullptr;
    float bestD = 1e30f;
    // "actor:<name>": any actor (ice to melt, a destructible), not only enemies.
    const bool anyActor = strncmp(enemySub, "actor:", 6) == 0;
    for (void* o : FindObjectsOfClass(anyActor ? "Actor" : "BaseShockAI", anyActor ? enemySub + 6 : enemySub, 400)) {
        Log("hurt: candidate %s enemy %d live %d health %.1f", ObjectPath(o).c_str(), IsEnemy(o), ActorLive(o), Health(o));
        if (anyActor ? !ActorLive(o) : (!IsEnemy(o) || !ActorLive(o) || Health(o) <= 0.f || GetBoolProp(o, "bHidden") == 1)) continue;
        const FVector a = ActorLocation(o);
        const float dx = a.X - me.location.X, dy = a.Y - me.location.Y, dz = a.Z - me.location.Z;
        const float d = dx * dx + dy * dy + dz * dz;
        if (d < bestD) bestD = d, best = o;
    }
    // Stimuli by archetype path substring ("-": any non-transient set); lists the first few ids.
    std::vector<void*> st;
    int listed = 0;
    for (void* o : FindObjectsOfClass("DamageStimuliSet", "", 20000)) {
        const std::string id = StimuliId(o);
        if (id.empty()) continue;
        if (listed < 60) Log("hurt: stimuli %s", id.c_str()), ++listed;
        if (st.empty() && (strcmp(stimuliSub, "-") == 0 || id.find(stimuliSub) != std::string::npos))
            st.push_back(o);
    }
    const bool self = strncmp(enemySub, "me", 2) == 0;  // "me" / "me0".."me3": hurt myself, damager = me or that body
    if (self) best = enemySub[2] ? PuppetActor(static_cast<uint8_t>(enemySub[2] - '0')) : me.pawn;
    if (self && best) {
        void* dmg = best;
        best = me.pawn;
        DamageMsg m{};
        m.hitLocation = me.location;
        m.attenuation = 1.f;
        if (!st.empty()) CallTakeDamage(me.pawn, m, st[0], dmg);
        Log("hurt: me by %s with %s -> health %.1f", ObjectPath(dmg).c_str(), st.empty() ? "-" : ObjectPath(st[0]).c_str(), Health(me.pawn));
        return;
    }
    if (!best || st.empty()) {
        Log("hurt: no enemy '%s' or stimuli '%s'", enemySub, stimuliSub);
        return;
    }
    DamageMsg m{};
    m.hitLocation = ActorLocation(best);
    m.attenuation = 1.f;
    Log("hurt: %s (health %.1f) with %s, TakeDamage parms %d", ObjectPath(best).c_str(), Health(best),
        ObjectPath(st[0]).c_str(), FunctionParmsSize(best, L"TakeDamage"));
    CallTakeDamage(best, m, st[0], me.pawn);
    Log("hurt: health now %.1f", Health(best));
}
// --- Vita-Chamber nearest the host (user decision 2026-12-25) ------------------------------------------------
// A co-op player who dies comes back at the Vita-Chamber nearest the living host, not the game's own choice: the
// guest revived at chambers 12,000-20,000 uu from the host, across the level. The game picks the station with the
// static native BaseResurrectionStation.GetClosestStation(Player) (exec exe+0x7f2380, thiscall(FFrame&, Result),
// ret 8), then MovePlayerToStation. The hook lets the original run (it reads the parameters and writes the result),
// then replaces the result with the station nearest the host that CanResurrectHere. The game's rule stays when this
// copy is the host, no host is alive on this map, a match mode runs, or no station qualifies.
namespace {
using ExecFn_t = void(__fastcall*)(void* self, void* edx, void* stack, void* result);
ExecFn_t g_origClosestStation = nullptr;
}  // namespace
bool g_vitaOffTest = false;  // TEST (!ap novita): every chamber unusable, to see the no-chamber death path
namespace {
void __fastcall HookClosestStation(void* self, void* edx, void* stack, void* result) {
    g_origClosestStation(self, edx, stack, result);
    if (result && g_vitaOffTest) {
        Log("vita: TEST chambers disabled: GetClosestStation -> None (the game's was %s)",
            *static_cast<void**>(result) ? ObjectPath(*static_cast<void**>(result)).c_str() : "-");
        *static_cast<void**>(result) = nullptr;
        return;
    }
    if (!result || IsHost() || !IsNetActive() || ModesAny()) return;
    void* gameChoice = *static_cast<void**>(result);
    const std::string map = CurrentMapName();
    const PlayerState* host = nullptr;
    const auto remotes = RemotePlayers();
    for (const auto& r : remotes)
        if (r.id == 0) host = &r;
    if (!host || host->map != map || (host->flags & kPlayerDead) || host->ageMs > 5000) {
        Log("vita: game's station %s kept (host %s)", gameChoice ? ObjectPath(gameChoice).c_str() : "-",
            !host ? "unknown" : host->map != map ? "on another map" : (host->flags & kPlayerDead) ? "dead" : "stale");
        return;
    }
    void* best = nullptr;
    float bd = 1e30f;
    for (void* st : FindObjectsOfClass("BaseResurrectionStation", "", 64)) {
        if (!ActorLive(st) || ObjectPath(st).compare(0, map.size() + 1, map + ".") != 0) continue;
        uint32_t ok = 0;
        if (!CallFunction(st, L"CanResurrectHere", &ok, sizeof(ok)) || !(ok & 1)) continue;
        const FVector l = ActorLocation(st);
        const float dx = l.X - host->location.X, dy = l.Y - host->location.Y, dz = l.Z - host->location.Z;
        const float d = dx * dx + dy * dy + dz * dz;
        if (d < bd) bd = d, best = st;
    }
    if (!best) {
        Log("vita: no usable station near the host: the game's %s kept", gameChoice ? ObjectPath(gameChoice).c_str() : "-");
        return;
    }
    *static_cast<void**>(result) = best;
    auto distTo = [&](void* st) {
        if (!st) return -1.f;
        const FVector l = ActorLocation(st);
        const float dx = l.X - host->location.X, dy = l.Y - host->location.Y, dz = l.Z - host->location.Z;
        return sqrtf(dx * dx + dy * dy + dz * dz);
    };
    Log("vita: station nearest the host %s (%.0f uu from it) instead of the game's %s (%.0f uu)", ObjectPath(best).c_str(),
        distTo(best), gameChoice ? ObjectPath(gameChoice).c_str() : "-", distTo(gameChoice));
}
}  // namespace
// --- No Vita-Chamber: wait for a teammate (user decision 2026-12-25) --------------------------------------------
// On a map with no usable chamber (or !ap novita, TEST) a co-op player who is about to die while a teammate on the map
// still lives does not die: the game's death there reloads the last save (GetClosestStation -> None, 12:02: the guest
// reloaded and travelled back). The pawn is kept alive (bDoNotDieButTakeDamage, then bDoNotTakeAnyDamage), hidden,
// reported dead to the others (its body is gone there) and the camera follows a living teammate. Back on the next
// level (map change). When nobody on the map lives any more, the waiting players die for real: the game reloads.
namespace {
bool g_waiting = false;
std::string g_waitMap;
void* g_waitPawn = nullptr;
DWORD g_waitSince = 0;
bool g_armed = false;
int StationsUsable(const std::string& map) {
    int n = 0;
    for (void* st : FindObjectsOfClass("BaseResurrectionStation", "", 64)) {
        if (!ActorLive(st) || ObjectPath(st).compare(0, map.size() + 1, map + ".") != 0) continue;
        uint32_t ok = 0;
        if (CallFunction(st, L"CanResurrectHere", &ok, sizeof(ok)) && (ok & 1)) ++n;
    }
    return n;
}
const PlayerState* LivingMate(const std::string& map, std::vector<PlayerState>& keep) {
    keep = RemotePlayers();
    for (const auto& r : keep)
        if (r.map == map && !(r.flags & kPlayerDead) && r.ageMs < 5000) return &r;
    return nullptr;
}
void SetView(void* pc, void* target) {
    if (pc && target && FunctionParmsSize(pc, L"SetViewTarget") == 4) CallFunction(pc, L"SetViewTarget", &target, 4);
}
void EndWait(const LocalPlayer& me, const char* why) {
    if (!g_waiting) return;
    g_waiting = false;
    if (me.pawn) {
        SetBoolProp(me.pawn, "bDoNotTakeAnyDamage", false);
        SetBoolProp(me.pawn, "bHidden", false);
        float mx = 100.f;
        const bool levelChange = strcmp(why, "level change") == 0;  // a reloaded save keeps its own health
        const int off = FindPropertyOffset(me.pawn, "MaxHealth");
        if (off >= 0) mx = *reinterpret_cast<const float*>(static_cast<const uint8_t*>(me.pawn) + off);
        if (levelChange || Health(me.pawn) < 2.f) SetEnemyHealth(me.pawn, mx > 0.f ? mx : 100.f);
        SetView(me.controller, me.pawn);
    }
    Log("vita: waiting over (%s) after %lu s: back at %.0f hp", why, (GetTickCount() - g_waitSince) / 1000,
        me.pawn ? Health(me.pawn) : 0.f);
}
}  // namespace
bool NoChamberWaiting() { return g_waiting; }
void DebugEndNoChamberWait() {  // !ap endwait: a test ends its own spectator wait (the level end does it in play)
    LocalPlayer me = ReadLocalPlayer();
    if (!g_waiting) return Log("vita: endwait: not waiting");
    EndWait(me, "TEST endwait");
}
void UpdateNoChamberWait() {
    LocalPlayer me = ReadLocalPlayer();
    const std::string map = CurrentMapName();
    if (g_waiting && (!me.pawn || me.pawn != g_waitPawn || map != g_waitMap)) {
        if (!me.pawn) return;  // loading: the next pawn ends it
        EndWait(me, map != g_waitMap ? "level change" : "new pawn");
    }
    if (!me.pawn || !IsNetActive() || ModesAny()) {
        if (g_armed && me.pawn) SetBoolProp(me.pawn, "bDoNotDieButTakeDamage", false), g_armed = false;
        return;
    }
    std::vector<PlayerState> rs;
    const PlayerState* mate = LivingMate(map, rs);
    static DWORD chk = 0;
    static int usable = 1;
    static std::string usableMap;
    if (GetTickCount() - chk > 2000 || usableMap != map) chk = GetTickCount(), usableMap = map, usable = StationsUsable(map);
    const bool chamberless = g_vitaOffTest || usable == 0;
    const bool arm = chamberless && me.health > 0.f;
    static void* armedPawn = nullptr;
    if (g_armed && armedPawn != me.pawn) g_armed = false;  // a new pawn (load, travel) has the flag unset
    if (!g_waiting && arm != g_armed) {
        g_armed = arm, armedPawn = me.pawn;
        SetBoolProp(me.pawn, "bDoNotDieButTakeDamage", arm);
        Log("vita: no usable Vita-Chamber on %s%s: a death %s", map.c_str(), g_vitaOffTest ? " (TEST: disabled)" : "",
            arm ? "is held off (wait for a teammate; everyone down: the host's last save)" : "as the game has it");
    }
    static bool reloadAsked = false;
    if (!g_waiting && g_armed && me.health <= 2.f) {
        g_waiting = true, g_waitMap = map, g_waitPawn = me.pawn, g_waitSince = GetTickCount(), reloadAsked = false;
        SetBoolProp(me.pawn, "bDoNotTakeAnyDamage", true);
        SetBoolProp(me.pawn, "bHidden", true);
        SetEnemyHealth(me.pawn, 1.f);
        CallFunction(me.pawn, L"CeaseFiring");
        if (mate)
            if (void* body = PuppetActor(mate->id)) SetView(me.controller, body);
        Log("vita: down with no Vita-Chamber here: waiting as a spectator%s%s until the level ends or everyone is down",
            mate ? " on " : "", mate ? mate->name.c_str() : " (nobody else alive)");
    }
    if (!g_waiting) return;
    if (me.health < 1.f) SetEnemyHealth(me.pawn, 1.f);
    static DWORD view = 0;
    if (mate && GetTickCount() - view > 3000) {  // a teammate's body may be re-made: keep the camera on one alive
        view = GetTickCount();
        if (void* body = PuppetActor(mate->id)) SetView(me.controller, body);
    }
    static DWORD noneSince = 0;
    if (mate) {
        noneSince = 0;
        // Everyone was down and the host reloaded its save (alive again): a guest takes the host's save.
        if (reloadAsked && !IsHost() && mate->id == 0) {
            reloadAsked = false;
            Log("vita: the host is back after everyone was down: asking for its save");
            RequestGameSync();
        }
        return;
    }
    if (!noneSince) noneSince = GetTickCount();
    if (GetTickCount() - noneSince < 2000 || reloadAsked) return;
    reloadAsked = true;
    if (IsHost()) {
        Log("vita: everyone is down: the host reloads its last save");
        if (!HostReloadLastSave("everyone is down, no Vita-Chamber")) {  // no save: the game's own death
            g_waiting = false, g_armed = false;
            SetBoolProp(me.pawn, "bDoNotTakeAnyDamage", false);
            SetBoolProp(me.pawn, "bDoNotDieButTakeDamage", false);
            SetBoolProp(me.pawn, "bHidden", false);
        }
    } else {
        Log("vita: everyone is down: waiting for the host's reload");
    }
}

void InstallVitaNearHostHook() {
    static bool done = false;
    if (done) return;
    done = true;
    static const uint8_t kPro[] = {0x55, 0x8B, 0xEC, 0x6A, 0xFF, 0x68};
    auto* fn = reinterpret_cast<uint8_t*>(ExeBase() + 0x7f2380);
    if (memcmp(fn, kPro, sizeof(kPro)) != 0) {
        Log("vita: GetClosestStation exec at exe+0x7f2380 differs: not hooked (the game's own station rule)");
        return;
    }
    const bool ok = MH_CreateHook(fn, reinterpret_cast<void*>(&HookClosestStation), reinterpret_cast<void**>(&g_origClosestStation)) == MH_OK &&
                    MH_EnableHook(fn) == MH_OK;
    Log("vita: Vita-Chamber nearest the host (GetClosestStation hook) %s", ok ? "installed" : "FAILED");
}

}  // namespace coop
