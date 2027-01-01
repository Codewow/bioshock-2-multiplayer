// Hack and Hold (BS1 0.1.4 hackhold.cpp, rebuilt for BS2; docs/new-modes.md). A TDM-based mode: the level's turrets,
// security cameras and health stations start neutral each round. A player hacks one through the game's own hacking
// screen (the minigame or a Hack Tool dart); the host checks the claim (reach, rate, team, life) and gives the machine
// to the hacker's team. Every held machine scores its team HackHoldPoints per second; the first team to
// HoldScoreLimit, or the better score at the time limit, wins.
//
// MACHINES RUN ON THE HOST. Its turrets shoot; a turret's hit on the local player or on a body counts only on the
// other team of its owner (HackHoldMayAttack); a neutral machine hurts nobody. A guest's own copy of a turret is
// cosmetic: its hits on that guest are dropped (the host's turret hits the guest's body, and that hit is sent).
// On the host the machine's native state follows the owner: held by the host's team = natively hacked (it spares the
// host's team, which the TDM flags make "players" there, and fights the rest), else not hacked (it fights the host's
// team). Targets that break the rule are cleared every 250 ms (TurretCommanderAction.AttackTarget).
// HEALTH STATIONS: free while the mode runs (cost properties set to 0 and put back after); a station held by the
// other team refuses its heal on the user's copy (the health jump next to it is undone, with a banner).
// BOTS: a bot standing 4 s within 300 uu of a machine its team does not hold takes it.
// Messages: 138 (host -> all: state on change / every 500 ms, machine names every 10 s), 142 (claim, -> host).
#include "modes_int.h"
#include "modewire.h"

#include <windows.h>
#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "combat.h"
#include "config.h"
#include "engine.h"
#include "log.h"
#include "net.h"
#include "puppets.h"
#include "world.h"

