// Match modes for BioShock 2: Team Deathmatch, Free-for-all, Horde (design from BioShock 1's pvpmodes.cpp, arena.cpp,
// pvpmatch.cpp and loadout.cpp; the code is new: BS2's engine access, damage path and AI differ).
//
// START (host only): "!match <map> <ffa|tdm|horde> [bots N|auto] [kills N] [time MIN] [hp N]" or F10 -> Match.
//   The host runs "open <map>" (a fresh copy of the map, no story save) and the mode begins when the host's pawn is on
//   that map's new level. Joined players follow through gamesync's travel sync (a save made on the match map).
// STORY SAFETY (BS1 bug: a story load came up in match mode): the mode is tied to the LevelKey of the level the start
//   opened. Any other level change (a story load, a travel) switches it off, on the host and on every client, and
//   nothing that could start a mode is written to coop.ini. A client applies the host's round only on the same map.
// ROUND (host decides, message 130 every second and on change): warmup (until every player is on the map, then
//   WarmupSeconds) -> countdown (everyone respawns: TDM at the team's base, FFA at a random point; hits blocked) ->
//   match (kill/time limits; Horde: waves) -> results (scoreboard) -> countdown of the next round, scores reset.
// ARENA (FFA/TDM): the host removes every non-bot AI (splicers, Big Daddies, Little Sisters, turrets, cameras,
//   security bots) every 2 s; every copy unlocks the doors. Every copy gives its own player the mode's loadout and
//   max health (Settings.hp, 250: ~6 rivets or 2 rivet headshots).
// DAMAGE (the user's rule: players and bots share one health pool and one damage table): combat.cpp asks
//   ModesDamage() for every hit on a player or a bot. The game's own damage code still runs on a 10000-HP buffer (so it
//   can never kill), the measured amount is the fallback for stimuli the table does not know. Deaths never go through
//   the game's death: the local player respawns at once at a random point far from its enemies (FFA/TDM), with
//   ProtectSeconds of spawn protection, or goes down until the wave is cleared (Horde).
// TEAMS (TDM): humans alternate Red/Blue by id, bots fill the smaller team. On the host, bots on the host's team are
//   befriended (EcologyFighter.bProtectingPlayer + bProtectPlayerForever: they fight hostile splicers, never the host)
//   and get the other team's bodies as forced enemies; bodies of the other team are not perceived as players, so the
//   hostile bots (their own team) leave them alone. Hits between teammates are dropped. Teammates' bodies and bots
//   carry bProtectingPlayer on every copy, so the crosshair does not turn red on them (checked: red on a plain body,
//   white with the flag).
// BOTS (FFA/TDM): host-run splicers (the map's own SpawnedHumanAggressor* / SpawnedMeleeThug* classes), ids 200+,
//   names "Bot Rosie"... on every copy (roster message 136), replicated to clients by rep.cpp. They respawn
//   RespawnDelay after a death at a random point and are ordered to attack the nearest enemy every few seconds.
// HORDE: horde.cpp (waves, enemy curve, Big Daddy health, ADAM, shop).
#include "gamesync.h"
#include "modes.h"
#include "modewire.h"
#include "modes_int.h"

#include <windows.h>
#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "combat.h"
#include "config.h"
#include "log.h"
#include "menu.h"
#include "nametags.h"
#include "net.h"
#include "puppets.h"
#include "wire_policy.h"
#include "scripthook.h"
#include "rep.h"
#include "wire_str.h"