namespace coop {
namespace mi {
namespace {
struct Machine {
    void* actor = nullptr;
    std::string name;  // object name (the level's own actor: the same on every copy of the fresh map)
    uint8_t kind = kHhTurret, owner = 0xFF, flags = 0;
    FVector at{};
    int botTeam = -1;
    DWORD botSince = 0;
    int nativeFor = -1;  // host: the owner its native state was last set for (-1 none)
};
struct Cost {
    void* obj;
    int off;
    bool isFloat;
    uint32_t was;
};
std::vector<Machine> g_m;          // host: authoritative; client: from message 138
uint16_t g_round = 0;
std::string g_level;               // the level the list belongs to
std::vector<Cost> g_costs;         // health station costs set to 0 (put back at the end)
DWORD g_lastFire = 0;
int g_guestFreed = -1;             // guest: stations its costs were last set for
std::map<int, DWORD> g_lastHack;   // host: player -> last accepted capture
DWORD g_lastState = 0, g_lastPaths = 0, g_lastScore = 0, g_lastTargets = 0;
bool g_dirty = false;
int g_scoreLimit = 300, g_perMachine = 1, g_maxHealth = 8;
bool g_botCapture = true;
// local heal refusal
float g_lastHealth = -1.f;
DWORD g_refuseUntil = 0;

const char* KindName(uint8_t k) { return k == kHhTurret ? "turret" : k == kHhCamera ? "camera" : "health station"; }
float Dist(const FVector& a, const FVector& b) {
    const float dx = a.X - b.X, dy = a.Y - b.Y, dz = a.Z - b.Z;
    return sqrtf(dx * dx + dy * dy + dz * dz);
}
bool InMap(void* a) {
    const std::string pre = CurrentMapName() + ".";
    return ObjectPath(a).compare(0, pre.size(), pre) == 0;
}
bool NameOk(const std::string& n) {
    if (n.empty() || n.size() > kHhMaxPath) return false;
    for (char c : n)
        if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '.' || c == '_' || c == '-')) return false;
    return true;
}
int IndexOf(const void* a) {
    if (!a) return -1;
    for (size_t i = 0; i < g_m.size(); ++i)
        if (g_m[i].actor == a) return static_cast<int>(i);
    return -1;
}
bool IsStation(void* a) {
    const std::string c = ClassName(a);
    return c.find("Health") != std::string::npos;
}

// ---- health station costs ----------------------------------------------------------------------------------
void FreeStations(bool on) {
    if (!on) {
        int n = 0;
        for (const Cost& c : g_costs)
            if (ObjectInGObjects(c.obj)) memcpy(static_cast<uint8_t*>(c.obj) + c.off, &c.was, 4), ++n;
        if (n) Log("hackhold: health station costs put back (%d)", n);
        g_costs.clear();
        return;
    }
    if (!g_costs.empty()) return;
    // BS2 (live 19:10): ShockMachine.InitialCost and CostIncreaseFactor are both FloatProperty; the int names are kept
    // for other builds. Each candidate is set only if the station has it with that type (logged).
    static const char* const kNames[] = {"InitialCost", "Cost", "BaseCost", "HealthCost", "Price", "CostIncreaseFactor",
                                         "CostMultiplier"};
    for (const Machine& m : g_m) {
        if (m.kind != kHhHealth || !ActorLive(m.actor)) continue;
        std::string set;
        for (const char* n : kNames) {
            if (FindPropertyOffset(m.actor, n) < 0) continue;
            bool isFloat = true;
            int off = CheckedPropOffset(m.actor, n, "FloatProperty", 4);
            if (off < 0) isFloat = false, off = CheckedPropOffset(m.actor, n, "IntProperty", 4);
            if (off < 0) continue;
            Cost c{m.actor, off, isFloat, 0};
            memcpy(&c.was, static_cast<uint8_t*>(m.actor) + off, 4);
            memset(static_cast<uint8_t*>(m.actor) + off, 0, 4);  // 0 and 0.f are both all-zero bits
            g_costs.push_back(c);
            set += std::string(" ") + n;
        }
        Log("hackhold: %s free:%s", m.name.c_str(), set.empty() ? " no cost property found (live check)" : set.c_str());
    }
}

// ---- native machine state (host) -------------------------------------------------------------------------------
void SetNative(Machine& m) {
    if (m.kind == kHhHealth || !ActorLive(m.actor)) return;
    const int want = m.owner <= 1 && m.owner == TeamOfPid(LocalPid()) ? 1 : 0;
    if (m.nativeFor == m.owner) return;
    m.nativeFor = m.owner;
    void* me = LocalPawnNow();
    const int before = HackedState(m.actor);
    if (want && me) {
        if (FunctionParmsSize(m.actor, L"SetHacked") == 4) CallFunction(m.actor, L"SetHacked", &me, 4);
        SetBoolProp(m.actor, "bIsHacked", true);
    } else {
        SetBoolProp(m.actor, "bIsHacked", false);
        const int off = FindPropertyOffset(m.actor, "CurrentOwner") >= 0 ? CheckedPropOffset(m.actor, "CurrentOwner", "ObjectProperty", 4) : -1;
        if (off >= 0) *reinterpret_cast<void**>(static_cast<uint8_t*>(m.actor) + off) = nullptr;
    }
    Log("hackhold: %s owner %s: native hacked %d -> %d (wanted %d)", m.name.c_str(), TeamName(m.owner), before, HackedState(m.actor), want);
}

// ---- machine list (host) ---------------------------------------------------------------------------------------
void Collect() {
    g_m.clear();
    g_level = CurrentMapName();
    auto add = [&](void* a, uint8_t kind) {
        if (g_m.size() >= static_cast<size_t>(kHhMaxMachines) || !ActorLive(a) || !InMap(a) || IndexOf(a) >= 0) return;
        Machine m;
        m.actor = a;
        m.name = ObjectName(a);
        if (!NameOk(m.name)) return;
        m.kind = kind;
        m.at = ActorLocation(a);
        g_m.push_back(m);
    };
    for (void* a : FindObjectsOfClass("Turret", "", 64)) add(a, kHhTurret);
    for (void* a : FindObjectsOfClass("SecurityCamera", "", 64)) add(a, kHhCamera);
    // Health stations nearest the middle of the play area, up to HackHoldHealth.
    const auto& nodes = SpawnNodes();
    FVector mid{};
    for (const FVector& v : nodes) mid.X += v.X, mid.Y += v.Y, mid.Z += v.Z;
    if (!nodes.empty()) mid.X /= nodes.size(), mid.Y /= nodes.size(), mid.Z /= nodes.size();
    std::vector<void*> st;
    for (void* a : FindObjectsOfClass("ShockMachine", "", 256))
        if (ActorLive(a) && InMap(a) && IsStation(a)) st.push_back(a);
    std::sort(st.begin(), st.end(), [&](void* a, void* b) { return Dist(ActorLocation(a), mid) < Dist(ActorLocation(b), mid); });
    for (size_t i = 0; i < st.size() && static_cast<int>(i) < g_maxHealth; ++i) add(st[i], kHhHealth);
    int n[kHhKinds] = {};
    for (const Machine& m : g_m) ++n[m.kind];
    Log("hackhold: %u machines on %s: %d turrets, %d cameras, %d health stations", static_cast<unsigned>(g_m.size()), g_level.c_str(),
        n[kHhTurret], n[kHhCamera], n[kHhHealth]);
    if (g_m.empty()) FeedAll("Hack and Hold: this map has no turrets, cameras or health stations here");
}

void SendState() {
    if (!IsNetActive()) return;
    HhWireEntry e[kHhMaxMachines];
    const int n = static_cast<int>((std::min)(g_m.size(), static_cast<size_t>(kHhMaxMachines)));
    for (int i = 0; i < n; ++i) e[i] = HhWireEntry{g_m[i].kind, g_m[i].owner, g_m[i].flags, g_m[i].at.X, g_m[i].at.Y, g_m[i].at.Z};
    uint8_t buf[5 + kHhMaxMachines * 15];
    const size_t len = HackHoldWriteState(g_round, e, n, buf, sizeof(buf));
    if (len) SendMsg(kMsgHackHold, buf, len, kToAll, true);
}
void SendPaths() {
    if (!IsNetActive() || g_m.empty()) return;
    std::vector<const char*> names;
    for (const Machine& m : g_m) names.push_back(m.name.c_str());
    int first = 0;
    while (first < static_cast<int>(names.size())) {
        uint8_t buf[900];
        int wrote = 0;
        const size_t len = HackHoldWritePaths(g_round, names.data(), first, static_cast<int>(names.size()) - first, buf, sizeof(buf), &wrote);
        if (!len || wrote <= 0) break;
        SendMsg(kMsgHackHold, buf, len, kToAll, true);
        first += wrote;
    }
}

void Take(int idx, uint8_t team, const std::string& who) {
    Machine& m = g_m[idx];
    if (m.owner == team) return;
    m.owner = team;
    m.flags = 0;
    m.botSince = 0;
    m.botTeam = -1;
    SetNative(m);
    g_dirty = true;
    FeedAll(who + " took a " + KindName(m.kind) + " for " + TeamName(team));
    Log("hackhold: %s (%s) -> %s by %s", m.name.c_str(), KindName(m.kind), TeamName(team), who.c_str());
}

// A capture claim from player `pid` (the host's own hack, or message 142).
void HostClaim(int pid, int idx) {
    if (idx < 0 || idx >= static_cast<int>(g_m.size())) return;
    const uint8_t team = TeamOfPid(pid);
    if (team > 1) {
        Log("hackhold: claim by %d refused: no team", pid);
        return;
    }
    FVector at{};
    bool dead = true;
    if (pid == LocalPid()) {
        void* me = LocalPawnNow();
        if (me) at = ActorLocation(me), dead = LocalDownNow() || PawnHealth(me) <= 0.f;
    } else {
        for (const PlayerState& r : RemotePlayers())
            if (r.id == pid) at = r.location, dead = (r.flags & kPlayerDead) != 0;
    }
    const DWORD now = GetTickCount();
    auto it = g_lastHack.find(pid);
    const uint32_t gap = it == g_lastHack.end() ? 0xFFFFFFFFu : now - it->second;
    const float d = Dist(at, g_m[idx].at);
    if (!HackHoldPlausibleHack(d, dead, gap)) {
        Log("hackhold: claim by %d on %s refused (distance %.0f, dead %d, %u ms since the last)", pid, g_m[idx].name.c_str(), d, dead, gap);
        return;
    }
    g_lastHack[pid] = now;
    Take(idx, team, NameOf(pid));
}

void OnClaim(uint8_t from, const uint8_t* d, size_t n) {
    if (!Host() || CurMode() != kHackHold || CurState() != kMatch) return;
    HhClaim c;
    if (!HackHoldParseClaim(d, n, &c) || c.roundId != g_round) return;
    HostClaim(from, c.index);
}

// ---- client: state from the host ---------------------------------------------------------------------------------
void Resolve(Machine& m) {
    if ((m.actor && ActorLive(m.actor)) || m.name.empty()) return;
    m.actor = nullptr;
    const char* cls = m.kind == kHhTurret ? "Turret" : m.kind == kHhCamera ? "SecurityCamera" : "ShockMachine";
    for (void* a : FindObjectsOfClass(cls, m.name.c_str(), 8))
        if (ObjectName(a) == m.name && InMap(a)) m.actor = a;
}
void PathCb(void*, int index, const char* text, size_t len) {
    if (index < 0 || index >= kHhMaxMachines) return;
    if (static_cast<size_t>(index) >= g_m.size()) g_m.resize(index + 1);
    const std::string n(text, len);
    if (g_m[index].name != n) g_m[index].name = n, g_m[index].actor = nullptr;
    Resolve(g_m[index]);
}
void OnState(uint8_t from, const uint8_t* d, size_t n) {
    if (from != 0 || Host() || n < 2) return;
    uint16_t round = 0;
    if (d[1] == kHhKindPaths) {
        if (HackHoldParsePaths(d, n, &round, &PathCb, nullptr) < 0) return;
        g_round = round;
        return;
    }
    HhWireEntry e[kHhMaxMachines];
    const int got = HackHoldParseState(d, n, &round, e, kHhMaxMachines);
    if (got < 0) return;
    if (round != g_round || g_level != CurrentMapName()) {
        g_round = round;
        g_level = CurrentMapName();
    }
    g_m.resize(got);
    for (int i = 0; i < got; ++i) {
        Machine& m = g_m[i];
        if (m.owner != e[i].owner && e[i].owner <= 1 && CurState() == kMatch)
            BannerLocal(std::string(TeamName(e[i].owner)) + " took a " + KindName(e[i].kind), 3000);
        m.kind = e[i].kind, m.owner = e[i].owner, m.flags = e[i].flags;
        m.at = FVector{e[i].x, e[i].y, e[i].z};
    }
}

// The local player's heal at a station the other team holds is undone (on its own copy: the heal is local).
void HealGuard() {
    void* me = LocalPawnNow();
    if (!me) return;
    const float h = PawnHealth(me);
    const uint8_t team = TeamOfPid(LocalPid());
    // A mode respawn fills health too (with spawn protection on): that is no heal.
    if (g_lastHealth >= 0.f && h > g_lastHealth + 4.f && !SpawnProtectedNow() && !LocalDownNow()) {
        const FVector at = ActorLocation(me);
        for (const Machine& m : g_m) {
            if (m.kind != kHhHealth || HackHoldMayHeal(m.owner, team) || Dist(at, m.at) > 260.f) continue;
            SetPawnHealth(me, g_lastHealth, -1.f);
            if (GetTickCount() > g_refuseUntil) {
                Log("hackhold: heal at %s refused: %s holds it (%.0f -> %.0f undone)", m.name.c_str(), TeamName(m.owner), g_lastHealth, h);
                BannerLocal(std::string(TeamName(m.owner)) + " holds this station: it heals only its team", 3000);
            }
            g_refuseUntil = GetTickCount() + 3000;
            return;
        }
    }
    g_lastHealth = h;
}

// Host: a turret's target that breaks the rule is dropped; it looks again.
void FilterTargets() {
    const uint8_t hostTeam = TeamOfPid(LocalPid());
    void* hostPawn = LocalPawnNow();
    const std::vector<PlayerPos> bots = LiveBots();
    for (void* ca : FindObjectsOfClass("TurretCommanderAction", "", 64)) {
        void* t = GetObjectProp(ca, "AttackTarget");
        void* tur = GetObjectProp(ca, "MyTurret");
        const int idx = IndexOf(tur);
        if (!t || idx < 0) continue;
        const uint8_t owner = g_m[idx].owner;
        int team = -2;  // -2: some other actor
        if (t == hostPawn) team = hostTeam;
        else if (PuppetOwnerOf(t) >= 0) team = TeamOfPid(PuppetOwnerOf(t));
        else
            for (const PlayerPos& b : bots)
                if (b.actor == t) team = TeamOfPid(b.id);
        const bool ok = team == -2 ? owner <= 1 : HackHoldMayAttack(owner, static_cast<uint8_t>(team));
        if (ok) continue;
        const int off = CheckedPropOffset(ca, "AttackTarget", "ObjectProperty", 4);
        if (off < 0) continue;
        *reinterpret_cast<void**>(static_cast<uint8_t*>(ca) + off) = nullptr;
        CallFunction(ca, L"CheckForOtherAvailableTargets");
        static DWORD lastLog = 0;
        if (GetTickCount() - lastLog > 3000)
            lastLog = GetTickCount(), Log("hackhold: %s (%s) may not attack %s: target cleared", g_m[idx].name.c_str(), TeamName(owner),
                                          ObjectName(t).c_str());
    }
}

// Host: held turrets shoot remote players of the other team (see SendMachineHit). The target is the nearest one within
// kTurretReach the turret's own CanSee passes; it is also set as the commander's AttackTarget so the turret aims and
// fires at the body on every copy. The host's own pawn is left to the native turret (its shots land: 19:27 live).
constexpr float kTurretReach = 2000.f;
int g_turretDps = 20;
bool TurretSees(void* turret, void* target) {
    static int size = -2, offOther = -1, offRet = -1;
    if (size == -2) {
        size = FunctionParmsSize(turret, L"CanSee");
        offOther = FunctionParamOffset(turret, L"CanSee", "Other");
        offRet = FunctionParamOffset(turret, L"CanSee", "ReturnValue");
        Log("hackhold: turret CanSee parms %d (other %d ret %d)", size, offOther, offRet);
    }
    if (size <= 0 || size > 32 || offOther < 0 || offRet < 0) return true;  // no sight check here: range only
    uint8_t parms[32] = {};
    memcpy(parms + offOther, &target, sizeof(target));
    if (!CallFunction(turret, L"CanSee", parms, static_cast<size_t>(size))) return false;
    return *reinterpret_cast<uint32_t*>(parms + offRet) != 0;
}
void TurretFire(float seconds) {
    const std::vector<PlayerPos> players = LivePlayers();
    const std::vector<PlayerPos> bots = LiveBots();
    std::map<void*, void*> commander;  // turret -> its TurretCommanderAction
    for (void* ca : FindObjectsOfClass("TurretCommanderAction", "", 64))
        if (void* t = GetObjectProp(ca, "MyTurret")) commander[t] = ca;
    for (const Machine& m : g_m) {
        if (m.kind != kHhTurret || m.owner > 1 || !ActorLive(m.actor)) continue;
        const PlayerPos* best = nullptr;
        float bestD = kTurretReach;
        for (const PlayerPos& p : players) {
            if (p.id == LocalPid() || !p.actor || TeamOfPid(p.id) > 1 || TeamOfPid(p.id) == m.owner) continue;
            const float d = Dist(p.at, ActorLocation(m.actor));
            if (d < bestD && TurretSees(m.actor, p.actor)) best = &p, bestD = d;
        }
        auto it = commander.find(m.actor);
        if (!best) {
            // Bots of the other team: the native turret picks its own targets by the host's sides (held by the other
            // team than the host's, it is unhacked here and never took the host's team's bots: 12-31, a Blue-held
            // turret cleared Blue bots and left a Red bot in sight alone). Such a bot is set as its target; the native
            // shots then hit it on the host (combat.cpp lets a held machine's hits on the other team's bots through).
            if (it == commander.end()) continue;
            void* cur = GetObjectProp(it->second, "AttackTarget");
            const PlayerPos* bb = nullptr;
            float bbD = kTurretReach;
            for (const PlayerPos& b : bots) {
                if (TeamOfPid(b.id) > 1 || TeamOfPid(b.id) == m.owner) continue;
                if (b.actor == cur) { bb = nullptr; break; }  // already on one
                const float d = Dist(b.at, ActorLocation(m.actor));
                if (d < bbD && TurretSees(m.actor, b.actor)) bb = &b, bbD = d;
            }
            if (!bb) continue;
            const int off = CheckedPropOffset(it->second, "AttackTarget", "ObjectProperty", 4);
            if (off >= 0) *reinterpret_cast<void**>(static_cast<uint8_t*>(it->second) + off) = bb->actor;
            static DWORD lastB = 0;
            if (GetTickCount() - lastB > 3000)
                lastB = GetTickCount(), Log("hackhold: %s (%s) targets bot %d (%.0f uu)", m.name.c_str(), TeamName(m.owner), bb->id, bbD);
            continue;
        }
        if (it != commander.end() && GetObjectProp(it->second, "AttackTarget") != best->actor) {
            const int off = CheckedPropOffset(it->second, "AttackTarget", "ObjectProperty", 4);
            if (off >= 0) *reinterpret_cast<void**>(static_cast<uint8_t*>(it->second) + off) = best->actor;
        }
        SendMachineHit(static_cast<uint8_t>(best->id), m.actor, g_turretDps * seconds, "SMGTurretMinigunEasyStimuliSet");
        static DWORD lastLog = 0;
        if (GetTickCount() - lastLog > 3000)
            lastLog = GetTickCount(), Log("hackhold: %s (%s) fires at player %d (%.0f uu)", m.name.c_str(), TeamName(m.owner), best->id, bestD);
    }
}

void ReadSettings() {
    const std::wstring ini = ConfigPath();
    auto get = [&](const wchar_t* sec, const wchar_t* k, int def, int lo, int hi) {
        const int v = static_cast<int>(GetPrivateProfileIntW(sec, k, def, ini.c_str()));
        return v < lo ? lo : v > hi ? hi : v;
    };
    g_scoreLimit = get(L"Match", L"HoldScoreLimit", 300, 0, 30000);
    g_perMachine = get(L"PvP", L"HackHoldPoints", 1, 1, 100);
    g_maxHealth = get(L"Match", L"HackHoldHealth", 8, 0, kHhMaxMachines);
    g_botCapture = get(L"Match", L"BotHackGoals", 1, 0, 1) != 0;
    g_turretDps = get(L"Match", L"HackHoldTurretDps", 20, 0, 200);
}
}  // namespace

bool HackHoldIsMachine(const void* a) { return IndexOf(a) >= 0; }

void HackHoldStart() {
    ReadSettings();
    RegisterMsgHandler(kMsgHackHold, &OnState);
    RegisterMsgHandler(kMsgHackClaim, &OnClaim);
}

void HackHoldBegin(bool newRound) {
    g_lastHealth = -1.f;
    if (!Host()) return;
    if (newRound || g_level != CurrentMapName() || g_m.empty()) {
        ReadSettings();
        g_round = RoundId();
        FreeStations(false);
        Collect();
    }
    for (Machine& m : g_m) m.owner = 0xFF, m.flags = 0, m.botSince = 0, m.botTeam = -1, m.nativeFor = -1, SetNative(m);
    g_lastHack.clear();
    FreeStations(true);
    SendPaths();
    SendState();
    g_lastPaths = g_lastState = GetTickCount();
}

void HackHoldEnd() {
    FreeStations(false);
    g_guestFreed = -1;
    if (!g_m.empty()) Log("hackhold: round over (%u machines)", static_cast<unsigned>(g_m.size()));
    g_m.clear();
    g_level.clear();
    g_lastHealth = -1.f;
}

void HackHoldHostTick(float) {
    const DWORD now = GetTickCount();
    if (now - g_lastScore >= 1000) {
        g_lastScore = now;
        std::vector<uint8_t> owners;
        for (const Machine& m : g_m) owners.push_back(m.owner);
        int pts[2] = {0, 0};
        HackHoldPoints(owners.data(), static_cast<int>(owners.size()), g_perMachine, pts);
        AddTeamScore(0, pts[0]);
        AddTeamScore(1, pts[1]);
    }
    if (g_botCapture) {
        const std::vector<PlayerPos> bots = LiveBots();
        for (Machine& m : g_m) {
            int team = -1;
            for (const PlayerPos& b : bots) {
                const uint8_t t = TeamOfPid(b.id);
                if (t <= 1 && t != m.owner && Dist(b.at, m.at) < 300.f) team = t;
            }
            const uint8_t flags = team >= 0 ? kHhFlagCapturing : 0;
            if (flags != m.flags) m.flags = flags, g_dirty = true;
            if (team < 0) {
                m.botSince = 0, m.botTeam = -1;
                continue;
            }
            if (m.botTeam != team) m.botTeam = team, m.botSince = now;
            if (now - m.botSince >= 4000) Take(static_cast<int>(&m - g_m.data()), static_cast<uint8_t>(team), "A bot");
        }
    }
    if (now - g_lastTargets >= 250) g_lastTargets = now, FilterTargets();
    if (now - g_lastFire >= 500) g_lastFire = now, TurretFire(0.5f);
    if (g_dirty || now - g_lastState >= 500) g_dirty = false, g_lastState = now, SendState();
    if (now - g_lastPaths >= 10000) g_lastPaths = now, SendPaths();
}