namespace coop {
namespace mi {
Settings g_set;
}
using namespace mi;
namespace {
constexpr uint8_t kMsgRound = 130, kMsgTable = 131, kMsgDeath = 132, kMsgFeed = 133, kMsgRevive = 135, kMsgBotPath = 136;
constexpr uint8_t kWire = 2;
const char* const kModeName[kModes] = {"off", "ffa", "tdm", "horde", "hackhold", "escort", "tug", "juggernaut", "infection"};
const char* const kModeTitle[kModes] = {"Off", "Free-for-all", "Team Deathmatch", "Horde", "Hack and Hold",
                                        "Little Sister Escort", "Tug of War", "Big Daddy Juggernaut", "Infection"};
const char* const kStateName[kStates] = {"idle", "warmup", "countdown", "match", "results"};
const char* const kTeamName[2] = {"Red", "Blue"};
constexpr uint32_t kTeamColour[2] = {IM_COL32(255, 90, 80, 255), IM_COL32(90, 160, 255, 255)};
constexpr uint8_t kNoTeam = 0xFF;

#pragma pack(push, 1)
struct RoundMsg {
    uint8_t ver, mode, state, flags;
    uint16_t roundId, killLimit;
    uint32_t remainingMs;
    int16_t teamScore[2];
    uint8_t wave, winnerTeam;
    int16_t winnerId;
    uint16_t hp, enemiesLeft;
    uint32_t intermissionMs;
    char map[40];
    FVector base[2];
};
struct TableEntry {
    int16_t id;
    uint8_t team, flags;  // flags: 1 present, 2 down
    int16_t kills, deaths;
    char name[20];
};
struct TableMsg {
    uint8_t ver, n;
    TableEntry e[32];  // 16 players + 8 bots + players who left (2 + 32 x 28 bytes < 1000)
};
struct DeathMsg {
    int16_t victim, killer;
    uint8_t head;
};
struct BotPathMsg {
    int16_t id;
    uint8_t team, alive;
    char name[20];
    char path[120];
};
#pragma pack(pop)

struct Part {
    int id = 0;
    uint8_t team = kNoTeam;
    bool present = false, down = false;
    int kills = 0, deaths = 0;
    std::string name;
};

// ---- round state -----------------------------------------------------------------------------------------
RoundMsg g_round{};          // host: authoritative; client: last received
DWORD g_roundRecvMs = 0;     // client
std::string g_matchLevel;    // LevelKey the mode belongs to (host and client)
DWORD g_stateEnd = 0;        // host: when the current state ends (0 = no timer)
DWORD g_warmupReadyMs = 0;   // host: every player on the map since
DWORD g_warmupSince = 0;     // host: warmup began
std::map<int, Part> g_parts;  // host: authoritative; client: from the table
uint16_t g_nextRound = 1;
struct Pending {
    bool on = false;
    std::string map, fromLevel;
    int mode = kOff;
    DWORD since = 0, seenMs = 0;
} g_pending;
std::mutex g_hudMu;
std::string g_localBanner;  // BannerLocal (new modes)
DWORD g_localBannerUntil = 0;

// ---- local player state ------------------------------------------------------------------------------------
DWORD g_protectUntil = 0;
bool g_down = false;
void* g_loadoutPawn = nullptr;
uint16_t g_loadoutRound = 0;
uint8_t g_seenState = kIdle;
uint16_t g_seenRound = 0;
bool g_nativeDead = false;
std::string g_preppedLevel;
std::string g_lastKilledBy;
DWORD g_lastKilledMs = 0;

// ---- bots (host) -------------------------------------------------------------------------------------------
struct Bot {
    int id = 0;
    std::string name;
    uint8_t team = kNoTeam;
    void* actor = nullptr;
    std::string path;
    DWORD respawnAt = 0, lastOrder = 0, farSince = 0, spawnedAt = 0;
    FVector spawnedAt3{};
    std::vector<void*> corpses;
    std::set<void*> forced;  // bodies already given as forced enemies
};
std::vector<Bot> g_bots;
const char* const kBotNames[] = {"Bot Rosie", "Bot Slugger", "Bot Houdini", "Bot Nitro",
                                 "Bot Spider", "Bot Leadhead", "Bot Thuggish", "Bot Baby Jane"};
// client: bot roster from the host (id -> name, team, host path)
struct BotInfo {
    std::string name, path;
    uint8_t team = kNoTeam;
    bool alive = false;
};
std::map<int, BotInfo> g_botInfo;
std::map<void*, std::pair<int, DWORD>> g_lastHit;  // host: enemy -> last participant that hit it
struct MachineHit {
    int team = -1;
    DWORD at = 0;
    std::string name;
};
std::map<void*, MachineHit> g_machineHit;  // host, Hack and Hold: bot -> the last held machine that hit it

bool IEq(const std::string& a, const std::string& b) { return _stricmp(a.c_str(), b.c_str()) == 0; }
// LevelKey() + the local pawn's name: "open Ghetto" from Ghetto reused the same ULevel address (11:08, the Horde start
// never saw an arrival), and a story load could do the same. Each load makes a new pawn (ShockPlayer0 -> ShockPlayer2).
std::string ModeLevelKey() {
    const std::string k = LevelKey();
    if (k.empty()) return k;
    LocalPlayer me = ReadLocalPlayer();
    return k + "/" + (me.pawn ? ObjectName(me.pawn) : std::string());
}
float Dist(const FVector& a, const FVector& b) {
    const float dx = a.X - b.X, dy = a.Y - b.Y, dz = a.Z - b.Z;
    return sqrtf(dx * dx + dy * dy + dz * dz);
}
float Dist2D(const FVector& a, const FVector& b) {
    const float dx = a.X - b.X, dy = a.Y - b.Y;
    return sqrtf(dx * dx + dy * dy);
}
uint32_t Rand() {
    static uint32_t s = GetTickCount() ^ (GetCurrentProcessId() << 16);
    s ^= s << 13;
    s ^= s >> 17;
    s ^= s << 5;
    return s;
}

bool ActiveHere() {
    if (g_round.mode == kOff || g_round.state == kIdle) return false;
    if (Host()) return !g_matchLevel.empty() && ModeLevelKey() == g_matchLevel;
    if (GetTickCount() - g_roundRecvMs > 6000) return false;
    return IEq(CurrentMapName(), g_round.map);
}

int BaseMode() { return ModeBase(g_round.mode); }
int TeamOf(int id) {
    auto it = g_parts.find(id);
    if (it != g_parts.end()) return it->second.team;
    if (id >= 200) {
        auto b = g_botInfo.find(id);
        if (b != g_botInfo.end()) return b->second.team;
    }
    return kNoTeam;
}
int LocalId() { return IsNetActive() ? LocalPlayerId() : 0; }

// ---- spawn nodes -------------------------------------------------------------------------------------------
struct RawArr {
    void** data;
    int num, max;
};
bool ReadArr(const void* o, int off, RawArr& out) {
    __try {
        memcpy(&out, static_cast<const uint8_t*>(o) + off, sizeof(out));
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
bool ReadPtr(void** at, void*& out) {
    __try {
        out = *at;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
std::vector<FVector> g_nodes;
std::vector<std::vector<int>> g_nodeLinks;  // g_nodes indices (escort walks)
std::string g_nodesLevel;
void BuildNodes() {
    g_nodes.clear();
    LocalPlayer me = ReadLocalPlayer();
    if (!me.pawn) return;
    std::vector<void*> navs;
    if (void* li = GetObjectProp(me.pawn, "Level"))
        for (void* n = GetObjectProp(li, "NavigationPointList"); n && navs.size() < 60000; n = GetObjectProp(n, "nextNavigationPoint"))
            navs.push_back(n);
    if (navs.size() < 20) {  // the list was empty on Ghetto opened from the menu: scan the level's objects
        navs.clear();
        const std::string pre = CurrentMapName() + ".";
        for (void* a : FindObjectsOfClass("NavigationPoint", "", 60000))
            if (ObjectPath(a).compare(0, pre.size(), pre) == 0) navs.push_back(a);
    }
    std::map<void*, int> idx;
    std::vector<void*> keep;
    for (void* a : navs) {
        const std::string c = ClassName(a);
        if (c != "PathNode" && c != "PlayerPathNode") continue;
        idx[a] = static_cast<int>(keep.size());
        keep.push_back(a);
    }
    // Components over the reach specs (both directions); the largest one is the playable area.
    std::vector<std::vector<int>> adj(keep.size());
    int offList = -1;
    for (size_t i = 0; i < keep.size(); ++i) {
        if (offList < 0) offList = FindPropertyOffset(keep[i], "PathList");
        RawArr a{};
        if (offList < 0 || !ReadArr(keep[i], offList, a) || !a.data || a.num <= 0 || a.num > 256) continue;
        for (int k = 0; k < a.num; ++k) {
            void* spec = nullptr;
            if (!ReadPtr(a.data + k, spec) || !spec) continue;
            void* end = GetObjectProp(spec, "End");
            auto it = end ? idx.find(end) : idx.end();
            if (it == idx.end()) continue;
            adj[i].push_back(it->second);
            adj[it->second].push_back(static_cast<int>(i));
        }
    }
    std::vector<int> comp(keep.size(), -1);
    int best = -1, bestSize = 0, nc = 0;
    for (size_t s = 0; s < keep.size(); ++s) {
        if (comp[s] >= 0 || adj[s].empty()) continue;
        std::vector<int> st{static_cast<int>(s)};
        comp[s] = nc;
        int size = 0;
        while (!st.empty()) {
            const int v = st.back();
            st.pop_back();
            ++size;
            for (int w : adj[v])
                if (comp[w] < 0) comp[w] = nc, st.push_back(w);
        }
        if (size > bestSize) bestSize = size, best = nc;
        ++nc;
    }
    g_nodeLinks.clear();
    std::vector<int> at(keep.size(), -1);
    for (size_t i = 0; i < keep.size(); ++i)
        if (comp[i] == best && adj[i].size() >= 2) at[i] = static_cast<int>(g_nodes.size()), g_nodes.push_back(ActorLocation(keep[i]));
    g_nodeLinks.resize(g_nodes.size());
    for (size_t i = 0; i < keep.size(); ++i)
        if (at[i] >= 0)
            for (int w : adj[i])
                if (at[w] >= 0 && std::find(g_nodeLinks[at[i]].begin(), g_nodeLinks[at[i]].end(), at[w]) == g_nodeLinks[at[i]].end())
                    g_nodeLinks[at[i]].push_back(at[w]);
    Log("modes: %u spawn nodes on %s (largest of %d path networks, %u path nodes)", static_cast<unsigned>(g_nodes.size()),
        CurrentMapName().c_str(), nc, static_cast<unsigned>(keep.size()));
}

// ---- helpers ------------------------------------------------------------------------------------------------
int g_offMaxHealth = -2;
float MaxHealthOf(void* p) {
    if (g_offMaxHealth == -2) g_offMaxHealth = CheckedPropOffset(p, "MaxHealth", "FloatProperty", 4);
    return g_offMaxHealth >= 0 ? *reinterpret_cast<float*>(static_cast<uint8_t*>(p) + g_offMaxHealth) : 0.f;
}

void SendRound(bool reliable) {
    if (!IsNetActive()) return;
    SendMsg(kMsgRound, &g_round, sizeof(g_round), kToAll, reliable);
}
void SendTable() {
    if (!IsNetActive()) return;
    TableMsg t{};
    t.ver = kWire;
    for (auto& kv : g_parts) {
        if (t.n >= 32) break;
        TableEntry& e = t.e[t.n++];
        e.id = static_cast<int16_t>(kv.first);
        e.team = kv.second.team;
        e.flags = (kv.second.present ? 1 : 0) | (kv.second.down ? 2 : 0);
        e.kills = static_cast<int16_t>(kv.second.kills);
        e.deaths = static_cast<int16_t>(kv.second.deaths);
        wire::Put(e.name, kv.second.name);  // over 19 bytes: empty (the guests use the player's own name), never cut
    }
    SendMsg(kMsgTable, &t, 2 + sizeof(TableEntry) * t.n, kToAll, true);
}
void SendBotPaths() {
    if (!IsNetActive()) return;
    for (auto& b : g_bots) {
        BotPathMsg m{};
        m.id = static_cast<int16_t>(b.id);
        m.team = b.team;
        m.alive = b.actor && ActorLive(b.actor) ? 1 : 0;
        wire::Put(m.name, b.name);
        if (!wire::Put(m.path, b.path)) {  // bound wire strings: never a cut bot path
            LogWireSkip("modes bot path", b.path);
            continue;
        }
        SendMsg(kMsgBotPath, &m, sizeof(m), kToAll, true);
    }
}

void SetState(uint8_t s, uint32_t ms) {
    g_round.state = s;
    g_stateEnd = ms ? GetTickCount() + ms : 0;
    Log("modes: %s round %u -> %s%s", kModeName[g_round.mode], g_round.roundId, kStateName[s],
        ms ? (" (" + std::to_string(ms / 1000) + " s)").c_str() : "");
    SendRound(true);
}

// ---- participants / teams (host) ------------------------------------------------------------------------------
void AssignTeams() {
    std::vector<int> humans;
    for (auto& kv : g_parts)
        if (kv.first < 200 && kv.second.present) humans.push_back(kv.first);
    std::sort(humans.begin(), humans.end());
    int n[2] = {0, 0};
    for (size_t i = 0; i < humans.size(); ++i) {
        uint8_t t = BaseMode() == kTdm ? static_cast<uint8_t>(i % 2) : BaseMode() == kHorde ? 0 : kNoTeam;
        g_parts[humans[i]].team = t;
        if (t < 2) ++n[t];
    }
    for (auto& b : g_bots) {
        if (BaseMode() == kTdm) {
            b.team = n[0] <= n[1] ? 0 : 1;
            ++n[b.team];
        } else {
            b.team = kNoTeam;
        }
        g_parts[b.id].team = b.team;
    }
}

void UpdatePresence() {
    const std::string map = CurrentMapName();
    for (auto& kv : g_parts)
        if (kv.first < 200) kv.second.present = false;
    Part& me = g_parts[0];
    me.id = 0;
    me.present = true;
    me.name = GetNetStatus().name.empty() ? "Host" : GetNetStatus().name;  // the name the guests see (<= 23 bytes)
    for (const PlayerState& r : RemotePlayers()) {
        if (!IEq(r.map, map)) continue;
        Part& p = g_parts[r.id];
        if (!p.present && p.team == kNoTeam && BaseMode() != kFfa) {
            p.id = r.id;
            p.present = true;
            p.name = r.name;
            AssignTeams();
        }
        p.id = r.id;
        p.present = true;
        p.name = r.name.empty() ? "Player " + std::to_string(r.id) : r.name;
    }
}

// ---- level preparation ---------------------------------------------------------------------------------------
bool IsBotActor(const void* a) {
    for (auto& b : g_bots) {
        if (b.actor == a) return true;
        for (void* c : b.corpses)
            if (c == a) return true;
    }
    return false;
}
bool IsBodyActor(const void* a) {
    return PuppetOwnerOf(a) >= 0;
}
void SweepLevel() {  // host: only bots / Horde enemies stay
    int n = 0;
    std::string names;
    for (void* e : FindObjectsOfClass("BaseShockAI", "", 4000)) {
        if (!ActorLive(e) || !IsA(e, "Pawn") || IsBodyActor(e) || IsBotActor(e) || HordeIsEnemy(e) || NewModesKeeps(e)) continue;
        const std::string p = ObjectPath(e);
        if (p.compare(0, CurrentMapName().size() + 1, CurrentMapName() + ".") != 0) continue;
        if (ClassName(e).find("Scout") != std::string::npos) continue;  // ShockAIScout comes back each time (11:28: every 2 s)
        if (!RemoveLevelAi(e)) continue;  // already waiting
        if (n < 3) names += " " + ObjectName(e);
        ++n;
    }
    if (n) Log("modes: %d level AI to remove (only bots / Horde enemies play; once each is quiet):%s", n, names.c_str());
}
void UnlockDoors() {
    int n = 0;
    for (void* d : FindObjectsOfClass("ShockDoor", "", 2000)) {
        if (!ActorLive(d) || GetBoolProp(d, "bLocked") != 1) continue;
        const int size = FunctionParmsSize(d, L"Unlock");
        uint8_t parms[32] = {};
        if (size >= 0 && size <= 32 && CallFunction(d, L"Unlock", parms, static_cast<size_t>(size))) ++n;
    }
    Log("modes: %d locked door(s) unlocked", n);
}

// ---- spawn choice ---------------------------------------------------------------------------------------------
std::vector<FVector> EnemyPositions() {
    std::vector<FVector> out;
    const int me = LocalId();
    const int myTeam = TeamOf(me);
    const std::string map = CurrentMapName();
    for (const PlayerState& r : RemotePlayers()) {
        if (!IEq(r.map, map) || (r.flags & kPlayerDead)) continue;
        if (BaseMode() == kTdm && myTeam != kNoTeam && TeamOf(r.id) == myTeam) continue;
        out.push_back(r.location);
    }
    if (Host()) {
        for (auto& b : g_bots)
            if (b.actor && ActorLive(b.actor) && !(BaseMode() == kTdm && b.team == myTeam)) out.push_back(ActorLocation(b.actor));
    } else {
        for (auto& kv : g_botInfo) {
            if (!kv.second.alive || (BaseMode() == kTdm && kv.second.team == myTeam)) continue;
            if (void* a = RepFindByHostPath(kv.second.path)) out.push_back(ActorLocation(a));
        }
    }
    return out;
}
// A spawn point far from `enemies` (random among the best quarter), at least 250 uu from anyone.
// Spots where a bot died within 3 s of its spawn with nobody hitting it (Atlantic Express 12:46: nodes at Z -3598 in
// the flooded part kill at once): no spawn near them on this level, and the death does not count.
std::vector<FVector> g_badSpots;
std::string g_badSpotsLevel;
bool BadSpot(const FVector& p) {
    if (g_badSpotsLevel != ModeLevelKey()) g_badSpotsLevel = ModeLevelKey(), g_badSpots.clear();
    // The deadly part is a whole floor (Atlantic Express: one Z, nodes 3000 uu apart): same height within 150 uu and
    // 4000 uu around.
    for (const FVector& b : g_badSpots)
        if (fabsf(p.Z - b.Z) < 150.f && Dist2D(p, b) < 4000.f) return true;
    return false;
}
// A team base on a deadly floor (Atlantic Express 12:57: the Red base was on the flooded floor, every Red bot died at
// its spawn and the host stood stuck there): the base moves to the nearest safe node, the guests get it with the
// round, and a player standing there is respawned.
void SendRound(bool reliable);
void RespawnLocal(bool teamBase);
void MoveBasesOffBadSpots() {
    const auto& nodes = SpawnNodes();
    bool moved = false;
    for (int t = 0; t < 2; ++t) {
        if (!BadSpot(g_round.base[t])) continue;
        float best = 1e30f;
        FVector nb = g_round.base[t];
        for (const FVector& v : nodes)
            if (!BadSpot(v) && Dist(v, g_round.base[t]) < best) best = Dist(v, g_round.base[t]), nb = v;
        if (best >= 1e30f) continue;
        Log("modes: %s base (%.0f, %.0f, %.0f) is on a deadly floor: moved to (%.0f, %.0f, %.0f)", t ? "Blue" : "Red", g_round.base[t].X,
            g_round.base[t].Y, g_round.base[t].Z, nb.X, nb.Y, nb.Z);
        g_round.base[t] = nb;
        moved = true;
    }
    if (moved) SendRound(true);
    LocalPlayer me = ReadLocalPlayer();
    if (me.pawn && BadSpot(me.location)) {
        Log("modes: standing on a deadly floor at (%.0f, %.0f, %.0f): respawned", me.location.X, me.location.Y, me.location.Z);
        RespawnLocal(false);
    }
}
bool PickSpawn(const std::vector<FVector>& enemies, const std::vector<FVector>& others, FVector& out) {
    const auto& nodes = SpawnNodes();
    if (nodes.empty()) return false;
    std::vector<std::pair<float, size_t>> scored;
    for (size_t i = 0; i < nodes.size(); ++i) {
        if (BadSpot(nodes[i])) continue;
        float d = 6000.f;
        for (const FVector& e : enemies) d = (std::min)(d, Dist(nodes[i], e));
        bool crowded = false;
        for (const FVector& o : others) crowded |= Dist(nodes[i], o) < 250.f;
        if (crowded) continue;
        scored.push_back({d + static_cast<float>(Rand() % 600), i});
    }
    if (scored.empty()) return false;
    std::sort(scored.begin(), scored.end(), [](auto& a, auto& b) { return a.first > b.first; });
    const size_t pool = (std::max)(static_cast<size_t>(8), scored.size() / 4);
    out = nodes[scored[Rand() % (std::min)(pool, scored.size())].second];
    return true;
}
// The level's own start (Ghetto's intro train) can put the player back where it began when a spawn comes right after
// the load (10:52, the guest arrived as the countdown began): the spawn is checked 2.5 s later and redone (3 tries).
FVector g_spawnTarget{};
DWORD g_spawnCheckAt = 0;
int g_spawnTries = 0;
DWORD g_spawnRetryAt = 0;  // a spawn with no point found yet: again then
int g_spawnRetries = 0;
bool g_spawnRetryTeam = false;
void MoveLocalTo(const FVector& at, const char* why) {
    LocalPlayer me = ReadLocalPlayer();
    if (!me.pawn) return;
    const FVector to{at.X, at.Y, at.Z + 60.f};
    const bool ok = MoveActorTo(me.pawn, to, false) || MoveActorTo(me.pawn, to, true);
    if (strcmp(why, "spawn check") != 0) g_spawnTries = 0;
    g_spawnTarget = to;
    g_spawnCheckAt = GetTickCount() + 2500;
    if (me.controller) SetActorRotation(me.controller, FRotator{0, static_cast<int32_t>(Rand() & 0xFFFF), 0});
    Log("modes: %s at (%.0f, %.0f, %.0f) -> %d", why, at.X, at.Y, at.Z, ok);
}
void RespawnLocal(bool teamBase) {
    LocalPlayer me = ReadLocalPlayer();
    if (!me.pawn) return;
    FVector at{};
    bool ok = false;
    const int team = TeamOf(LocalId());
    if (teamBase && BaseMode() == kTdm && team < 2) {
        const FVector base = g_round.base[team];
        ok = PointAround(base, 0.f, 900.f, at) && !BadSpot(at);
    }
    if (!ok) {
        std::vector<FVector> others;
        for (const PlayerState& r : RemotePlayers()) others.push_back(r.location);
        ok = PickSpawn(EnemyPositions(), others, at);
    }
    if (ok) {
        MoveLocalTo(at, teamBase ? "round spawn" : "respawn");
        g_spawnRetries = 0;
        g_spawnRetryAt = 0;
    } else if (g_spawnRetries < 20) {
        // No spawn point yet (round 23: a guest that reopened the map entered the countdown 40 ms after its pawn came,
        // with "0 path nodes" indexed, and stayed at the level start all match): tried again each second; the node list
        // is rebuilt after 5 s.
        if (!g_spawnRetries) Log("modes: no spawn point yet (%zu nodes): trying again each second", SpawnNodes().size());
        ++g_spawnRetries;
        g_spawnRetryAt = GetTickCount() + 1000;
        g_spawnRetryTeam = teamBase;
    } else {
        g_spawnRetryAt = 0;
        Log("modes: no spawn point after %d tries: the player stays where it is", g_spawnRetries);
    }
    g_reequipAt = GetTickCount() + 1000;
    SetPawnHealth(me.pawn, MapHealth(), MapHealth());
    float eve = 200.f;
    CallFunction(me.pawn, L"AddBioAmmo", &eve, sizeof(eve));
    TopUpAmmo();
    g_protectUntil = GetTickCount() + static_cast<DWORD>(g_set.protectMs);
}

// ---- deaths ----------------------------------------------------------------------------------------------------
void Credit(int victim, int killer, bool head) {  // host
    if (!ActiveHere()) return;
    Part& v = g_parts[victim];
    ++v.deaths;
    std::string line;
    if (killer >= 0 && killer != victim && g_parts.count(killer)) {
        Part& k = g_parts[killer];
        if (g_round.state == kMatch) {
            if (NewModesCountsKills()) ++k.kills;
            if (g_round.mode == kTdm && k.team < 2 && k.team != v.team) ++g_round.teamScore[k.team];
        }
        line = NameOf(killer) + (head ? "  [headshot]  " : "  killed  ") + NameOf(victim);
    } else {
        line = NameOf(victim) + " died";
    }
    if (BaseMode() == kHorde && victim < 200) v.down = true;
    if (g_round.state == kMatch) NewModesOnDeath(victim, killer);
    FeedAll(line);
    SendTable();
    SendRound(true);
}
// Host: a bot killed by a held machine (Hack and Hold): the holding team's kill in the feed. Team scores in this mode
// come from holding (HackHoldPoints), as player kills there add none either.
void CreditMachine(int victim, int team, const std::string& machine) {
    if (!ActiveHere()) return;
    ++g_parts[victim].deaths;
    const char* tn = team == 0 ? "Red" : "Blue";
    Log("modes: %s's %s killed %s (the holding team's kill)", tn, machine.c_str(), NameOf(victim).c_str());
    FeedAll(std::string(tn) + "'s turret  killed  " + NameOf(victim));
    if (g_round.state == kMatch) NewModesOnDeath(victim, kModeAi);
    SendTable();
    SendRound(true);
}
void OnDeathMsg(uint8_t from, const uint8_t* d, size_t n) {
    if (!Host() || n < sizeof(DeathMsg)) return;
    DeathMsg m;
    memcpy(&m, d, sizeof(m));
    if (m.victim != from) return;
    // A player kill counts when the host passed a hit from that killer on this victim recently (net.cpp checks PvP
    // hits in the relay), once per hit (spent here); else it is a plain death. Bots, AI and the world are the host's own.
    if (m.killer >= 0 && m.killer < 200 && m.killer != m.victim &&
        !NetTakePvpHit(
static_cast<uint8_t>(m.killer), static_cast<uint8_t>(m.victim), wire::kKillCreditMs)) {
        Log("modes: player %d reported a kill by player %d without a recent hit: counted as a death", m.victim, m.killer);
        m.killer = static_cast<int16_t>(kModeWorld);
        m.head = 0;
    }
    Credit(m.victim, m.killer, m.head != 0);
}
void LocalDeath(int killer, bool head) {
    const int me = LocalId();
    g_lastKilledBy = killer >= 0 && killer != me ? NameOf(killer) : "";
    g_lastKilledMs = GetTickCount();
    Log("modes: I died (killer %d %s%s)", killer, g_lastKilledBy.c_str(), head ? ", headshot" : "");
    if (Host()) {
        Credit(me, killer, head);
    } else {
        DeathMsg m{static_cast<int16_t>(me), static_cast<int16_t>(killer), static_cast<uint8_t>(head ? 1 : 0)};
        SendMsg(kMsgDeath, &m, sizeof(m), kToHost, true);
    }
    if (BaseMode() == kHorde) {
        g_down = true;
        LocalPlayer p = ReadLocalPlayer();
        if (p.pawn) SetPawnHealth(p.pawn, MapHealth(), MapHealth());
        HordeOnLocalDown();
        PostFeed("You are down: back when the wave is cleared");
        return;
    }
    RespawnLocal(false);
}

// ---- bots (host) -------------------------------------------------------------------------------------------------
void* BotClass() {
    std::vector<void*> ranged, melee;
    for (void* c : LoadedClasses("SpawnedHumanAggressor")) {
        const std::string n = ObjectName(c);
        if (n.find('_') == std::string::npos) ranged.push_back(c);
    }
    for (void* c : LoadedClasses("SpawnedMeleeThug")) {
        const std::string n = ObjectName(c);
        // Only the plain thug: the SpawnedMeleeThug<Weapon/Flashlight/HandCart> classes are not pawns (0 health, no
        // controller: 10:52, 12:05).
        if (n == "SpawnedMeleeThug") melee.push_back(c);
    }
    if (!ranged.empty() && (melee.empty() || Rand() % 100 < 75)) return ranged[Rand() % ranged.size()];
    if (!melee.empty()) return melee[Rand() % melee.size()];
    return nullptr;
}
int DesiredBots() {
    if (BaseMode() != kFfa && BaseMode() != kTdm) return 0;
    if (NewModesWantBots(1) == 0) return 0;  // juggernaut / infection: bots do not follow the role rules
    int humans = 0;
    for (auto& kv : g_parts)
        if (kv.first < 200 && kv.second.present) ++humans;
    const int n = g_set.bots >= 0 ? g_set.bots : (std::max)(0, g_set.botFill - humans);
    // Players + bots within the mode's limit (16 players leave no room for bots).
    return BotsAllowed((std::min)(n, 8), humans, PlayerLimitFor(BaseMode() == kFfa ? SessionKind::Ffa : SessionKind::Tdm, g_set.limits));
}
void SetupBotTeamFlags(Bot& b) {
    if (!b.actor) return;
    const bool friendly = BaseMode() == kTdm && b.team == TeamOf(0);
    SetBoolProp(b.actor, "bProtectingPlayer", friendly);
    SetBoolProp(b.actor, "bProtectPlayerForever", friendly);
}
void SpawnBot(Bot& b) {
    void* cls = BotClass();
    if (!cls) {
        Log("modes: bots: no splicer class loaded on %s", CurrentMapName().c_str());
        b.respawnAt = GetTickCount() + 10000;
        return;
    }
    FVector at{};
    std::vector<FVector> enemies, others;
    for (const PlayerPos& p : LivePlayers()) {
        others.push_back(p.at);
        if (!(BaseMode() == kTdm && TeamOf(p.id) == b.team)) enemies.push_back(p.at);
    }
    for (auto& o : g_bots)
        if (o.actor && ActorLive(o.actor)) {
            others.push_back(ActorLocation(o.actor));
            if (BaseMode() == kTdm && o.team != b.team) enemies.push_back(ActorLocation(o.actor));
        }
    bool ok = false;
    if (g_round.state == kCountdown && BaseMode() == kTdm && b.team < 2) ok = PointAround(g_round.base[b.team], 0.f, 900.f, at) && !BadSpot(at);
    if (!ok) ok = PickSpawn(enemies, others, at);
    if (!ok) {
        b.respawnAt = GetTickCount() + 5000;
        return;
    }
    at.Z += 60.f;
    void* a = SpawnAiAt(cls, at, static_cast<int>(Rand() & 0xFFFF));
    if (!a) {
        b.respawnAt = GetTickCount() + 5000;
        Log("modes: bots: spawn of %s for %s failed", ObjectName(cls).c_str(), b.name.c_str());
        return;
    }
    b.actor = a;
    b.path = ObjectPath(a);
    b.forced.clear();
    b.lastOrder = 0;
    SetPawnHealth(a, static_cast<float>(g_set.hp), static_cast<float>(g_set.hp));
    SetBoolProp(a, "bDoNotTakeAnyDamage", false);
    if (PawnHealth(a) <= 0.f) {  // a class that does not live when spawned this way: not a death, try again
        Log("modes: bots: %s spawned dead as %s: removed, retry", b.name.c_str(), ObjectName(cls).c_str());
        RemoveActor(a);
        b.actor = nullptr;
        b.respawnAt = GetTickCount() + 1000;
        return;
    }
    SetupBotTeamFlags(b);
    b.spawnedAt = GetTickCount();
    b.spawnedAt3 = FVector{at.X, at.Y, at.Z - 60.f};
    Log("modes: bots: %s (%s, team %s) spawned as %s at (%.0f, %.0f, %.0f), hp %.0f", b.name.c_str(), ObjectName(cls).c_str(),
        b.team < 2 ? kTeamName[b.team] : "-", b.path.c_str(), at.X, at.Y, at.Z, PawnHealth(a));
    SendBotPaths();
}
void RemoveBots() {
    for (auto& b : g_bots) {
        if (b.actor && ActorLive(b.actor)) RemoveActor(b.actor);
        for (void* c : b.corpses)
            if (ActorLive(c)) RemoveActor(c);
        g_parts.erase(b.id);
    }
    if (!g_bots.empty()) Log("modes: bots: %u removed", static_cast<unsigned>(g_bots.size()));
    g_bots.clear();
    SendBotPaths();
}
void SyncBotCount() {
    const int want = DesiredBots();
    bool changed = false;
    while (static_cast<int>(g_bots.size()) > want) {
        Bot& b = g_bots.back();
        if (b.actor && ActorLive(b.actor)) RemoveActor(b.actor);
        g_parts.erase(b.id);
        Log("modes: bots: %s leaves", b.name.c_str());
        g_bots.pop_back();
        changed = true;
    }
    while (static_cast<int>(g_bots.size()) < want) {
        Bot b;
        b.id = 200 + static_cast<int>(g_bots.size());
        b.name = kBotNames[g_bots.size() % 8];
        b.respawnAt = GetTickCount();
        g_bots.push_back(b);
        Part& p = g_parts[b.id];
        p.id = b.id;
        p.present = true;
        p.name = b.name;
        Log("modes: bots: %s joins", b.name.c_str());
        changed = true;
    }
    if (changed) {
        AssignTeams();
        SendTable();
    }
}
// Targets for a bot: living enemies (players and other-team bots), nearest first.
void* NearestTarget(Bot& b, float* dist) {
    const FVector me = ActorLocation(b.actor);
    void* best = nullptr;
    float bd = 1e30f;
    for (const PlayerPos& p : LivePlayers()) {
        if (BaseMode() == kTdm && TeamOf(p.id) == b.team) continue;
        const float d = Dist(me, p.at);
        if (d < bd) bd = d, best = p.actor;
    }
    for (auto& o : g_bots)
        if (&o != &b && (BaseMode() == kFfa || o.team != b.team) && o.actor && ActorLive(o.actor) && PawnHealth(o.actor) > 0.f) {
                const float d = Dist(me, ActorLocation(o.actor));
                if (d < bd) bd = d, best = o.actor;
            }
    if (dist) *dist = bd;
    return best;
}
void BotsTick() {
    static DWORD last = 0;
    const DWORD now = GetTickCount();
    if (now - last < 250) return;
    last = now;
    SyncBotCount();
    for (auto& b : g_bots) {
        if (b.actor && (!ActorLive(b.actor) || PawnHealth(b.actor) <= 0.f)) {  // died
            int killer = kModeAi;
            auto it = g_lastHit.find(b.actor);
            if (it != g_lastHit.end() && now - it->second.second < 10000) killer = it->second.first;
            // A held turret's kill (Hack and Hold): the holding team's, never a spawn death (12-31: a Red turret's kills
            // of Blue bots read as "died with no hit" and their spawns were dropped).
            auto mh = g_machineHit.find(b.actor);
            const bool byMachine = killer == kModeAi && mh != g_machineHit.end() && now - mh->second.at < 10000;
            const bool spawnDeath = !byMachine && it == g_lastHit.end() && now - b.spawnedAt < 3000;
            if (byMachine) {
                CreditMachine(b.id, mh->second.team, mh->second.name);
            } else if (spawnDeath) {
                BadSpot(b.spawnedAt3);
                g_badSpots.push_back(b.spawnedAt3);
                Log("modes: bots: %s died %u ms after its spawn at (%.0f, %.0f, %.0f) with no hit: no spawns there now", b.name.c_str(),
                    static_cast<unsigned>(now - b.spawnedAt), b.spawnedAt3.X, b.spawnedAt3.Y, b.spawnedAt3.Z);
                MoveBasesOffBadSpots();
            } else {
                Credit(b.id, killer, false);
            }
            if (ActorLive(b.actor)) b.corpses.push_back(b.actor);
            g_lastHit.erase(b.actor);
            g_machineHit.erase(b.actor);
            b.actor = nullptr;
            b.respawnAt = spawnDeath ? now + 500 : now + static_cast<DWORD>(g_set.respawnMs);
            SendBotPaths();
            continue;
        }
        if (!b.actor) {
            if (now >= b.respawnAt && g_round.state != kResults) SpawnBot(b);
            continue;
        }
        if (now - b.lastOrder > 4000) {
            b.lastOrder = now;
            SetupBotTeamFlags(b);
            // Friendly bots (host's team) get the other team's bodies as forced enemies (they are not hostile on their own).
            if (BaseMode() == kTdm && b.team == TeamOf(0))
                for (const PlayerPos& p : LivePlayers())
                    if (p.id != 0 && TeamOf(p.id) != b.team && p.actor && !b.forced.count(p.actor)) {
                        void* t = p.actor;
                        CallFunction(b.actor, L"AddForcedEnemy", &t, sizeof(t));
                        b.forced.insert(t);
                    }
            // FFA: every other bot is an enemy too (spawned splicers share a faction and leave each other alone).
            if (BaseMode() == kFfa)
                for (auto& o : g_bots)
                    if (&o != &b && o.actor && ActorLive(o.actor) && !b.forced.count(o.actor)) {
                        void* t = o.actor;
                        CallFunction(b.actor, L"AddForcedEnemy", &t, sizeof(t));
                        b.forced.insert(t);
                    }
            float d = 0.f;
            void* tgt = NearestTarget(b, &d);
            // No fight for 30 s (every enemy 3500+ uu away: Ghetto's bases are 8400 apart and the AI does not cross the
            // map to a target it never saw): moved to 1500-2500 uu from the nearest one.
            if (tgt && d > 3500.f) {
                if (!b.farSince) b.farSince = now;
                if (now - b.farSince > 30000) {
                    b.farSince = 0;
                    FVector to{};
                    if (PointAround(ActorLocation(tgt), 1500.f, 2500.f, to)) {
                        to.Z += 60.f;
                        Log("modes: bots: %s %.0f uu from every enemy for 30 s: moved closer -> %d", b.name.c_str(), d,
                            MoveActorTo(b.actor, to, false) || MoveActorTo(b.actor, to, true));
                    }
                }
            } else {
                b.farSince = 0;
            }
            if (void* t = tgt) {
                struct {
                    void* target;
                    int32_t force;
                } parms{t, d < 3000.f ? 1 : 0};  // a near target is attacked now, not only once seen
                if (FunctionParmsSize(b.actor, L"AttackSpecifiedTarget") == static_cast<int>(sizeof(parms)))
                    CallFunction(b.actor, L"AttackSpecifiedTarget", &parms, sizeof(parms));
            }
        }
    }
    for (auto& b : g_bots)  // corpses go after 8 s (rep drops them on clients)
        if (b.corpses.size() > 1) {
            RemoveActor(b.corpses.front());
            b.corpses.erase(b.corpses.begin());
        }
}

// ---- crosshair / perception flags (every copy) ------------------------------------------------------------------
void UpdateFriendFlags() {
    static DWORD last = 0;
    if (GetTickCount() - last < 1000) return;
    last = GetTickCount();
    const bool modes = ActiveHere();
    const int me = LocalId();
    const int myTeam = TeamOf(me);
    for (const PlayerState& r : RemotePlayers()) {
        void* body = PuppetActor(r.id);
        if (!body || !ActorLive(body)) continue;
        bool mate;
        if (!modes) mate = !PvpOn();
        else if (BaseMode() == kHorde) mate = true;
        else mate = BaseMode() == kTdm && myTeam != kNoTeam && TeamOf(r.id) == myTeam;
        if ((GetBoolProp(body, "bProtectingPlayer") == 1) != mate) SetBoolProp(body, "bProtectingPlayer", mate);
        if (Host())  // the host's hostile bots are the other team: they must not see their teammates' bodies as targets
            SetBodyPerceivedAsPlayer(r.id, !(modes && BaseMode() == kTdm && TeamOf(r.id) != TeamOf(0)));
    }
    if (!Host() && modes && BaseMode() == kTdm)
        for (auto& kv : g_botInfo) {
            void* a = RepFindByHostPath(kv.second.path);
            const bool mate = kv.second.team == myTeam;
            if (a && (GetBoolProp(a, "bProtectingPlayer") == 1) != mate) {
                SetBoolProp(a, "bProtectingPlayer", mate);
                SetBoolProp(a, "bProtectPlayerForever", mate);  // without it the AI ends the protection at once (11:03)
                Log("modes: bot %d %s (%s) is %s here", kv.first, kv.second.name.c_str(), ObjectPath(a).c_str(), mate ? "a teammate" : "an enemy");
            }
        }
}

// ---- messages (clients) ------------------------------------------------------------------------------------------
void OnStateEnter(uint8_t state, bool newRound);
void OnRound(uint8_t from, const uint8_t* d, size_t n) {
    if (from != 0 || Host() || n < sizeof(RoundMsg)) return;
    RoundMsg m;
    memcpy(&m, d, sizeof(m));
    if (m.ver != kWire) return;
    if (!wire::Terminated(m.map)) return;
    const bool newRound = m.roundId != g_round.roundId;
    const bool stateChange = newRound || m.state != g_round.state || m.mode != g_round.mode;
    if (m.mode != g_round.mode) Log("modes: host mode %s -> %s on %s", kModeName[g_round.mode < kModes ? g_round.mode : 0],
                                    kModeName[m.mode < kModes ? m.mode : 0], m.map);
    // The host's start ran "open <map>": a fresh copy with no story state. A guest already on that map kept its story
    // copy, and there the player's movement differed (round 23, WelcomeBack FFA from the PTWB00 story state: every
    // teleport on that copy dropped through the floors, the host's too before its match; on the fresh copy all 5 of
    // g1's fall spots held for both). BS2 streams textures only, never level parts: the geometry is the same. So the
    // guest opens a fresh copy too (once: the mode is on from then on; a guest on another map follows the host's
    // travel notice to the match map, a fresh copy already).
    if (g_round.mode == kOff && m.mode != kOff && IEq(CurrentMapName(), m.map)) {
        Log("modes: the host's %s match opened a fresh %s; this copy is the story one: reopening it", kModeName[m.mode < kModes ? m.mode : 0], m.map);
        GuestReopenForMatch(m.map);
    }
    g_round = m;
    g_roundRecvMs = GetTickCount();
    if (ModeBase(m.mode) == kHorde) HordeClientRound(m.wave, m.intermissionMs);
    if (stateChange && IEq(CurrentMapName(), m.map)) OnStateEnter(m.state, newRound);
}
void OnTable(uint8_t from, const uint8_t* d, size_t n) {
    if (from != 0 || Host() || n < 2 || d[0] != kWire) return;
    const size_t cnt = d[1];
    if (n < 2 + cnt * sizeof(TableEntry)) return;
    std::map<int, Part> parts;
    for (size_t i = 0; i < cnt; ++i) {
        TableEntry e;
        memcpy(&e, d + 2 + i * sizeof(TableEntry), sizeof(e));
        if (!wire::Terminated(e.name)) return;  // the whole table, never a cut name
        Part& p = parts[e.id];
        p.id = e.id;
        p.team = e.team;
        p.present = (e.flags & 1) != 0;
        p.down = (e.flags & 2) != 0;
        p.kills = e.kills;
        p.deaths = e.deaths;
        p.name = e.name;
        if (p.name.empty()) {  // a name over the table's field: the player's own (state batches, <= 23 bytes)
            if (e.id == LocalId()) p.name = GetNetStatus().name;
            for (const PlayerState& r : RemotePlayers())
                if (r.id == e.id) p.name = r.name;
        }
    }
    g_parts.swap(parts);
}
void OnFeed(uint8_t from, const uint8_t* d, size_t n) {
    if (from != 0 || n < 1) return;
    std::string s(reinterpret_cast<const char*>(d), strnlen(reinterpret_cast<const char*>(d), n));
    // "You" for this copy's own name
    const std::string me = GetNetStatus().name;
    if (!me.empty())
        for (size_t p; (p = s.find(me)) != std::string::npos;) s.replace(p, me.size(), "You");
    PostFeed(s);
}
void OnBotPath(uint8_t from, const uint8_t* d, size_t n) {
    if (from != 0 || Host() || n < sizeof(BotPathMsg)) return;
    BotPathMsg m;
    memcpy(&m, d, sizeof(m));
    if (!wire::AllTerminated(m.name, m.path)) return;
    BotInfo& b = g_botInfo[m.id];
    b.name = m.name;
    b.path = m.path;
    b.team = m.team;
    b.alive = m.alive != 0;
}

// ---- state machine ------------------------------------------------------------------------------------------------
void OnStateEnter(uint8_t state, bool newRound) {
    Log("modes: entering %s (%s, round %u%s)", kStateName[state < kStates ? state : 0],
        kModeName[g_round.mode < kModes ? g_round.mode : 0], g_round.roundId, newRound ? ", new" : "");
    if (state == kCountdown) {
        g_down = false;
        if (BaseMode() == kHorde) {
            if (newRound) {
                LocalPlayer me = ReadLocalPlayer();
                if (me.pawn) {
                    const int off = CheckedPropOffset(me.pawn, "ADAM", "IntProperty", 4);
                    if (off >= 0) *reinterpret_cast<int32_t*>(static_cast<uint8_t*>(me.pawn) + off) = 0;
                }
                g_loadoutRound = 0;  // fresh plasmid list each Horde round
            }
            HordeBegin();
        }
        RespawnLocal(true);
        g_protectUntil = GetTickCount() + static_cast<DWORD>(g_set.countdownSec * 1000 + g_set.protectMs);
        NewModesBegin(newRound);
    }
    if (state == kResults || state == kIdle) {
        if (BaseMode() == kHorde || state == kIdle) HordeEnd();
        NewModesEnd();
    }
}

void StopModeHost(const char* why) {
    if (g_round.mode == kOff) return;
    Log("modes: %s stopped: %s", kModeName[g_round.mode], why);
    RemoveBots();
    HordeEnd();
    NewModesEnd();
    g_round.mode = kOff;
    g_round.state = kIdle;
    g_matchLevel.clear();
    g_parts.clear();
    SendRound(true);
    PostFeed(std::string("Match over: ") + why);
}

void BeginModeHost(int mode) {
    g_round = RoundMsg{};
    g_round.ver = kWire;
    g_round.mode = static_cast<uint8_t>(mode);
    g_round.roundId = g_nextRound++;
    g_round.killLimit = static_cast<uint16_t>(g_set.killLimit);
    g_round.hp = static_cast<uint16_t>(ModeBase(static_cast<uint8_t>(mode)) == kHorde ? g_set.hordeHp : g_set.hp);
    g_round.winnerTeam = kNoTeam;
    g_round.winnerId = -1;
    if (!wire::Put(g_round.map, CurrentMapName())) LogWireSkip("modes round map", CurrentMapName());  // empty, never cut
    g_matchLevel = ModeLevelKey();
    g_parts.clear();
    g_bots.clear();
    g_lastHit.clear();
    UpdatePresence();
    AssignTeams();
    // TDM bases: two spawn nodes far apart (a rough diameter of the path network).
    const auto& nodes = SpawnNodes();
    if (!nodes.empty()) {
        FVector a = nodes[Rand() % nodes.size()], b = a;
        for (int pass = 0; pass < 2; ++pass) {
            float bd = -1.f;
            for (const FVector& v : nodes)
                if (Dist(v, a) > bd) bd = Dist(v, a), b = v;
            if (pass == 0) a = b;
        }
        // Not the full diameter: 70% of the way, so the bases are not in dead-end corners.
        const FVector ma{a.X * 0.85f + b.X * 0.15f, a.Y * 0.85f + b.Y * 0.15f, a.Z}, mb{b.X * 0.85f + a.X * 0.15f, b.Y * 0.85f + a.Y * 0.15f, b.Z};
        FVector na = a, nb = b;
        float da = 1e30f, db = 1e30f;
        for (const FVector& v : nodes) {
            if (Dist(v, ma) < da) da = Dist(v, ma), na = v;
            if (Dist(v, mb) < db) db = Dist(v, mb), nb = v;
        }
        g_round.base[0] = na;
        g_round.base[1] = nb;
        Log("modes: team bases Red (%.0f, %.0f, %.0f), Blue (%.0f, %.0f, %.0f), %.0f uu apart", na.X, na.Y, na.Z, nb.X, nb.Y,
            nb.Z, Dist(na, nb));
    }
    Log("modes: %s begins on %s (level %s): kills %d, time %d min, hp %u, bots %d", kModeName[mode], g_round.map,
        g_matchLevel.c_str(), g_set.killLimit, g_set.timeLimitMin, g_round.hp, g_set.bots);
    PostFeed(std::string(kModeTitle[mode]) + " on " + g_round.map);
    g_warmupReadyMs = 0;
    g_warmupSince = GetTickCount();
    SetState(kWarmup, 0);
    SendTable();
}

void CheckLimits() {
    if (g_round.state != kMatch) return;
    bool over = false;
    std::string why;
    if (g_round.mode >= kHackHold) {
        uint8_t wt = kNoTeam;
        int16_t wi = -1;
        if (NewModesCheckOver(why, wt, wi)) over = true, g_round.winnerTeam = wt, g_round.winnerId = wi;
    } else if (BaseMode() == kTdm) {
        for (int t = 0; t < 2; ++t)
            if (g_set.killLimit > 0 && g_round.teamScore[t] >= g_set.killLimit) over = true, g_round.winnerTeam = static_cast<uint8_t>(t), why = std::string(kTeamName[t]) + " team wins";
    } else if (BaseMode() == kFfa) {
        for (auto& kv : g_parts)
            if (g_set.killLimit > 0 && kv.second.kills >= g_set.killLimit) over = true, g_round.winnerId = static_cast<int16_t>(kv.first), why = kv.second.name + " wins";
    } else if (BaseMode() == kHorde) {
        if (AllPlayersDown()) over = true, why = "everyone is down: survived " + std::to_string(g_round.wave > 0 ? g_round.wave - 1 : 0) + " wave(s)";
    }
    if (!over && g_stateEnd && GetTickCount() >= g_stateEnd && BaseMode() != kHorde && g_round.mode != kInfect) {
        over = true;
        if (BaseMode() == kTdm) {
            g_round.winnerTeam = g_round.teamScore[0] == g_round.teamScore[1] ? 2 : g_round.teamScore[0] > g_round.teamScore[1] ? 0 : 1;
            why = g_round.winnerTeam == 2 ? "time: draw" : std::string("time: ") + kTeamName[g_round.winnerTeam] + " team wins";
        } else {
            int best = -1, bk = -1;
            for (auto& kv : g_parts)
                if (kv.second.kills > bk) bk = kv.second.kills, best = kv.first;
            g_round.winnerId = static_cast<int16_t>(best);
            why = "time: " + NameOf(best) + " wins";
        }
    }
    if (over) {
        FeedAll("Round over: " + why);
        SetState(kResults, static_cast<uint32_t>(g_set.resultsSec * 1000));
        OnStateEnter(kResults, false);
    }
}

void HostTick(float dt) {
    const DWORD now = GetTickCount();
    // Pending start: the map the start opened.
    if (g_pending.on) {
        LocalPlayer me = ReadLocalPlayer();
        const std::string key = ModeLevelKey();
        if (me.pawn && key != g_pending.fromLevel && IEq(CurrentMapName(), g_pending.map)) {
            if (!g_pending.seenMs) g_pending.seenMs = now;
            if (now - g_pending.seenMs > 1500) {
                g_pending.on = false;
                Log("modes: arrived on %s after %.1f s", g_pending.map.c_str(), (now - g_pending.since) / 1000.f);
                BeginModeHost(g_pending.mode);
            }
        } else if (now - g_pending.since > 120000) {
            g_pending.on = false;
            Log("modes: start of %s on %s timed out (no arrival in 120 s)", kModeName[g_pending.mode], g_pending.map.c_str());
            PostFeed("Match start timed out");
        }
    }
    if (g_round.mode == kOff) return;
    // Story safety: the mode belongs to the level its start opened.
    if (ModeLevelKey() != g_matchLevel) {
        if (!ModeLevelKey().empty() || ReadLocalPlayer().pawn) StopModeHost("the level changed (mode is never carried into another level)");
        return;
    }
    UpdatePresence();
    static DWORD lastSweep = 0, lastSend = 0, lastTable = 0;
    if (g_round.mode != kOff && now - lastSweep > 2000) {
        lastSweep = now;
        SweepLevel();
    }
    if (BaseMode() == kFfa || BaseMode() == kTdm) BotsTick();
    switch (g_round.state) {
    case kWarmup: {
        // Every connected player is on the match map (a joiner still at the main menu publishes no state).
        // A guest that was on the match map already reports it before it has opened the host's fresh copy: its state
        // must be fresh (a loading guest has no pawn and sends none) and the host's level sync done (MatchAllArrived,
        // BS1 39879f5). GuestReopenForMatch stays: such a guest reopens the map when the first round message comes.
        uint32_t onMap = 0;
        for (const PlayerState& r : RemotePlayers()) onMap += IEq(r.map, g_round.map) && r.ageMs < 3000 ? 1 : 0;
        const bool syncOut = HostLevelSyncOut();
        bool all = MatchAllArrived(onMap, IsNetActive() ? GetNetStatus().peers : 0, syncOut);
        static uint16_t syncWaitLogged = 0;
        if (!all && syncOut && syncWaitLogged != g_round.roundId && IsNetActive() && onMap >= GetNetStatus().peers) {
            syncWaitLogged = g_round.roundId;
            Log("modes: %u player(s) report %s; waiting for the host's level sync before the countdown", onMap, g_round.map);
        }
        if (!all && now - g_warmupSince > 90000) all = true;  // a joiner that never arrives does not hold the match forever
        if (!all) {
            g_warmupReadyMs = 0;
            break;
        }
        if (!g_warmupReadyMs) {
            g_warmupReadyMs = now;
            g_stateEnd = now + static_cast<DWORD>(g_set.warmupSec * 1000);
            Log("modes: every player is on %s: countdown in %d s", g_round.map, g_set.warmupSec);
        }
        if (now >= g_stateEnd) {
            AssignTeams();
            SendTable();
            SetState(kCountdown, static_cast<uint32_t>(g_set.countdownSec * 1000));
            OnStateEnter(kCountdown, true);
            for (auto& b : g_bots)  // bots start at their base too
                if (b.actor) RemoveActor(b.actor), b.actor = nullptr, b.respawnAt = 0;
        }
        break;
    }
    case kCountdown:
        if (now >= g_stateEnd) {
            SetState(kMatch, BaseMode() == kHorde ? 0 : static_cast<uint32_t>(g_set.timeLimitMin * 60000));
            FeedAll(g_round.mode >= kHackHold ? std::string(kModeTitle[g_round.mode]) + ": go!"
                    : BaseMode() == kHorde ? "Horde: survive the waves" : "Fight!");
        }
        break;
    case kMatch:
        if (BaseMode() == kHorde) HordeHostTick(dt);
        NewModesHostTick(dt);
        CheckLimits();
        break;
    case kResults:
        if (now >= g_stateEnd) {  // next round on the same map, scores reset
            for (auto& kv : g_parts) kv.second.kills = kv.second.deaths = 0, kv.second.down = false;
            g_round.teamScore[0] = g_round.teamScore[1] = 0;
            g_round.winnerTeam = kNoTeam;
            g_round.winnerId = -1;
            g_round.wave = 0;
            g_round.roundId = g_nextRound++;
            AssignTeams();
            SendTable();
            SetState(kCountdown, static_cast<uint32_t>(g_set.countdownSec * 1000));
            OnStateEnter(kCountdown, true);
            for (auto& b : g_bots)
                if (b.actor) RemoveActor(b.actor), b.actor = nullptr, b.respawnAt = 0;
        }
        break;
    default:
        break;
    }
    g_round.remainingMs = g_stateEnd > now ? g_stateEnd - now : 0;
    if (BaseMode() == kHorde) {
        g_round.wave = static_cast<uint8_t>(HordeWaveForMsg());
        g_round.enemiesLeft = static_cast<uint16_t>(HordeAliveForMsg());
        g_round.intermissionMs = HordeIntermissionMs();
    }
    if (now - lastSend > 1000) {
        lastSend = now;
        SendRound(false);
    }
    if (now - lastTable > 3000) {
        lastTable = now;
        SendTable();
        SendBotPaths();
    }
}

// Training / help boxes ("Use Q to cycle to your NEXT PLASMID", PRESS SPACE) pause the game and take the input: the
// loadout's plasmids bring them up. While a mode runs here they never show (their show functions are skipped).
bool g_modeActiveHere = false;
bool OnTrainingPopup(void*, void* func, void*) {
    if (!g_modeActiveHere) return false;
    static DWORD last = 0;
    if (GetTickCount() - last > 5000) last = GetTickCount(), Log("modes: training popup %s suppressed", ObjectPath(func).c_str());
    return true;
}
void HookTrainingPopups(const LocalPlayer& me) {
    static void* hookedOn = nullptr;
    if (hookedOn == me.controller || !EnsureScriptHook()) return;
    hookedOn = me.controller;
    for (const wchar_t* fn : {L"ShowTrainingHelp", L"ShowContextHelp", L"AddTextToTraining"})
        if (void* f = FindFunctionObject(me.controller, fn)) HookScriptFunction(f, &OnTrainingPopup);
}

DWORD g_dismissAt = 0;
// Training MODAL boxes are native Flash ("PRESS SPACE TO CONTINUE"): the show hooks never see them, DismissTraining and
// the Flash accept do not close them and the game keeps running underneath. The training manager records each one
// (LastMessageDisplayedName / Time): a new *MODAL there -> Space to this copy's own window (what the player would press).
BOOL CALLBACK FindOwnWindow(HWND h, LPARAM lp) {
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid == GetCurrentProcessId() && IsWindowVisible(h) && !GetWindow(h, GW_OWNER)) {
        *reinterpret_cast<HWND*>(lp) = h;
        return FALSE;
    }
    return TRUE;
}
void CloseTrainingModals(const LocalPlayer& me) {
    static DWORD lastCheck = 0, spaceAt = 0;
    static float seenTime = -1.f;
    const DWORD now = GetTickCount();
    if (spaceAt && now >= spaceAt) {
        spaceAt = 0;
        HWND w = nullptr;
        EnumWindows(&FindOwnWindow, reinterpret_cast<LPARAM>(&w));
        if (w) {
            PostMessageW(w, WM_KEYDOWN, VK_SPACE, 0x00390001);
            PostMessageW(w, WM_KEYUP, VK_SPACE, 0xC0390001);
        }
        Log("modes: training box closed (Space to the window %p)", static_cast<void*>(w));
    }
    if (now - lastCheck < 250) return;
    lastCheck = now;
    if (me.controller && GetBoolProp(me.controller, "SuppressTrainingMessages") == 0)
        SetBoolProp(me.controller, "SuppressTrainingMessages", true);
    static void* mgr = nullptr;
    static std::string mgrLevel;
    if (!mgr || mgrLevel != ModeLevelKey()) {
        mgrLevel = ModeLevelKey();
        auto v = FindObjectsOfClass("TrainingMessageManager", "", 4);
        mgr = nullptr;
        for (void* o : v)
            if (ObjectPath(o).find("Default__") == std::string::npos) mgr = o;
        if (!mgr) return;
    }
    const int tOff = CheckedPropOffset(mgr, "LastMessageDisplayedTime", "FloatProperty", 4);
    const int nOff = CheckedPropOffset(mgr, "LastMessageDisplayedName", "NameProperty|StrProperty", 8);
    if (tOff < 0 || nOff < 0) return;
    const float t = *reinterpret_cast<const float*>(static_cast<const uint8_t*>(mgr) + tOff);
    if (seenTime < 0.f) {  // first look: what was there before the mode
        seenTime = t;
        return;
    }
    if (t == seenTime) return;
    seenTime = t;
    FNameValue nv;
    memcpy(&nv, static_cast<const uint8_t*>(mgr) + nOff, sizeof(nv));
    const std::string name = NameEntryText(nv);
    if (name.find("MODAL") == std::string::npos && name.find("Modal") == std::string::npos) return;
    spaceAt = now + 400;
    Log("modes: training box %s shown: closing it", name.c_str());
}
// Local player, every copy, while a mode runs here.
void LocalTick() {
    LocalPlayer me = ReadLocalPlayer();
    if (!me.pawn) return;
    g_modeActiveHere = true;
    if (me.controller) HookTrainingPopups(me);
    if (g_spawnRetryAt && GetTickCount() >= g_spawnRetryAt) {
        g_spawnRetryAt = 0;
        RespawnLocal(g_spawnRetryTeam);
    }
    if (g_spawnCheckAt && GetTickCount() >= g_spawnCheckAt) {
        g_spawnCheckAt = 0;
        // Fell through the floor there (round 22, WelcomeBack FFA: g1's round spawn at (-10440, -10483, -2555) had no floor
        // on its copy; 50 million uu down 1.5 s later, and the 3 retries at the same spot fell too): that spot is bad
        // for this copy, and the player is respawned at another one.
        if (me.location.Z < g_spawnTarget.Z - 1500.f && g_spawnTries < 3) {
            ++g_spawnTries;
            if (g_badSpotsLevel != ModeLevelKey()) g_badSpotsLevel = ModeLevelKey(), g_badSpots.clear();
            g_badSpots.push_back(g_spawnTarget);
            Log("modes: fell through the floor at the spawn (%.0f, %.0f, %.0f) (now z %.0f): a bad spot here, another spawn (%d)",
                g_spawnTarget.X, g_spawnTarget.Y, g_spawnTarget.Z, me.location.Z, g_spawnTries);
            const int tries = g_spawnTries;
            RespawnLocal(false);
            g_spawnTries = tries;
        } else if (Dist(me.location, g_spawnTarget) > 600.f && g_spawnTries < 3) {
            ++g_spawnTries;
            Log("modes: not at the spawn 2.5 s later (%.0f uu away; the level moved the player?): again (%d)",
                Dist(me.location, g_spawnTarget), g_spawnTries);
            MoveLocalTo(FVector{g_spawnTarget.X, g_spawnTarget.Y, g_spawnTarget.Z - 60.f}, "spawn check");
        }
    }
    CloseTrainingModals(me);
    if (g_seenRound != g_round.roundId || g_seenState != g_round.state) {
        if (Host()) {  // the host's own transitions are entered where they happen; just remember them
        }
        g_seenRound = g_round.roundId;
        g_seenState = g_round.state;
    }
    const std::string key = ModeLevelKey();
    if (g_preppedLevel != key) {
        g_preppedLevel = key;
        UnlockDoors();
        g_nodesLevel.clear();
        // Arrived while the match runs (a joiner, or the guest's reopen above): the level start is no spawn point.
        if (g_round.state == kMatch && BaseMode() != kHorde) {
            Log("modes: arrived during the match: spawning");
            RespawnLocal(BaseMode() == kTdm);
        }
    }
    if (g_loadoutPawn != me.pawn || g_loadoutRound != g_round.roundId) {
        g_loadoutPawn = me.pawn;
        g_loadoutRound = g_round.roundId;
        GiveLoadout(BaseMode() == kHorde);
        SetPawnHealth(me.pawn, MapHealth(), MapHealth());
        Log("modes: loadout given (%s), max health %.0f", kModeName[g_round.mode], MapHealth());
        g_dismissAt = GetTickCount() + 500;
        g_reequipAt = GetTickCount() + 3000;
        g_reequipAgain = true;
    }
    if (g_reequipAt && GetTickCount() >= g_reequipAt) EquipFirstPlasmid();
    NewModesTick(1.f / 60.f);
    // A box that showed anyway (before the hook): closed, and the pause it left lifted.
    if (g_dismissAt && GetTickCount() >= g_dismissAt && me.controller) {
        g_dismissAt = 0;
        CallFunction(me.controller, L"DismissTraining");
        void* li = GetObjectProp(me.pawn, "Level");
        if (li && GetObjectProp(li, "Pauser")) {
            ExecConsole(L"TopMovieFunction APressed");
            Log("modes: game paused after the loadout: popup closed, ForceUnPause -> %d", CallFunction(me.controller, L"ForceUnPause"));
        }
    }
    if (MaxHealthOf(me.pawn) != MapHealth() && MapHealth() > 0.f) SetPawnHealth(me.pawn, (std::min)(me.health, MapHealth()), MapHealth());
    // A death the mode's damage path did not see (a native damage path): the game's own death runs; once the player is
    // back (Vita-Chamber), it is a mode respawn.
    if (me.health <= 0.f && !g_nativeDead) {
        g_nativeDead = true;
        Log("modes: native death (damage outside the mode's path)");
        LocalDeath(kModeWorld, false);
    } else if (me.health > 0.f && g_nativeDead) {
        g_nativeDead = false;
        RespawnLocal(false);
    }
}

// ---- HUD model (game thread -> render thread) ----------------------------------------------------------------------
struct Hud {
    bool on = false;
    uint8_t mode = 0, state = 0;
    uint32_t remainingMs = 0, intermissionMs = 0;
    int16_t teamScore[2] = {0, 0};
    int wave = 0, enemiesLeft = 0, adam = 0, myTeam = kNoTeam, myKills = 0, myDeaths = 0;
    bool down = false, protectedNow = false, shopOpenable = false;
    std::string banner, killedBy, top;
    std::vector<std::string> board, lines;
};
Hud g_hud;
void PublishHud() {
    Hud h;
    h.on = ActiveHere();
    if (h.on) {
        h.mode = g_round.mode;
        h.state = g_round.state;
        const DWORD age = Host() ? 0 : GetTickCount() - g_roundRecvMs;
        h.remainingMs = g_round.remainingMs > age ? g_round.remainingMs - age : 0;
        h.intermissionMs = g_round.intermissionMs > age ? g_round.intermissionMs - age : 0;
        h.teamScore[0] = g_round.teamScore[0];
        h.teamScore[1] = g_round.teamScore[1];
        h.wave = g_round.wave;
        h.enemiesLeft = g_round.enemiesLeft;
        h.adam = LocalAdam();
        h.myTeam = TeamOf(LocalId());
        h.down = g_down;
        h.protectedNow = GetTickCount() < g_protectUntil;
        h.shopOpenable = ShopAvailableNow();
        auto it = g_parts.find(LocalId());
        if (it != g_parts.end()) h.myKills = it->second.kills, h.myDeaths = it->second.deaths;
        if (GetTickCount() - g_lastKilledMs < 2500 && !g_lastKilledBy.empty()) h.killedBy = "Killed by " + g_lastKilledBy;
        std::vector<const Part*> v;
        for (auto& kv : g_parts) v.push_back(&kv.second);
        std::sort(v.begin(), v.end(), [](const Part* a, const Part* b) { return a->team != b->team ? a->team < b->team : a->kills > b->kills; });
        for (const Part* p : v) {
            char b[96];
            snprintf(b, sizeof(b), "%-3s %-20s %3d kills %3d deaths%s", p->team < 2 ? kTeamName[p->team] : "", p->name.c_str(),
                     p->kills, p->deaths, p->down ? "  (down)" : "");
            h.board.push_back(b);
        }
        if (g_round.mode >= kHackHold) NewModesHud(h.top, h.lines, h.banner);
        if (GetTickCount() < g_localBannerUntil && !g_localBanner.empty()) h.lines.push_back(g_localBanner);
        if (g_round.state == kResults && h.banner.empty()) {
            if (BaseMode() == kTdm)
                h.banner = g_round.winnerTeam < 2 ? std::string(kTeamName[g_round.winnerTeam]) + " team wins!" : "Draw!";
            else if (BaseMode() == kFfa)
                h.banner = g_round.winnerId >= 0 ? NameOf(g_round.winnerId) + " wins!" : "Round over";
            else
                h.banner = "Horde over: wave " + std::to_string(g_round.wave);
        }
    }
    std::lock_guard<std::mutex> l(g_hudMu);
    g_hud = std::move(h);
}
}  // namespace

void ReviveLocal() {
    if (!g_down) return;
    g_down = false;
    LocalPlayer me = ReadLocalPlayer();
    if (!me.pawn) return;
    // Next to a living player, else a free spawn.
    FVector at{};
    bool ok = false;
    for (const PlayerState& r : RemotePlayers())
        if (!ok && !(r.flags & kPlayerDead) && IEq(r.map, CurrentMapName())) ok = PointAround(r.location, 100.f, 700.f, at);
    if (ok) MoveLocalTo(at, "revived");
    SetPawnHealth(me.pawn, MapHealth(), MapHealth());
    TopUpAmmo();
    g_protectUntil = GetTickCount() + 3000;
    PostFeed("You are back in the fight");
}
void OnRevive(uint8_t from, const uint8_t*, size_t) {
    if (from == 0 && !Host()) ReviveLocal();
}

// ==== mi:: shared helpers ===============================================================================================
namespace mi {
// Horde: a player's kill of a Horde enemy counts on the scoreboard (round 9: kills stayed 0 while the ADAM came)
void CountKill(int player) {
    if (!Host() || !ActiveHere() || g_round.state != kMatch || !g_parts.count(player)) return;
    ++g_parts[player].kills;
    SendTable();
}
bool Host() { return IsHost() || !IsNetActive(); }
int CurMode() { return ActiveHere() ? g_round.mode : kOff; }
int CurState() { return ActiveHere() ? g_round.state : kIdle; }
int CurWave() { return g_round.wave; }
uint16_t RoundId() { return g_round.roundId; }
float MapHealth() {
    return static_cast<float>((g_round.hp ? g_round.hp : 100) + (BaseMode() == kHorde ? HordeHealthBonus() : 0)) *
           NewModesHealthScale(LocalId());
}
const std::vector<FVector>& SpawnNodes() {
    const std::string key = ModeLevelKey();
    if (g_nodesLevel != key || g_nodes.empty()) {
        static DWORD lastTry = 0;
        if (g_nodesLevel != key || GetTickCount() - lastTry > 5000) {
            lastTry = GetTickCount();
            g_nodesLevel = key;
            BuildNodes();
        }
    }
    return g_nodes;
}
bool PointAround(const FVector& center, float minD, float maxD, FVector& out) {
    std::vector<FVector> c;
    for (const FVector& v : SpawnNodes()) {
        const float d = Dist(v, center);
        if (d >= minD && d <= maxD && fabsf(v.Z - center.Z) < 600.f) c.push_back(v);
    }
    if (c.empty()) return false;
    out = c[Rand() % c.size()];
    return true;
}
std::vector<PlayerPos> LivePlayers() {
    std::vector<PlayerPos> out;
    LocalPlayer me = ReadLocalPlayer();
    const std::string map = CurrentMapName();
    if (me.pawn && me.health > 0.f && !(ModesHorde() && g_down)) out.push_back(PlayerPos{LocalId(), me.location, me.pawn});
    for (const PlayerState& r : RemotePlayers()) {
        if (!IEq(r.map, map) || (r.flags & kPlayerDead)) continue;
        void* body = PuppetActor(r.id);
        out.push_back(PlayerPos{r.id, body ? ActorLocation(body) : r.location, body});
    }
    return out;
}
// The mesh a spawned pawn of this class takes: a Brute or Big Daddy its own (11:25 a Rosie came out as a splicer), known
// paths first, then any loaded SkeletalMesh with the type in its path (the Bouncer's is NewProtectorBouncer.
// ProtectorBouncerMESH, not the guessed ProtectorBouncer.PB_Mesh: Education 11:48). *special: the class needs its own
// mesh; null then means it is not loaded on this map.
void* MeshForClass(const std::string& cn, bool* special) {
    struct MeshPick { const char* key; const char* path; };
    static const MeshPick kPicks[] = {{"Brute", "BR_Anim.BT_Mesh"},
                                      {"Rosie", "ProtectorRosie.ProtectorRosie"},  // PS_Mesh drew flat green (12:07)
                                      {"Rosie", "ProtectorRosie.PS_Mesh"},
                                      {"Bouncer", "NewProtectorBouncer.ProtectorBouncerMESH"},
                                      {"Rumbler", "ProtectorRumbler.PR_Mesh"},
                                      {"MadDaddy", "ProtectorRosie.MD_Mesh"},
                                      {"BigSister", "BS_Anim.BS_Mesh"}};
    const MeshPick* pick = nullptr;
    void* m = nullptr;
    for (const auto& k : kPicks) {
        if (m || cn.find(k.key) == std::string::npos) continue;
        pick = &k;
        const std::string w = k.path;
        for (void* o : FindObjectsOfClass("SkeletalMesh", w.substr(w.find('.') + 1).c_str(), 8))
            if (ObjectPath(o) == w) m = o;
    }
    if (special) *special = pick != nullptr;
    if (!pick) return FallbackSplicerMesh();
    if (!m) {
        const std::string key = pick->key;
        for (void* o : FindObjectsOfClass("SkeletalMesh", nullptr, 20000)) {
            const std::string path = ObjectPath(o);
            if (path.find(key) != std::string::npos && path.find("Head") == std::string::npos && path.find("Arm") == std::string::npos &&
                path.find("Drill") == std::string::npos && path.find("Gun") == std::string::npos) {
                m = o;
                break;
            }
        }
    }
    return m;
}
void* SpawnAiAt(void* cls, const FVector& at, int yaw) {
    void* a = cls ? SpawnActorOfClass(cls, at, FRotator{0, yaw, 0}) : nullptr;
    if (a && IsA(a, "Pawn") && !GetObjectProp(a, "Mesh")) {
        // Spawned this way a pawn has no mesh. The guests' replicas copy the host's mesh.
        bool special = false;
        void* m = MeshForClass(ObjectName(cls), &special);
        if (!m && special) Log("modes: no mesh of its own loaded for %s: a splicer mesh instead", ObjectName(cls).c_str());
        if (!m) m = FallbackSplicerMesh();
        if (m) SetPuppetMesh(a, m);
    }
    return a;
}
// Removals that wait: asked for inside a game event or callback (the actor's own tick, damage or commander code may be on
// the stack), and level AI until it is quiet (a level Brute put away 280 ms after a knockback hit: host crash 12-31 08:11,
// ShockAI.DestroyCommander). Kept by pointer with its path and the level it was asked in; done at the next frame start.
struct PendingRemoval {
    void* a = nullptr;
    std::string path, level;
    bool levelAi = false;
    DWORD queuedMs = 0, hpSameSinceMs = 0;
    float hp = 0.f;
};
std::vector<PendingRemoval> g_pendingRemovals;
uint8_t ActorPhysicsNow(void* a) {
    const int off = a ? CheckedPropOffset(a, "Physics", "ByteProperty", 1) : -1;
    return off >= 0 ? *(static_cast<uint8_t*>(a) + off) : 0;
}
// A controller given here stands for its pawn (the pair goes as the pawn's removal: its controller is unpossessed and
// kept, engine.cpp); a bare AI controller is never destroyed (that crashed the next level load).
void* RemovalTarget(void* a) {
    if (!a || !ActorLive(a)) return nullptr;
    if (!IsA(a, "Actor")) return nullptr;
    if (IsA(a, "Controller")) {
        void* p = GetObjectProp(a, "Pawn");
        if (p && ActorLive(p) && IsA(p, "Pawn")) return p;
        Log("modes: removal of %s skipped (a controller with no pawn)", ObjectPath(a).c_str());
        return nullptr;
    }
    return a;
}
bool QueueRemoval(void* a, bool levelAi) {  // false: it was waiting already
    for (auto& q : g_pendingRemovals)
        if (q.a == a) {
            q.levelAi = q.levelAi && levelAi;
            return false;
        }
    PendingRemoval q;
    q.a = a;
    q.path = ObjectPath(a);
    q.level = ModeLevelKey();
    q.levelAi = levelAi;
    q.queuedMs = q.hpSameSinceMs = GetTickCount();
    q.hp = PawnHealth(a);
    if (g_pendingRemovals.size() < 512) g_pendingRemovals.push_back(q);
    return true;
}
void RemoveActor(void* a) {
    a = RemovalTarget(a);
    if (!a) return;
    if (InGameEventOrCallback()) {
        QueueRemoval(a, false);
        return;
    }
    DestroyActorClean(a);
}
bool RemoveLevelAi(void* a) {
    a = RemovalTarget(a);
    return a && QueueRemoval(a, true);
}
void PumpRemovals() {
    if (g_pendingRemovals.empty() || InGameEventOrCallback()) return;
    const DWORD now = GetTickCount();
    const std::string level = ModeLevelKey();
    std::vector<PendingRemoval> keep;
    std::string done;
    int n = 0, late = 0;
    for (PendingRemoval& q : g_pendingRemovals) {
        // gone already, or its memory holds another actor now, or another level (a reload can put an actor of the same
        // path at the same address)
        if (q.level != level || !ActorLive(q.a) || ObjectPath(q.a) != q.path) continue;
        const float hp = PawnHealth(q.a);
        if (fabsf(hp - q.hp) > 0.01f) q.hp = hp, q.hpSameSinceMs = now;
        const uint8_t phys = ActorPhysicsNow(q.a);
        if (wire::AiRemovalStep(false, q.levelAi, phys, now - q.hpSameSinceMs, now - q.queuedMs) == wire::kAiRemoveWait) {
            keep.push_back(q);
            continue;
        }
        const bool notQuiet = q.levelAi && (phys > wire::kAiQuietPhysicsMax || now - q.hpSameSinceMs < wire::kAiQuietMs);
        if (notQuiet) ++late;
        if (n < 3) done += " " + ObjectName(q.a) + (notQuiet ? " (physics " + std::to_string(phys) + ", hit " +
                                                                   std::to_string(now - q.hpSameSinceMs) + " ms ago)" : "");
        ++n;
        DestroyActorClean(q.a);
    }
    g_pendingRemovals.swap(keep);
    if (n) Log("modes: removed %d actor(s) that waited for a safe point:%s%s", n, done.c_str(),
               late ? (" (" + std::to_string(late) + " after the longest wait, not quiet)").c_str() : "");
}
float PawnHealth(void* p) { return EnemyHealth(p); }
bool AllPlayersDown() {
    int present = 0, down = 0;
    for (auto& kv : g_parts)
        if (kv.first < 200 && kv.second.present) ++present, down += kv.second.down ? 1 : 0;
    return present > 0 && down == present;
}
void ReviveAll() {
    bool any = false;
    for (auto& kv : g_parts) any |= kv.second.down, kv.second.down = false;
    if (IsNetActive()) SendMsg(kMsgRevive, "r", 1, kToAll, true);
    ReviveLocal();
    if (any) SendTable();
}
void SetPawnHealth(void* p, float hp, float maxHp) {
    if (!p) return;
    if (maxHp > 0.f) {
        MaxHealthOf(p);
        if (g_offMaxHealth >= 0) *reinterpret_cast<float*>(static_cast<uint8_t*>(p) + g_offMaxHealth) = maxHp;
    }
    SetEnemyHealth(p, hp);
}
void FeedAll(const std::string& line) {
    PostFeed(line);
    if (IsNetActive() && Host()) SendMsg(kMsgFeed, line.c_str(), line.size() + 1, kToAll, true);  // whole, never cut
}
std::string NameOf(int id) {
    if (id == kModeWorld) return "the world";
    auto it = g_parts.find(id);
    if (it != g_parts.end() && !it->second.name.empty()) return it->second.name;
    if (id >= 200) {
        auto b = g_botInfo.find(id);
        if (b != g_botInfo.end()) return b->second.name;
        return "Bot";
    }
    if (id < 0) return "a splicer";
    if (id == LocalId()) return GetNetStatus().name.empty() ? "You" : GetNetStatus().name;
    for (const PlayerState& r : RemotePlayers())
        if (r.id == id) return r.name;
    return "Player " + std::to_string(id);
}
void* FindClassByName(const char* name) { return FindLoadedClass(name); }
std::vector<void*> LoadedClasses(const char* prefix) {
    std::vector<void*> out;
    const size_t n = strlen(prefix);
    for (void* c : FindObjectsOfClass("Class", prefix, 400)) {
        const std::string nm = ObjectName(c);
        if (nm.compare(0, n, prefix) == 0 && ObjectPath(c).compare(0, 15, "ShockAIClasses.") == 0) out.push_back(c);
    }
    return out;
}
int LocalAdam() {
    LocalPlayer me = ReadLocalPlayer();
    const int off = me.pawn ? CheckedPropOffset(me.pawn, "ADAM", "IntProperty", 4) : -1;
    return off >= 0 ? *reinterpret_cast<int32_t*>(static_cast<uint8_t*>(me.pawn) + off) : 0;
}
void AddLocalAdam(int n, const char* why) {
    LocalPlayer me = ReadLocalPlayer();
    const int off = me.pawn ? CheckedPropOffset(me.pawn, "ADAM", "IntProperty", 4) : -1;
    if (off < 0) return;
    int32_t& v = *reinterpret_cast<int32_t*>(static_cast<uint8_t*>(me.pawn) + off);
    v = (std::max)(0, v + n);
    Log("modes: ADAM %+d (%s) -> %d", n, why, v);
}
bool AddPlasmid(const char* name, int slot) {
    LocalPlayer me = ReadLocalPlayer();
    FNameValue nv;
    if (!me.pawn || !LookupName(name, nv)) return false;
    uint8_t a[8] = {};
    memcpy(a, &nv, sizeof(nv));
    if (FunctionParmsSize(me.pawn, L"TestAddAvailablePlasmid") != 8) return false;
    const bool added = CallFunction(me.pawn, L"TestAddAvailablePlasmid", a, sizeof(a));
    if (slot < 0) return added;
    uint8_t e[12] = {};
    memcpy(e, &nv, sizeof(nv));
    memcpy(e + 8, &slot, 4);
    const int size = FunctionParmsSize(me.pawn, L"TestEquipPlasmid");
    const bool eq = size == 12 && CallFunction(me.pawn, L"TestEquipPlasmid", e, sizeof(e));
    Log("modes: plasmid %s added %d, slot %d equipped %d", name, added, slot, eq);
    return added && eq;
}
void TopUpAmmo() {
    LocalPlayer me = ReadLocalPlayer();
    if (!me.pawn) return;
    static const struct {
        const char* cls;
        int n;
    } kAmmo[] = {{"Rivet_Ammo", 60}, {"MachineGun_Bullet", 200}, {"Shotgun_00Buck", 24}, {"Speargun_Spear", 10},
                 {"GrenadeLauncher_FragGrenade", 6}, {"Drill_Ammo", 100}};
    for (const auto& a : kAmmo) {
        void* cls = FindLoadedClass(a.cls);
        if (!cls) continue;
        uint8_t parms[12] = {};
        memcpy(parms, &a.n, 4);
        memcpy(parms + 4, &cls, 4);
        if (FunctionParmsSize(me.pawn, L"GiveItemClass") == 8) CallFunction(me.pawn, L"GiveItemClass", parms, 8);
    }
}
// The first plasmid in hand: the HUD read "PlasmidNameHere" and no hand showed when the loadout came during Ghetto's
// intro (the level hides plasmids until the train stops). EquipAbilityByClassName fixes both (11:39); it runs again
// 3 s after the loadout and at each spawn, because the label stayed on "PlasmidNameHere" when it only ran during the
// intro (11:44).
unsigned long g_reequipAt = 0;
bool g_reequipAgain = false;
void EquipFirstPlasmid() {
    LocalPlayer me = ReadLocalPlayer();
    // Equipping puts it in hand; the HUD label comes from UISelectAbilityClass (11:53: equipped alone, the label kept
    // "PlasmidNameHere" or the previous plasmid's name).
    FNameValue ab;
    if (me.pawn && LookupName("ElectroBoltBasicAbility", ab) && FunctionParmsSize(me.pawn, L"EquipAbilityByClassName") == 8) {
        uint8_t p[8] = {};
        memcpy(p, &ab, sizeof(ab));
        CallFunction(me.pawn, L"EquipAbilityByClassName", p, sizeof(p));
    }
    if (void* cls = FindLoadedClass("ElectroBoltBasicAbility"); me.pawn && cls && FunctionParmsSize(me.pawn, L"UISelectAbilityClass") == 4) {
        void* p = cls;
        CallFunction(me.pawn, L"UISelectAbilityClass", &p, sizeof(p));
    }
    // Again 8 s and 20 s later: at 3 s after a Horde loadout on Ghetto the label still read "PlasmidNameHere" (12:05),
    // the same call 70 s later fixed it.
    static int again = 0;
    if (g_reequipAgain) again = 2, g_reequipAgain = false;
    g_reequipAt = again > 0 ? GetTickCount() + (again == 2 ? 5000 : 12000) : 0;
    if (again > 0) --again;
}
void GiveLoadout(bool horde) {
    LocalPlayer me = ReadLocalPlayer();
    if (!me.pawn) return;
    static const wchar_t* const kArena[] = {L"Weapons.PlayerRivetGun", L"Weapons.PlayerDrill", L"Weapons.PlayerMachineGun",
                                            L"Weapons.PlayerShotgun", L"Weapons.PlayerSpeargun", L"Weapons.PlayerGrenadeLauncher"};
    static const wchar_t* const kHordeW[] = {L"Weapons.PlayerRivetGun", L"Weapons.PlayerDrill", L"Weapons.PlayerMachineGun",
                                             L"Weapons.PlayerShotgun"};
    const int size = FunctionParmsSize(me.pawn, L"GiveWeapon");
    const wchar_t* const* list = horde ? kHordeW : kArena;
    const size_t count = horde ? 4 : 6;
    for (size_t i = 0; i < count && size > 0 && size <= 24; ++i) {
        static wchar_t buf[64];
        wcsncpy_s(buf, list[i], _TRUNCATE);
        struct {
            wchar_t* data;
            int32_t num, max;
        } str{buf, static_cast<int32_t>(wcslen(buf) + 1), static_cast<int32_t>(wcslen(buf) + 1)};
        uint8_t parms[24] = {};
        memcpy(parms, &str, sizeof(str));
        CallFunction(me.pawn, L"GiveWeapon", parms, static_cast<size_t>(size));
    }
    TopUpAmmo();
    if (horde) {
        CallFunction(me.pawn, L"TestUnEquipAllPlasmids");
        AddPlasmid("ElectroBoltBasicPlasmid", 0);  // the user: start with few plasmids, buy more
    } else {
        // Unequip first, as in Horde: equipped over the level's own state the HUD label read "PlasmidNameHere".
        CallFunction(me.pawn, L"TestUnEquipAllPlasmids");
        int slot = 0;
        for (const char* p : {"ElectroBoltBasicPlasmid", "IncinerationBasicPlasmid", "WinterBlastBasicPlasmid", "TelekinesisBasicPlasmid"})
            AddPlasmid(p, slot++);
    }
    float eve = 200.f;
    CallFunction(me.pawn, L"AddBioAmmo", &eve, sizeof(eve));
    EquipFirstPlasmid();
}
}  // namespace mi

// ==== public API ============================================================================================================
int ModesMode() { return CurMode(); }
bool ModesAny() { return ActiveHere(); }
bool ModesArena() { return ActiveHere() && (BaseMode() == kFfa || BaseMode() == kTdm); }
bool ModesHorde() { return ActiveHere() && BaseMode() == kHorde; }
bool ModesPvpOn() { return ModesArena() && (g_round.state == kWarmup || g_round.state == kMatch); }
bool ModesLocalDown() { return ModesHorde() && g_down; }

int ModesBotIdOf(const void* actor) {
    if (!actor) return -1;
    if (Host()) {
        for (auto& b : g_bots)
            if (b.actor == actor) return b.id;
        return -1;
    }
    const std::string hp = RepWirePath(const_cast<void*>(actor));
    for (auto& kv : g_botInfo)
        if (kv.second.path == hp) return kv.first;
    return -1;
}
int ModesBotIdByHostPath(const char* path) {
    if (!path || !*path) return -1;
    if (Host()) {
        for (auto& b : g_bots)
            if (b.path == path) return b.id;
        return -1;
    }
    for (auto& kv : g_botInfo)
        if (kv.second.path == path) return kv.first;
    return -1;
}
bool ModesAllowHit(int attacker, int victim) {
    if (!ActiveHere()) return true;
    if (g_round.state == kCountdown || g_round.state == kResults) return false;
    const int me = LocalId();
    if (victim == me && GetTickCount() < g_protectUntil) return false;
    if (const int r = NewModesAllowHit(attacker, victim); r >= 0) return r != 0;
    if (BaseMode() == kHorde) {
        if ((attacker == me || victim == me) && g_down) return false;
        if (attacker >= 0 && attacker < 200 && victim >= 0 && victim < 200) return false;  // no friendly fire in Horde
        return true;
    }
    if (attacker == victim) return true;  // own explosives
    if (BaseMode() == kTdm && attacker >= 0 && victim >= 0) {
        const int ta = TeamOf(attacker), tv = TeamOf(victim);
        if (ta != kNoTeam && ta == tv) return false;
    }
    return true;
}

// Tonics against the damage table (the table replaces the game's numbers, so the game's own tonic damage modifiers
// never reach a player or a bot): the local player's equipped tonics, checked with IsPlasmidEquipped every 2 s.
namespace {
struct TonicState {
    DWORD at = 0;
    void* pawn = nullptr;
    bool shell = false, shell2 = false, eflesh = false, headshot = false, drill = false;
};
TonicState g_tonics;
bool LocalHasTonic(void* pawn, const char* name) {
    FNameValue nv;
    if (!LookupName(name, nv)) return false;
    uint8_t p[12] = {};
    memcpy(p, &nv, sizeof(nv));
    return FunctionParmsSize(pawn, L"IsPlasmidEquipped") == 12 && CallFunction(pawn, L"IsPlasmidEquipped", p, sizeof(p)) &&
           (p[8] & 1);
}
const TonicState& LocalTonics() {
    LocalPlayer me = ReadLocalPlayer();
    if (me.pawn && (me.pawn != g_tonics.pawn || GetTickCount() - g_tonics.at > 2000)) {
        TonicState t;
        t.at = GetTickCount();
        t.pawn = me.pawn;
        t.shell = LocalHasTonic(me.pawn, "ArmoredShell_Tonic");
        t.shell2 = LocalHasTonic(me.pawn, "ArmoredShell2_Tonic");
        t.eflesh = LocalHasTonic(me.pawn, "ElectricFlesh_Tonic");
        t.headshot = LocalHasTonic(me.pawn, "HeadshotDamageBonus_Tonic");
        t.drill = LocalHasTonic(me.pawn, "SharpenedDrill_Tonic");
        if (t.shell != g_tonics.shell || t.shell2 != g_tonics.shell2 || t.eflesh != g_tonics.eflesh || t.headshot != g_tonics.headshot ||
            t.drill != g_tonics.drill)
            Log("modes: tonics here: armored shell %d/%d, electric flesh %d, headshot bonus %d, sharpened drill %d", t.shell, t.shell2,
                t.eflesh, t.headshot, t.drill);
        g_tonics = t;
    }
    return g_tonics;
}
std::string Lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return s;
}
// Damage the local player takes: Armored Shell x0.85 (Shell 2 x0.75, both x0.65) on physical hits, Electric Flesh
// halves electric hits.
float TakenScale(const std::string& stim) {
    const TonicState& t = LocalTonics();
    const std::string s = Lower(stim);
    const bool elec = s.find("electro") != std::string::npos || s.find("shock") != std::string::npos;
    const bool elemental = elec || s.find("incinerat") != std::string::npos || s.find("fire") != std::string::npos ||
                           s.find("winter") != std::string::npos || s.find("ice") != std::string::npos;
    float k = 1.f;
    if (!elemental) k *= t.shell && t.shell2 ? 0.65f : t.shell2 ? 0.75f : t.shell ? 0.85f : 1.f;
    if (elec && t.eflesh) k *= 0.5f;
    return k;
}
// Damage the local player deals: Headshot Damage Bonus x1.25 on headshots, Sharpened Drill x1.4 on drill hits.
float DealtScale(const std::string& stim, bool head) {
    const TonicState& t = LocalTonics();
    float k = 1.f;
    if (head && t.headshot) k *= 1.25f;
    if (t.drill && Lower(stim).find("drill") != std::string::npos) k *= 1.4f;
    return k;
}
}  // namespace

float ModesDamage(const std::string& stimId, const FNameValue& hiBone, const FNameValue& loBone, bool melee, float measured,
                  bool* head, int attacker) {
    const bool hordeEnemy = attacker < 0;
    std::string s = stimId, hb = NameEntryText(hiBone) + " " + NameEntryText(loBone);
    for (auto& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    for (auto& c : hb) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    const bool h = hb.find("head") != std::string::npos || hb.find("neck") != std::string::npos;
    if (head) *head = h;
    float body = 0.f, headD = 0.f;
    wire::ModeTableHit(s, melee, measured, body, headD);  // the shared table (wire_policy: the host caps hits by it)
    float d = h ? headD : body;
    // Horde: the enemies' hits on players are softer at first (100 HP start) and grow with the wave: x0.5 at wave 1,
    // x1 from wave 18 on. Big Daddy / Brute hits (unknown stimuli) take the capped game number.
    if (ActiveHere() && BaseMode() == kHorde && hordeEnemy) d *= (std::min)(1.f, 0.5f + 0.03f * static_cast<float>(g_round.wave - 1));
    if (ActiveHere() && attacker == LocalId()) d *= DealtScale(stimId, h);
    return d;
}

void ModesLocalHit(float dmg, int attacker, bool head, const char* what, void* attackerActor, bool fromHost) {
    if (!ActiveHere() || dmg <= 0.f) return;
    if (!ModesAllowHit(attacker, LocalId())) return;
    if (attackerActor && !NewModesMachineHitAllowed(attackerActor, LocalId(), fromHost)) return;  // Hack and Hold machines
    dmg *= NewModesHitScale(attacker, LocalId(), what);
    LocalPlayer me = ReadLocalPlayer();
    if (!me.pawn || g_nativeDead) return;
    if (me.controller && GetBoolProp(me.controller, "bGodMode") == 1) return;  // test copies
    const float raw = dmg;
    dmg *= TakenScale(what ? what : "");
    if (dmg != raw) Log("modes: tonics: %.0f -> %.0f (%s)", raw, dmg, what ? what : "");
    const float h = PawnHealth(me.pawn), nh = h - dmg;
    static DWORD last = 0;
    if (GetTickCount() - last > 400 || nh <= 0.5f) {
        last = GetTickCount();
        Log("modes: hit by %s for %.0f%s (%s): %.0f -> %.0f", NameOf(attacker).c_str(), dmg, head ? " [head]" : "",
            what ? what : "", h, nh > 0.f ? nh : 0.f);
    }
    NewModesLocalHitTaken(attacker, (std::min)(dmg, h));
    if (nh <= 0.5f) LocalDeath(attacker, head);
    else SetPawnHealth(me.pawn, nh, -1.f);
}
void ModesNoteMachineHit(void* enemy, void* machine) {
    if (!enemy || !machine || !ActiveHere() || !Host()) return;
    std::string name;
    const int team = HackHoldOwnerOf(machine, &name);
    if (team < 0) return;
    MachineHit& h = g_machineHit[enemy];
    h.team = team, h.at = GetTickCount(), h.name = name;
}
void ModesNoteEnemyHit(void* enemy, int attacker, float dmg) {
    if (!enemy || !ActiveHere()) return;
    if (attacker >= 0) g_lastHit[enemy] = {attacker, GetTickCount()};
    HordeNoteHit(enemy, attacker);
    (void)dmg;
}

bool ModesTagColor(uint8_t playerId, uint32_t* colour) {
    if (ActiveHere() && NewModesTagColour(playerId, colour)) return true;
    if (!ActiveHere() || BaseMode() != kTdm) return false;
    const int t = TeamOf(playerId);
    if (t >= 2) return false;
    *colour = kTeamColour[t];
    return true;
}
void ModesNoteEnemyHitPlayer(void* enemy) {
    if (ModesHorde()) HordeNoteEnemyHitPlayer(enemy);
}
// ---- shared with the new modes (modes_int.h) ------------------------------------------------------------------
namespace mi {
int BaseModeNow() { return ActiveHere() ? BaseMode() : kOff; }
int LocalPid() { return LocalId(); }
uint8_t TeamOfPid(int id) { return static_cast<uint8_t>(TeamOf(id)); }
std::vector<int> PresentPids(bool withBots) {
    std::vector<int> v;
    for (auto& kv : g_parts)
        if (kv.second.present && (withBots || kv.first < 200)) v.push_back(kv.first);
    return v;
}
int16_t TeamScore(int team) { return team == 0 || team == 1 ? g_round.teamScore[team] : 0; }
void AddTeamScore(int team, int n) {
    if ((team != 0 && team != 1) || !Host()) return;
    const int v = g_round.teamScore[team] + n;
    g_round.teamScore[team] = static_cast<int16_t>(v > 30000 ? 30000 : v < -30000 ? -30000 : v);
}
void AddPoints(int id, int n) {
    if (!Host()) return;
    auto it = g_parts.find(id);
    if (it != g_parts.end()) it->second.kills += n;
}
int PointsOf(int id) {
    auto it = g_parts.find(id);
    return it != g_parts.end() ? it->second.kills : 0;
}
void EndRoundNow(const std::string& why, uint8_t winnerTeam, int16_t winnerId) {
    if (!Host() || g_round.state != kMatch) return;
    g_round.winnerTeam = winnerTeam;
    g_round.winnerId = winnerId;
    FeedAll("Round over: " + why);
    SendTable();
    SetState(kResults, static_cast<uint32_t>(g_set.resultsSec * 1000));
    OnStateEnter(kResults, false);
}
FVector TeamBase(int team) { return team == 0 || team == 1 ? g_round.base[team] : FVector{}; }
uint32_t StateRemainingMs() { return Host() ? (g_stateEnd > GetTickCount() ? g_stateEnd - GetTickCount() : 0) : g_round.remainingMs; }
bool LocalDownNow() { return g_down; }
bool SpawnProtectedNow() { return GetTickCount() < g_protectUntil; }
const std::vector<std::vector<int>>& SpawnLinks() {
    (void)SpawnNodes();  // builds both when the level changed
    return g_nodeLinks;
}
uint32_t TeamColour(int team) { return team == 0 || team == 1 ? kTeamColour[team] : IM_COL32(220, 220, 220, 255); }
const char* TeamName(int team) { return team == 0 || team == 1 ? kTeamName[team] : "-"; }
void BannerLocal(const std::string& text, uint32_t ms) {
    g_localBanner = text;
    g_localBannerUntil = GetTickCount() + ms;
}
void* LocalPawnNow() { return ReadLocalPlayer().pawn; }
std::vector<PlayerPos> LiveBots() {
    std::vector<PlayerPos> v;
    if (!Host()) return v;
    for (auto& b : g_bots)
        if (b.actor && ActorLive(b.actor) && PawnHealth(b.actor) > 0.f) v.push_back(PlayerPos{b.id, ActorLocation(b.actor), b.actor});
    return v;
}
}  // namespace mi
bool ModesMachineOwned(void* actor) { return ActiveHere() && g_round.mode == kHackHold && HackHoldIsMachine(actor); }
bool ModesMachineMayHitBot(void* machine, int botId) { return NewModesMachineHitAllowed(machine, botId, true); }

bool ModesHordeHuntTarget(const FVector& from, FVector& at, void*& actor) {
    actor = nullptr;
    return ModesHorde() && HordeHuntTarget(from, at, actor);
}
void ModesExtraTags(std::vector<ModeTag>& out) {
    if (ActiveHere()) NewModesTags(out);
    if (ModesHorde()) {
        HordeMarkTags(out);
        return;
    }
    if (!ModesArena()) return;
    if (Host()) {
        for (auto& b : g_bots)
            if (b.actor && ActorLive(b.actor) && PawnHealth(b.actor) > 0.f) {
                FVector at = ActorLocation(b.actor);
                at.Z += 90.f;
                out.push_back(ModeTag{at, b.name, b.team < 2 ? kTeamColour[b.team] : IM_COL32(220, 220, 220, 255)});
            }
        return;
    }
    for (auto& kv : g_botInfo) {
        if (!kv.second.alive) continue;
        void* a = RepFindByHostPath(kv.second.path);
        if (!a || !ActorLive(a) || PawnHealth(a) <= 0.f) continue;
        FVector at = ActorLocation(a);
        at.Z += 90.f;
        out.push_back(ModeTag{at, kv.second.name, kv.second.team < 2 ? kTeamColour[kv.second.team] : IM_COL32(220, 220, 220, 255)});
    }
}

// ---- commands -----------------------------------------------------------------------------------------------------------
namespace {
void SaveMenuChoices() {  // last menu choices only: nothing here starts a mode
    const std::wstring ini = ConfigPath();
    auto put = [&](const wchar_t* k, const std::string& v) {
        std::wstring w(v.begin(), v.end());
        WritePrivateProfileStringW(L"Match", k, w.c_str(), ini.c_str());
    };
    put(L"LastMap", g_set.map);
    put(L"LastMode", kModeName[g_set.mode]);
    put(L"Bots", std::to_string(g_set.bots));
    put(L"KillLimit", std::to_string(g_set.killLimit));
    put(L"TimeLimit", std::to_string(g_set.timeLimitMin));
}
void LoadSettings() {
    const std::wstring ini = ConfigPath();
    wchar_t buf[128];
    GetPrivateProfileStringW(L"Match", L"LastMap", L"Ghetto", buf, 128, ini.c_str());
    g_set.map.clear();
    for (wchar_t* p = buf; *p; ++p) g_set.map += static_cast<char>(*p);
    GetPrivateProfileStringW(L"Match", L"LastMode", L"tdm", buf, 128, ini.c_str());
    for (int m = 1; m < kModes; ++m) {
        if (_wcsicmp(buf, std::wstring(kModeName[m], kModeName[m] + strlen(kModeName[m])).c_str())) continue;
        if (ModeOffered(static_cast<uint8_t>(m), kClassicModesOnly)) g_set.mode = m;
        else Log("modes: coop.ini [Match] LastMode=%s is not in this release: %s instead", kModeName[m], kModeName[g_set.mode]);
    }
    g_set.bots = static_cast<int>(GetPrivateProfileIntW(L"Match", L"Bots", -1, ini.c_str()));
    g_set.killLimit = static_cast<int>(GetPrivateProfileIntW(L"Match", L"KillLimit", 20, ini.c_str()));
    g_set.timeLimitMin = static_cast<int>(GetPrivateProfileIntW(L"Match", L"TimeLimit", 10, ini.c_str()));
    g_set.hp = static_cast<int>(GetPrivateProfileIntW(L"Match", L"Health", 250, ini.c_str()));
    g_set.hordeHp = static_cast<int>(GetPrivateProfileIntW(L"Match", L"HordeHealth", 100, ini.c_str()));
    g_set.warmupSec = static_cast<int>(GetPrivateProfileIntW(L"Match", L"WarmupSeconds", 6, ini.c_str()));
    g_set.hordeIntermission = static_cast<int>(GetPrivateProfileIntW(L"Match", L"HordeIntermission", 25, ini.c_str()));
    auto hi = [&](const wchar_t* k, int def, int lo, int hiV) {
        int v = static_cast<int>(GetPrivateProfileIntW(L"Horde", k, def, ini.c_str()));
        return v < lo ? lo : v > hiV ? hiV : v;
    };
    const int stuck = hi(L"StuckEnemySeconds", 40, 0, 3600);
    g_set.stuckMs = stuck > 0 && stuck < 20 ? 20000 : stuck * 1000;
    g_set.stuckRescues = hi(L"StuckRescues", 2, 0, 10);
    g_set.rescueForced = hi(L"RescueForcedEnemy", 1, 0, 1) != 0;
    g_set.contactDist = static_cast<float>(hi(L"ContactDistance", 2000, 200, 5000));
    g_set.markLast = hi(L"MarkLastEnemies", 1, 0, 1) != 0;
    g_set.limits = MakePlayerLimits(static_cast<int>(GetPrivateProfileIntW(L"Coop", L"MaxPlayers", kDefaultCoopPlayers, ini.c_str())),
                                    static_cast<int>(GetPrivateProfileIntW(L"PvP", L"MaxPlayers", kDefaultPvpPlayers, ini.c_str())),
                                    static_cast<int>(GetPrivateProfileIntW(L"PvP", L"HordeMaxPlayers", kDefaultHordePlayers, ini.c_str())));
    Log("modes: player limits co-op %d, FFA/TDM %d, Horde %d", g_set.limits.coop, g_set.limits.pvp, g_set.limits.horde);
}
int ParseModeName(const char* s) {
    if (!_stricmp(s, "ffa") || !_stricmp(s, "dm")) return kFfa;
    if (!_stricmp(s, "tdm") || !_stricmp(s, "team")) return kTdm;
    if (!_stricmp(s, "horde")) return kHorde;
    if (!_stricmp(s, "hackhold") || !_stricmp(s, "hh")) return kHackHold;
    if (!_stricmp(s, "escort")) return kEscort;
    if (!_stricmp(s, "tug")) return kTug;
    if (!_stricmp(s, "juggernaut") || !_stricmp(s, "jugg")) return kJugg;
    if (!_stricmp(s, "infection") || !_stricmp(s, "infect")) return kInfect;
    if (!_stricmp(s, "off")) return kOff;
    return -1;
}
// A mode this build offers (ModeOffered: a classic-modes-only release leaves the newer ones out), else -1.
int ParseMode(const char* s) {
    const int m = ParseModeName(s);
    if (m > kOff && !ModeOffered(static_cast<uint8_t>(m), kClassicModesOnly)) {
        Log("modes: %s is not in this release (FFA, TDM and Horde only)", kModeName[m]);
        return -1;
    }
    return m;
}
}  // namespace

bool StartMatch(const std::string& map, int mode, std::string* why) {
    if (!Host()) {
        if (why) *why = "only the host starts a match";
        return false;
    }
    if (mode <= kOff || mode >= kModes) {
        if (why) *why = "no mode";
        return false;
    }
    if (!ModeOffered(static_cast<uint8_t>(mode), kClassicModesOnly)) {
        if (why) *why = std::string(kModeTitle[mode]) + " is not in this release";
        return false;
    }
    // Entry is the front end (12:14: "!match Entry horde" left both copies in the main menu).
    std::string lower = map;
    for (auto& c : lower) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    if (lower == "entry" || lower.find("menu") != std::string::npos || lower.find("frontend") != std::string::npos) {
        if (why) *why = map + " is the main menu, not a level";
        return false;
    }
    // A new mode needs every connected player's mod to know it (Hello caps, BS1 PvpModesCapsBlocker).
    if (const uint32_t need = ModeNeedsCaps(static_cast<uint8_t>(mode))) {
        const std::vector<uint8_t> old = PlayersLackingCaps(need);
        if (!old.empty()) {
            std::string names;
            for (uint8_t id : old) names += (names.empty() ? "" : ", ") + NameOf(id);
            if (why) *why = names + ": " + wire::MissingCapsText(need);
            Log("modes: %s refused: %s lack the mode (caps %08x)", kModeName[mode], names.c_str(), need);
            return false;
        }
    }
    if (g_round.mode != kOff) StopModeHost("a new match starts");
    g_set.map = map;
    g_set.mode = mode;
    SaveMenuChoices();
    g_pending = Pending{};
    g_pending.on = true;
    g_pending.map = map;
    g_pending.mode = mode;
    g_pending.since = GetTickCount();
    g_pending.fromLevel = ModeLevelKey();
    std::wstring cmd = L"open ";
    cmd += std::wstring(map.begin(), map.end());
    const bool ok = ExecConsole(cmd.c_str());
    Log("modes: match %s on %s: console 'open %s' -> %d", kModeName[mode], map.c_str(), map.c_str(), ok);
    if (!ok) {
        g_pending.on = false;
        if (why) *why = "the console refused 'open'";
        return false;
    }
    return true;
}

bool ModesCommand(const char* line) {
    if (HordeCommand(line)) return true;
    if (NewModesCommand(line)) return true;
    if (strncmp(line, "match", 5) == 0 && (line[5] == ' ' || !line[5])) {
        // !match <map> <mode> [bots N|auto] [kills N] [time MIN] [hp N] | !match stop | !match status
        char a[64] = {}, b[16] = {};
        sscanf_s(line + 5, "%63s %15s", a, 64u, b, 16u);
        if (!_stricmp(a, "stop")) {
            if (Host()) StopModeHost("stopped by the host");
            g_pending.on = false;
            return true;
        }
        if (!*a || !_stricmp(a, "status")) {
            Log("modes: status: mode %s state %s round %u map %s level %s (here %s) active %d, %u parts, %u bots, pending %d",
                kModeName[g_round.mode < kModes ? g_round.mode : 0], kStateName[g_round.state < kStates ? g_round.state : 0],
                g_round.roundId, g_round.map, g_matchLevel.c_str(), ModeLevelKey().c_str(), ActiveHere(),
                static_cast<unsigned>(g_parts.size()), static_cast<unsigned>(g_bots.size()), g_pending.on);
            for (auto& kv : g_parts)
                Log("modes: status:   %d %s team %u kills %d deaths %d%s%s", kv.first, kv.second.name.c_str(), kv.second.team,
                    kv.second.kills, kv.second.deaths, kv.second.present ? "" : " (away)", kv.second.down ? " (down)" : "");
            for (auto& kv : g_botInfo) {
                void* r = RepFindByHostPath(kv.second.path);
                Log("modes: status:   bot %d %s team %u host %s -> here %s protecting %d", kv.first, kv.second.name.c_str(),
                    kv.second.team, kv.second.path.c_str(), r ? ObjectPath(r).c_str() : "-", r ? GetBoolProp(r, "bProtectingPlayer") : -1);
            }
            return true;
        }
        const int mode = ParseMode(b);
        if (mode < 0) {
            Log("modes: usage: !match <map> <%s> [bots N|auto] [kills N] [time MIN] [hp N]",
                kClassicModesOnly ? "ffa|tdm|horde" : "ffa|tdm|horde|hackhold|escort|tug|jugg|infect");
            return true;
        }
        const char* p = line + 5;
        for (const char* k : {"bots ", "kills ", "time ", "hp "}) {
            const char* at = strstr(p, k);
            if (!at) continue;
            const char* v = at + strlen(k);
            if (!strcmp(k, "bots ")) g_set.bots = !_strnicmp(v, "auto", 4) ? -1 : atoi(v);
            if (!strcmp(k, "kills ")) g_set.killLimit = atoi(v);
            if (!strcmp(k, "time ")) g_set.timeLimitMin = atoi(v);
            if (!strcmp(k, "hp ")) g_set.hp = atoi(v) > 0 ? atoi(v) : 250;
        }
        std::string why;
        if (!StartMatch(a, mode, &why)) Log("modes: match not started: %s", why.c_str());
        return true;
    }
    if (strncmp(line, "round ", 6) == 0) {  // !round start|results (host, tests)
        if (!Host() || g_round.mode == kOff) return true;
        if (!strcmp(line + 6, "start") && g_round.state == kWarmup) g_stateEnd = GetTickCount(), g_warmupReadyMs = 1;
        if (!strcmp(line + 6, "results") && g_round.state == kMatch) {  // as if the time ran out (leader wins)
            g_stateEnd = GetTickCount();
            if (BaseMode() == kHorde) {
                FeedAll("Round over");
                SetState(kResults, static_cast<uint32_t>(g_set.resultsSec * 1000));
                OnStateEnter(kResults, false);
            } else {
                CheckLimits();
            }
        }
        return true;
    }
    if (strncmp(line, "bots ", 5) == 0) {  // !bots N|auto
        g_set.bots = !strcmp(line + 5, "auto") ? -1 : atoi(line + 5);
        Log("modes: bots -> %d", g_set.bots);
        return true;
    }
    if (strcmp(line, "sanitize") == 0) {  // !sanitize: the pre-save reference sweep, on demand (tests)
        Log("sanitize: on demand -> %d", SanitizeDanglingRefs(CurrentMapName().c_str()));
        return true;
    }
    if (strncmp(line, "mdmg ", 5) == 0) {  // !mdmg <stimuli> [head]: table check
        FNameValue none{};
        bool h = false;
        Log("modes: table %s -> %.0f", line + 5, ModesDamage(line + 5, none, none, false, 0.f, &h));
        return true;
    }
    if (strncmp(line, "phit ", 5) == 0) {  // !phit <id> <stimuli> [bone]
        int id = -1;
        char st[64] = {}, bone[64] = {};
        sscanf_s(line + 5, "%d %63s %63[^\n]", &id, st, 64u, bone, 64u);
        DebugHitBody(id, st, bone);
        return true;
    }
    if (strcmp(line, "mspawn") == 0) {  // !mspawn: a mode respawn now (test)
        RespawnLocal(false);
        return true;
    }
    return false;
}

void StartModes() {
    LoadSettings();
    StartHorde();
    NewModesStart();
    RegisterMsgHandler(kMsgRound, &OnRound);
    RegisterMsgHandler(kMsgTable, &OnTable);
    RegisterMsgHandler(kMsgDeath, &OnDeathMsg);
    RegisterMsgHandler(kMsgFeed, &OnFeed);
    RegisterMsgHandler(kMsgBotPath, &OnBotPath);
    RegisterMsgHandler(kMsgRevive, &OnRevive);
    Log("modes: ready (last choice %s on %s; nothing starts until !match / the menu)", kModeName[g_set.mode], g_set.map.c_str());
}

// Protector Trials maps (RedlightChurch and the other DLC arenas) keep their own trial scripts: the trial ADAM goal ends the
// match and shows TRIAL RESULTS with stars and grades (RedlightChurch Horde 12-27 21:1x, on g1 at 955 ADAM). While a mode
// runs on the map, every copy switches those actions off (Action.bIsEnabled): match end, ADAM goal scoring, multipliers,
// the finished test. Put back when the mode ends on the same level. No trial result, star or grade can be reached.
namespace {
std::vector<void*> g_trialsOff;
std::string g_trialsLevel;
void TrialsActionsOff(bool on) {
    const std::string key = ModeLevelKey();
    if (on && g_trialsLevel == key) return;
    if (!g_trialsOff.empty() && g_trialsLevel == key && !on) {
        int n = 0;
        for (void* a : g_trialsOff)
            if (ObjectInGObjects(a) && SetBoolProp(a, "bIsEnabled", true)) ++n;
        Log("modes: Trials actions back on (%d)", n);
    }
    g_trialsOff.clear();
    g_trialsLevel.clear();
    if (!on) return;
    g_trialsLevel = key;
    for (const char* cls : {"ActionEndTrialMatch", "ActionTestIfFinishedTrials", "ActionGrantTrialsADAM", "ActionSetTrialsMultiplier"})
        for (void* a : FindObjectsOfClass(cls, "", 200))
            if (GetBoolProp(a, "bIsEnabled") == 1 && SetBoolProp(a, "bIsEnabled", false)) g_trialsOff.push_back(a);
    if (!g_trialsOff.empty()) Log("modes: %u Trials actions off on %s (no trial end, results, stars or grades in a mode)",
                                  static_cast<unsigned>(g_trialsOff.size()), CurrentMapName().c_str());
}
}  // namespace

namespace {
// The host's join limit for the mode it is in (or is starting).
int HostJoinLimit() {
    const int m = ModeBase(static_cast<uint8_t>(g_round.mode != kOff ? g_round.mode : g_pending.on ? g_pending.mode : kOff));
    const SessionKind k = m == kFfa ? SessionKind::Ffa : m == kTdm ? SessionKind::Tdm : m == kHorde ? SessionKind::Horde : SessionKind::Coop;
    return PlayerLimitFor(k, g_set.limits);
}
}  // namespace
void ModesListingRules(int* killLimit, int* timeLimitMin) {
    if (killLimit) *killLimit = BaseMode() == kHorde ? 0 : g_set.killLimit;
    if (timeLimitMin) *timeLimitMin = BaseMode() == kHorde ? 0 : g_set.timeLimitMin;
}
void UpdateModes(float dt) {
    PumpRemovals();  // first: the frame start, before any mode code
    if (Host()) {
        const int lim = HostJoinLimit();
        static int said = 0;
        if (lim != said) Log("modes: join limit %d players", lim), said = lim;
        SetJoinLimit(lim);
        // A joiner without the running (or starting) mode is refused with "update ... to play <mode>".
        SetJoinRequiredCaps(ModeNeedsCaps(static_cast<uint8_t>(g_round.mode != kOff ? g_round.mode : g_pending.on ? g_pending.mode : kOff)));
    }
    if (Host()) HostTick(dt);
    {
        static DWORD lastTrials = 0;
        const bool active = ActiveHere() && ReadLocalPlayer().pawn;
        if (active && GetTickCount() - lastTrials > 1000) lastTrials = GetTickCount(), TrialsActionsOff(true);
        else if (!active && !g_trialsLevel.empty()) TrialsActionsOff(false);
    }
    if (!Host() && g_round.mode != kOff && GetTickCount() - g_roundRecvMs > 6000) {  // host gone or stopped
        Log("modes: no round message for 6 s: mode off here");
        g_round.mode = kOff;
        g_round.state = kIdle;
        g_botInfo.clear();
        HordeEnd();
    }
    if (ActiveHere()) {
        LocalTick();
    } else {
        g_modeActiveHere = false;  // story: training boxes as usual
        g_down = false;
    }
    UpdateFriendFlags();
    ShopGameTick();
    PublishHud();
}

// ---- render thread: HUD, menu section -------------------------------------------------------------------------------------
void DrawModesHud() {
    Hud h;
    {
        std::lock_guard<std::mutex> l(g_hudMu);
        h = g_hud;
    }
    if (!h.on) return;
    ImGuiIO& io = ImGui::GetIO();
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const float px = io.DisplaySize.y >= 700.f ? 20.f : 16.f;
    auto centred = [&](float y, const std::string& t, uint32_t col, float size) {
        const ImVec2 sz = ImGui::GetFont()->CalcTextSizeA(size, FLT_MAX, 0.f, t.c_str());
        const ImVec2 p((io.DisplaySize.x - sz.x) * 0.5f, y);
        dl->AddRectFilled(ImVec2(p.x - 6, p.y - 2), ImVec2(p.x + sz.x + 6, p.y + sz.y + 2), IM_COL32(0, 0, 0, 150), 4.f);
        dl->AddText(ImGui::GetFont(), size, p, col, t.c_str());
        return sz.y + 6.f;
    };
    char top[160];
    const unsigned secs = h.remainingMs / 1000;
    if (h.mode == kTdm)
        snprintf(top, sizeof(top), "TEAM DEATHMATCH   Red %d : %d Blue   %u:%02u   you: %s", h.teamScore[0], h.teamScore[1], secs / 60,
                 secs % 60, h.myTeam < 2 ? kTeamName[h.myTeam] : "-");
    else if (h.mode == kFfa)
        snprintf(top, sizeof(top), "FREE-FOR-ALL   %d kills / %d deaths   %u:%02u", h.myKills, h.myDeaths, secs / 60, secs % 60);
    else
        snprintf(top, sizeof(top), "HORDE   wave %d   enemies %d   ADAM %d", h.wave, h.enemiesLeft, h.adam);
    if (!h.top.empty())
        snprintf(top, sizeof(top), ModeBase(h.mode) == kHorde ? "%s" : "%s   %u:%02u", h.top.c_str(), secs / 60, secs % 60);
    float y = 8.f;
    y += centred(y, top, IM_COL32(255, 235, 160, 255), px);
    for (const std::string& line : h.lines) y += centred(y, line, IM_COL32(230, 230, 255, 255), px * 0.9f);
    if (h.state == kWarmup) y += centred(y, "Warmup: waiting for players", IM_COL32(200, 200, 200, 255), px);
    if (h.state == kCountdown) y += centred(y, "Starting in " + std::to_string(secs + 1), IM_COL32(255, 255, 255, 255), px * 1.4f);
    if (h.mode == kHorde && h.intermissionMs > 0 && h.state == kMatch)
        y += centred(y, "Next wave in " + std::to_string(h.intermissionMs / 1000 + 1) + " s" + (h.shopOpenable ? "   [B] ADAM shop" : ""),
                     IM_COL32(160, 255, 160, 255), px);
    if (h.down) y += centred(y, "DOWN: you are back when the wave is cleared", IM_COL32(255, 110, 100, 255), px);
    if (!h.killedBy.empty()) y += centred(y, h.killedBy, IM_COL32(255, 110, 100, 255), px * 1.2f);
    if (h.protectedNow && h.state == kMatch) y += centred(y, "spawn protection", IM_COL32(160, 200, 255, 255), px * 0.85f);
    if (h.state == kResults || GetAsyncKeyState(VK_TAB) < 0) {
        if (!h.banner.empty()) y += centred(y + 20.f, h.banner, IM_COL32(255, 255, 255, 255), px * 1.6f) + 20.f;
        // Up to 12 rows in one column; more (16 players + bots) in side-by-side columns (player_cap.h).
        const BoardLayout lay = ScoreboardLayout(static_cast<int>(h.board.size()), 12);
        if (lay.columns <= 1) {
            for (const std::string& line : h.board) y += centred(y, line, IM_COL32(230, 230, 230, 255), px * 0.9f);
        } else {
            const float size = px * 0.85f;
            float colW = 0.f, rowH = 0.f;
            for (const std::string& line : h.board) {
                const ImVec2 sz = ImGui::GetFont()->CalcTextSizeA(size, FLT_MAX, 0.f, line.c_str());
                colW = (std::max)(colW, sz.x), rowH = (std::max)(rowH, sz.y);
            }
            const float gap = 24.f, total = lay.columns * colW + (lay.columns - 1) * gap;
            const float x0 = (std::max)(4.f, (io.DisplaySize.x - total) * 0.5f);
            for (size_t i = 0; i < h.board.size(); ++i) {
                const int c = static_cast<int>(i) / lay.rowsPerColumn, r = static_cast<int>(i) % lay.rowsPerColumn;
                const ImVec2 p(x0 + c * (colW + gap), y + r * (rowH + 6.f));
                dl->AddRectFilled(ImVec2(p.x - 6, p.y - 2), ImVec2(p.x + colW + 6, p.y + rowH + 2), IM_COL32(0, 0, 0, 150), 4.f);
                dl->AddText(ImGui::GetFont(), size, p, IM_COL32(230, 230, 230, 255), h.board[i].c_str());
            }
        }
    }
}

namespace {
const char* const kMaps[] = {"Ghetto", "Education", "Redlight", "Gulag", "Gallery", "Minerva_A", "Minerva_B", "Minerva_C",
                             "Abyss", "Eden", "WelcomeBack", "GhettoMarket", "RedlightChurch", "GalleryCarousel", "Prelude-2",
                             "PreludePool", "Eden_CellBlock", "WelcomeBackMaintenance"};
int g_menuMap = 0, g_menuMode = 1, g_menuBots = -1, g_menuKills = 20, g_menuTime = 10;
bool g_menuFilled = false;
std::mutex g_menuMu;
bool g_menuStart = false, g_menuStop = false;
}  // namespace
void DrawModesMenuSection() {
    if (!g_menuFilled) {
        g_menuFilled = true;
        for (int i = 0; i < static_cast<int>(sizeof(kMaps) / sizeof(kMaps[0])); ++i)
            if (IEq(kMaps[i], g_set.map)) g_menuMap = i;
        g_menuMode = g_set.mode - 1;
        g_menuBots = g_set.bots;
        g_menuKills = g_set.killLimit;
        g_menuTime = g_set.timeLimitMin;
    }
    ImGui::Separator();
    ImGui::Text(kClassicModesOnly ? "Match (TDM / FFA / Horde)" : "Match (TDM / FFA / Horde / new modes)");
    if (!Host()) {
        ImGui::TextDisabled("The host starts matches. Now: %s", g_round.mode != kOff ? kModeTitle[g_round.mode] : "story co-op");
        return;
    }
    ImGui::Combo("Map", &g_menuMap, kMaps, static_cast<int>(sizeof(kMaps) / sizeof(kMaps[0])));
    const char* modes[] = {"Free-for-all", "Team Deathmatch", "Horde", "Hack and Hold", "Little Sister Escort",
                           "Tug of War", "Big Daddy Juggernaut", "Infection"};
    const int offered = kClassicModesOnly ? kHorde : kModes - 1;  // the classic modes come first in the list
    if (g_menuMode < 0 || g_menuMode >= offered) g_menuMode = 1;
    static bool listed = false;
    if (!listed) {
        listed = true;
        std::string names;
        for (int i = 0; i < offered; ++i) names += std::string(i ? ", " : "") + modes[i];
        Log("modes: the F10 match menu offers %s", names.c_str());
    }
    ImGui::Combo("Mode", &g_menuMode, modes, offered);
    const uint8_t menuBase = ModeBase(static_cast<uint8_t>(g_menuMode + 1));
    if (menuBase != kHorde) {
        if (g_menuMode + 1 != kJugg && g_menuMode + 1 != kInfect) ImGui::SliderInt("Bots (-1 auto)", &g_menuBots, -1, 8);
        ImGui::SliderInt("Kill limit", &g_menuKills, 0, 100);
        ImGui::SliderInt("Time (min)", &g_menuTime, 0, 60);
    }
    if (ImGui::Button("Start match", ImVec2(-1, 0))) {
        std::lock_guard<std::mutex> l(g_menuMu);
        g_menuStart = true;
    }
    if (g_round.mode != kOff && ImGui::Button("End match", ImVec2(-1, 0))) {
        std::lock_guard<std::mutex> l(g_menuMu);
        g_menuStop = true;
    }
    ImGui::TextDisabled("Opens a fresh copy of the map; story saves are not touched.");
}
// Game thread (from UpdateMenu): run the menu's start / stop.
void ModesMenuGameTick() {
    bool start, stop;
    {
        std::lock_guard<std::mutex> l(g_menuMu);
        start = g_menuStart;
        stop = g_menuStop;
        g_menuStart = g_menuStop = false;
    }
    if (stop) StopModeHost("ended from the menu");
    if (start) {
        g_set.bots = g_menuBots;
        g_set.killLimit = g_menuKills;
        g_set.timeLimitMin = g_menuTime;
        std::string why;
        if (!StartMatch(kMaps[g_menuMap], g_menuMode + 1, &why)) PostFeed("Match not started: " + why);
        else ToggleMenu();
    }
}
}  // namespace coop