void HackHoldTick(float) {
    static DWORD lastResolve = 0;
    if (!Host() && GetTickCount() - lastResolve > 2000) {  // a name not found here is looked up again every 2 s
        lastResolve = GetTickCount();
        int stations = 0;
        for (Machine& m : g_m) {
            Resolve(m);
            if (m.kind == kHhHealth && ActorLive(m.actor)) ++stations;
        }
        // The guest's own stations are free too (live 19:11: only the host's were). Redone when more are found.
        if (stations != g_guestFreed) {
            g_guestFreed = stations;
            FreeStations(false);
            if (stations) FreeStations(true);
        }
    }
    HealGuard();
}

// By class as well: the level sweep runs before Collect() at the countdown (19:09 live: Education's turrets and
// camera were put away first, "0 turrets, 0 cameras").
bool HackHoldKeeps(const void* a) { return IndexOf(a) >= 0 || IsA(a, "Turret") || IsA(a, "SecurityCamera"); }

bool HackHoldCheckOver(std::string& why, uint8_t& winnerTeam) {
    for (int t = 0; t < 2; ++t)
        if (g_scoreLimit > 0 && TeamScore(t) >= g_scoreLimit) {
            winnerTeam = static_cast<uint8_t>(t);
            why = std::string(TeamName(t)) + " team held out to " + std::to_string(g_scoreLimit);
            return true;
        }
    return false;  // the time limit is the TDM one (better team score wins)
}

int HackHoldOwnerOf(const void* actor, std::string* name) {
    const int idx = IndexOf(actor);
    if (idx < 0) return -1;
    if (name) *name = g_m[idx].name;
    return g_m[idx].owner <= 1 ? g_m[idx].owner : -1;
}
bool HackHoldMachineHit(void* attacker, int victim, bool fromHost) {
    const int idx = IndexOf(attacker);
    if (idx < 0) return true;  // not a machine of the mode
    if (!Host() && !fromHost) return false;  // a guest's own copy of a turret is cosmetic: the host's turret hits
    return HackHoldMayAttack(g_m[idx].owner, TeamOfPid(victim));
}

void HackHoldHud(std::string& top, std::vector<std::string>& lines) {
    int held[2] = {0, 0}, neutral = 0;
    for (const Machine& m : g_m) (m.owner <= 1 ? held[m.owner] : neutral) += 1;
    const uint8_t me = TeamOfPid(LocalPid());
    top = "HACK AND HOLD   Red " + std::to_string(TeamScore(0)) + " : " + std::to_string(TeamScore(1)) + " Blue   you: " + TeamName(me);
    lines.push_back("Red holds " + std::to_string(held[0]) + "  |  " + std::to_string(neutral) + " neutral  |  Blue holds " +
                    std::to_string(held[1]) + (g_scoreLimit > 0 ? "   (to " + std::to_string(g_scoreLimit) + ")" : ""));
}

void HackHoldTags(std::vector<ModeTag>& out) {
    void* me = LocalPawnNow();
    const FVector at = me ? ActorLocation(me) : FVector{};
    for (const Machine& m : g_m) {
        const char* k = m.kind == kHhTurret ? "T" : m.kind == kHhCamera ? "C" : "H";
        char b[48];
        snprintf(b, sizeof(b), "[%s] %.0f m%s", k, Dist(at, m.at) / 52.5f, (m.flags & kHhFlagCapturing) ? " (taking)" : "");
        FVector p = m.at;
        p.Z += 60.f;
        out.push_back(ModeTag{p, b, TeamColour(m.owner)});
    }
}

bool HackHoldCommand(const char* line) {
    if (strncmp(line, "hackhold", 8) != 0 || (line[8] != ' ' && line[8])) return false;
    const char* a = line[8] ? line + 9 : "";
    if (!*a || !strcmp(a, "status")) {
        Log("hackhold: status: %u machines (round %u), score Red %d Blue %d, limit %d", static_cast<unsigned>(g_m.size()), g_round,
            TeamScore(0), TeamScore(1), g_scoreLimit);
        for (const Machine& m : g_m)
            Log("hackhold:   %s %s owner %s at (%.0f, %.0f, %.0f) here %s native %d", KindName(m.kind), m.name.c_str(), TeamName(m.owner),
                m.at.X, m.at.Y, m.at.Z, m.actor ? "yes" : "no", m.actor ? HackedState(m.actor) : -1);
        for (const Machine& m : g_m)  // the stations' cost-like properties (BS2's names are checked live)
            if (m.kind == kHhHealth && m.actor && ActorLive(m.actor))
                for (const char* f : {"Cost", "Price"})
                    for (auto& p : DescribeProperties(m.actor, f)) Log("hackhold:   %s %s", m.name.c_str(), p.c_str());
        return true;
    }
    int i = -1, t = -1;
    if (sscanf_s(a, "take %d %d", &i, &t) == 2) {  // test: !hackhold take <i> <0|1> (host)
        if (Host() && i >= 0 && i < static_cast<int>(g_m.size()) && (t == 0 || t == 1))
            Log("hackhold: CHEAT take %d for %s", i, TeamName(t)), Take(i, static_cast<uint8_t>(t), "A test");
        return true;
    }
    int hp = 0;
    if (sscanf_s(a, "botnear %d %d", &i, &hp) >= 1) {  // test (host): the nearest bot of the other team 450 uu from machine <i>, in its sight [its health hp]
        if (!Host() || i < 0 || i >= static_cast<int>(g_m.size()) || g_m[i].owner > 1 || !g_m[i].actor) return Log("hackhold: botnear: host, a held machine"), true;
        const Machine& m = g_m[i];
        const PlayerPos* pick = nullptr;
        const std::vector<PlayerPos> bots = LiveBots();
        for (const PlayerPos& b : bots)
            if (TeamOfPid(b.id) <= 1 && TeamOfPid(b.id) != m.owner && (!pick || Dist(b.at, m.at) < Dist(pick->at, m.at))) pick = &b;
        if (!pick) return Log("hackhold: botnear: no other-team bot alive"), true;
        bool moved = false;
        for (int k = 0; k < 16 && !moved; ++k) {
            const float r = k < 8 ? 450.f : 300.f, ang = (k % 8) * 0.785398f;
            const FVector to{m.at.X + cosf(ang) * r, m.at.Y + sinf(ang) * r, m.at.Z + 40.f};
            if (!MoveActorTo(pick->actor, to, false)) continue;
            moved = m.kind != kHhTurret || TurretSees(m.actor, pick->actor);
        }
        if (hp > 0 && moved) SetPawnHealth(pick->actor, static_cast<float>(hp), -1.f);
        Log("hackhold: CHEAT botnear %d (hp %d): bot %d (%s) -> %s, %.0f uu from %s", i, hp, pick->id, TeamName(TeamOfPid(pick->id)), moved ? "placed in sight" : "not placed",
            Dist(ActorLocation(pick->actor), m.at), m.name.c_str());
        return true;
    }
    if (sscanf_s(a, "hurt %d", &i) == 1) {  // test: !hackhold hurt <hp>: the local player's health (heal tests)
        if (void* me = LocalPawnNow()) Log("hackhold: CHEAT health -> %d", i), SetPawnHealth(me, static_cast<float>(i), -1.f), g_lastHealth = static_cast<float>(i);
        return true;
    }
    Log("hackhold: usage: !hackhold status | take <i> <0|1> | botnear <i> [hp] | hurt <hp>");
    return true;
}

// world.cpp: the local player's hack minigame ended `result` on `obj`. True = the mode takes it (not shared as a co-op
// hack): a Success on a machine is a claim to the host.
bool HackHoldLocalHack(void* obj, const char* result) {
    if (CurMode() != kHackHold) return false;
    const int idx = IndexOf(obj);
    if (idx < 0) return true;  // nothing else is shared while the mode runs
    if (strcmp(result, "Success") != 0) return true;
    if (CurState() != kMatch) return true;
    Log("hackhold: I hacked %s (%s): claim", g_m[idx].name.c_str(), KindName(g_m[idx].kind));
    if (Host()) {
        HostClaim(LocalPid(), idx);
    } else {
        HhClaim c;
        c.roundId = g_round;
        c.index = static_cast<uint8_t>(idx);
        uint8_t b[4];
        if (HackHoldWriteClaim(c, b, sizeof(b))) SendMsg(kMsgHackClaim, b, sizeof(b), kToHost, true);
    }
    return true;
}
}  // namespace mi

bool ModesHackHoldHack(void* obj, const char* result) { return mi::HackHoldLocalHack(obj, result); }
bool ModesHackHoldRunning() { return mi::CurMode() == mi::kHackHold; }
bool ModesHackHoldMachine(const void* actor) { return actor && ModesHackHoldRunning() && mi::HackHoldIsMachine(actor); }
}  // namespace coop
