// Autopilot (testing aid), ported in reduced form from the BioShock 1 mod (BioShockCoop/src/autopilot.cpp):
// plays the campaign by itself so two local copies can run unattended and co-op sync can be checked.
//  - Leader (the host): goes to the game's current objective (the GPS / goal arrow destination), A* over the
//    level's navigation network, steering by input injection (ProcessMove newAccel) with a velocity fallback.
//  - Follower (a guest): follows the host's position; far away or stuck -> moved next to the host.
//  - Both: god mode, fight the nearest visible enemy, use usable objects at the goal / in the way, unstuck
//    tiers (jump, then a short move along the path, then a move to the next waypoint).
// Commands: !ap on|off|lead|follow|status|goal. Setting: coop.ini [Coop] Autopilot=0|1 (role from host/guest).
#include "autopilot.h"
#include "gamesync.h"
#include "input_isolation.h"
#include "world.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <queue>
#include <set>
#include <string>
#include <vector>

#include "combat.h"
#include "config.h"
#include "engine.h"
#include "triggers.h"
#include "log.h"
#include "modes.h"
#include "net.h"
#include "parity.h"
#include "world.h"
#include "puppets.h"
#include "scripthook.h"
#include "rep.h"

namespace coop {
extern bool g_vitaOffTest;  // combat.cpp
namespace mi { void GiveLoadout(bool horde); void TopUpAmmo(); void* SpawnAiAt(void* cls, const FVector& at, int yaw); void* FindClassByName(const char* name); }  // modes.cpp
static void CovTick();  // coverage test actions (below)
namespace {
bool g_ventHarvest = false;  // !ap ventharvest on: the vent prompt is answered with Harvest (TEST)
constexpr float kU2R = 3.14159265f / 32768.f;
constexpr float kR2U = 32768.f / 3.14159265f;
constexpr uint8_t kPhysWalking = 1, kPhysFalling = 2, kPhysSwimming = 3;

struct RawArray {
    void** data;
    int num, max;
};

bool g_on = false;
bool g_leader = true;
float g_now = 0.f;
std::string g_map;
// The level's object prefix. g_map is set only once the bot has run on this map; test commands sent with the bot off
// (round 21: !ap keypad on PTRL0, "map ," in the status line) found no level script with an empty one.
static std::string MapPre() { return (g_map.empty() ? CurrentMapName() : g_map) + "."; }

float Dist(const FVector& a, const FVector& b) {
    const float x = a.X - b.X, y = a.Y - b.Y, z = a.Z - b.Z;
    return sqrtf(x * x + y * y + z * z);
}
float Dist2D(const FVector& a, const FVector& b) {
    const float x = a.X - b.X, y = a.Y - b.Y;
    return sqrtf(x * x + y * y);
}
bool Finite(const FVector& v) { return std::isfinite(v.X) && std::isfinite(v.Y) && std::isfinite(v.Z) && fabsf(v.X) < 1e6f; }
std::string V3(const FVector& v) {
    char b[64];
    snprintf(b, sizeof(b), "(%.0f, %.0f, %.0f)", v.X, v.Y, v.Z);
    return b;
}
template <typename T>
bool ReadProp(const void* o, const char* n, T& out) {
    const int off = o ? FindPropertyOffset(o, n) : -1;
    if (off < 0) return false;
    __try {
        out = *reinterpret_cast<const T*>(static_cast<const uint8_t*>(o) + off);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
template <typename T> struct PropTypes;
template <> struct PropTypes<float> { static constexpr const char* v = "FloatProperty"; };
template <> struct PropTypes<int> { static constexpr const char* v = "IntProperty"; };
template <> struct PropTypes<FVector> { static constexpr const char* v = "StructProperty"; };
template <> struct PropTypes<FRotator> { static constexpr const char* v = "StructProperty"; };
template <> struct PropTypes<void*> { static constexpr const char* v = "ObjectProperty"; };
template <typename T>
bool WriteProp(void* o, const char* n, const T& v) {
    const int off = o ? CheckedPropOffset(o, n, PropTypes<T>::v, sizeof(T)) : -1;
    if (off < 0) return false;
    *reinterpret_cast<T*>(static_cast<uint8_t*>(o) + off) = v;
    return true;
}
int CopyPtrs(void** src, int n, void** dst) {
    __try {
        for (int i = 0; i < n; ++i) dst[i] = src[i];
        return n;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}
std::vector<void*> ObjArray(const void* o, const char* n) {
    std::vector<void*> out;
    RawArray a{};
    if (!ReadProp(o, n, a) || !a.data || a.num <= 0 || a.num > 100000) return out;
    std::vector<void*> tmp(static_cast<size_t>(a.num));
    const int got = CopyPtrs(a.data, a.num, tmp.data());
    for (int i = 0; i < got; ++i)
        if (tmp[i]) out.push_back(tmp[i]);
    return out;
}
int IntProp(const void* o, const char* n, int def) {
    int v = def;
    return ReadProp(o, n, v) ? v : def;
}
float FloatProp(const void* o, const char* n, float def) {
    float v = def;
    return ReadProp(o, n, v) ? v : def;
}
float g_elevatorUsedAt = -1e9f;  // an ElevatorButton was pressed: stand still on the car for a while
void* g_zapTarget = nullptr;  // a reactive thing Use did nothing to: Electro Bolt it (as the player would)
float g_zapSince = -1e9f;
std::set<void*> g_keypadDone;  // keypads whose code the bot entered (no longer a goal)
void* g_goalScript = nullptr;  // the current script goal's script (QuestTarget.script)
// Object-keyed memory is dropped at every map change or load (also a reload of the same map): the actors are new and a
// freed address can come back as another actor (BS1 10b4969: stale caches after LOADGAME made the bots stand still).
template <class C> void ForgetOnLoad(C& c, unsigned& seen) {
    if (seen != EngineCacheGen()) c.clear(), seen = EngineCacheGen();
}
bool IsLiveEnemy(void* a);

// ---- navigation graph ----------------------------------------------------------------------------------
struct Node {
    void* a;
    FVector p;
    std::vector<std::pair<int, float>> e;
};
std::vector<Node> g_nodes;
std::map<void*, int> g_nodeIdx;
std::map<std::pair<int, int>, float> g_edgePenalty;
std::vector<int> g_lastIds;  // node ids of the last A* path

void BuildGraph(const LocalPlayer& p) {
    g_nodes.clear();
    g_nodeIdx.clear();
    g_edgePenalty.clear();
    std::vector<void*> navs;
    const char* src = "LevelInfo.NavigationPointList";
    if (void* li = GetObjectProp(p.pawn, "Level")) {
        for (void* n = GetObjectProp(li, "NavigationPointList"); n && navs.size() < 60000; n = GetObjectProp(n, "nextNavigationPoint"))
            navs.push_back(n);
    }
    if (navs.size() < 20) {
        navs.clear();
        src = "object scan";
        const std::string pre = MapPre();
        for (void* a : FindObjectsOfClass("NavigationPoint", "", 60000))
            if (ObjectPath(a).compare(0, pre.size(), pre) == 0) navs.push_back(a);
    }
    for (void* a : navs) {
        if (g_nodeIdx.count(a)) continue;
        const std::string c = ClassName(a);
        if (c.find("Ceiling") != std::string::npos || c.find("Flying") != std::string::npos || c.find("Teleport") != std::string::npos)
            continue;
        Node n{a, ActorLocation(a), {}};
        if (!Finite(n.p)) continue;
        g_nodeIdx[a] = static_cast<int>(g_nodes.size());
        g_nodes.push_back(n);
    }
    size_t edges = 0;
    for (auto& n : g_nodes) {
        for (void* spec : ObjArray(n.a, "PathList")) {
            void* end = GetObjectProp(spec, "End");
            auto it = end ? g_nodeIdx.find(end) : g_nodeIdx.end();
            if (it == g_nodeIdx.end()) continue;
            float d = static_cast<float>(IntProp(spec, "Distance", 0));
            if (d <= 0.f || d > 100000.f) d = Dist(n.p, g_nodes[it->second].p);
            n.e.push_back({it->second, d});
            ++edges;
        }
    }
    g_keypadDone.clear();
    g_goalScript = nullptr;
    Log("ap: nav graph for %s: %u nodes, %u edges (from %s)", g_map.c_str(), static_cast<unsigned>(g_nodes.size()),
        static_cast<unsigned>(edges), src);
}

std::vector<int> NearestNodes(const FVector& at, size_t k, float maxDist, float maxDz) {
    std::vector<std::pair<float, int>> d;
    for (int i = 0; i < static_cast<int>(g_nodes.size()); ++i) {
        if (fabsf(g_nodes[i].p.Z - at.Z) > maxDz) continue;
        const float dd = Dist(g_nodes[i].p, at);
        if (dd <= maxDist) d.push_back({dd, i});
    }
    std::sort(d.begin(), d.end());
    std::vector<int> out;
    for (size_t i = 0; i < d.size() && out.size() < k; ++i) out.push_back(d[i].second);
    return out;
}

bool AStar(const FVector& from, const FVector& goal, std::vector<FVector>& path) {
    path.clear();
    if (g_nodes.empty()) return false;
    std::vector<int> starts = NearestNodes(from, 3, 1500.f, 200.f);
    if (starts.empty()) starts = NearestNodes(from, 2, 3000.f, 500.f);
    std::vector<int> ends = NearestNodes(goal, 4, 1500.f, 200.f);
    if (ends.empty()) ends = NearestNodes(goal, 3, 4000.f, 100000.f);
    if (starts.empty() || ends.empty()) return false;
    const std::set<int> goals(ends.begin(), ends.end());
    const size_t n = g_nodes.size();
    std::vector<float> g(n, 1e30f);
    std::vector<int> prev(n, -1);
    std::vector<char> closed(n, 0);
    using QE = std::pair<float, int>;
    std::priority_queue<QE, std::vector<QE>, std::greater<QE>> open;
    for (int s : starts) {
        g[s] = Dist(from, g_nodes[s].p);
        open.push({g[s] + Dist(g_nodes[s].p, goal), s});
    }
    int found = -1, expanded = 0;
    while (!open.empty() && expanded < 200000) {
        const int cur = open.top().second;
        open.pop();
        if (closed[cur]) continue;
        closed[cur] = 1;
        ++expanded;
        if (goals.count(cur)) {
            found = cur;
            break;
        }
        for (auto& [nx, w] : g_nodes[cur].e) {
            if (closed[nx]) continue;
            const float up = g_nodes[nx].p.Z - g_nodes[cur].p.Z;
            if (up > 140.f && up > Dist2D(g_nodes[nx].p, g_nodes[cur].p) * 0.8f) continue;  // shafts, ledges overhead
            float cost = w;
            auto ep = g_edgePenalty.find({cur, nx});
            if (ep != g_edgePenalty.end()) cost += ep->second;
            if (g[cur] + cost < g[nx]) {
                g[nx] = g[cur] + cost;
                prev[nx] = cur;
                open.push({g[nx] + Dist(g_nodes[nx].p, goal), nx});
            }
        }
    }
    // No route to it (WelcomeBack: the start airlock to the ticket window, 23000 uu, the graph is in pieces where
    // doors and lifts are): as near as the graph goes, the reached node closest to the goal, if that is real progress.
    bool partial = false;
    if (found < 0) {
        float best = 1e30f;
        for (size_t i = 0; i < n; ++i)
            if (closed[i] && Dist(g_nodes[i].p, goal) < best) best = Dist(g_nodes[i].p, goal), found = static_cast<int>(i);
        if (found < 0 || Dist(from, goal) - best < 500.f) return false;
        partial = true;
        static float saidAt = -1e9f;
        if (g_now - saidAt > 30.f) saidAt = g_now, Log("ap: no route to %s: going as near as the graph goes, %s (%.0f uu from it)",
                                                       V3(goal).c_str(), V3(g_nodes[found].p).c_str(), best);
    }
    std::vector<int> ids;
    for (int c = found; c >= 0; c = prev[c]) ids.push_back(c);
    std::reverse(ids.begin(), ids.end());
    for (int i : ids) path.push_back(g_nodes[i].p);
    if (!partial) path.push_back(goal);
    g_lastIds = ids;
    return true;
}

// ---- steering ------------------------------------------------------------------------------------------
void* g_localPc = nullptr;
bool g_wantAccel = false;
FVector g_accel{};
float g_pmSeenAt = -1e9f;
std::map<void*, int> g_pmFuncs;

bool OnProcessMove(void* self, void* func, void* parms) {
    if (!g_on || self != g_localPc || !parms) return false;
    auto it = g_pmFuncs.find(func);
    if (it == g_pmFuncs.end() || it->second < 0) return false;
    g_pmSeenAt = g_now;
    if (!g_wantAccel) return false;
    *reinterpret_cast<FVector*>(static_cast<uint8_t*>(parms) + it->second) = g_accel;
    // Hold the forward axis as a key press does (speed follows the axis, BS1 finding).
    WriteProp(self, "aBaseY", 1200.f);
    WriteProp(self, "aForward", 1200.f);
    return false;
}

void HookProcessMove(const LocalPlayer& p) {
    g_localPc = p.controller;
    if (!EnsureScriptHook()) return;
    void* f = FindFunctionObject(p.controller, L"ProcessMove");
    if (!f || g_pmFuncs.count(f)) return;
    int off = FunctionParamOffset(p.controller, L"ProcessMove", "newAccel");
    if (off < 0) off = FunctionParamOffset(p.controller, L"ProcessMove", "NewAccel");
    g_pmFuncs[f] = off;
    if (off >= 0) HookScriptFunction(f, &OnProcessMove);
    Log("ap: input injection on %s.ProcessMove (newAccel at +%d)", ObjectPath(f).c_str(), off);
}

void Face(const LocalPlayer& p, const FVector& to, bool pitch) {
    const float dx = to.X - p.location.X, dy = to.Y - p.location.Y, dz = to.Z - (p.location.Z + 50.f);
    FRotator r{0, static_cast<int32_t>(atan2f(dy, dx) * kR2U) & 0xFFFF, 0};
    if (pitch) r.Pitch = static_cast<int32_t>(atan2f(dz, (std::max)(1.f, sqrtf(dx * dx + dy * dy))) * kR2U) & 0xFFFF;
    SetActorRotation(p.controller, r);
    SetActorRotation(p.pawn, FRotator{0, r.Yaw, 0});
}

void Steer(const LocalPlayer& p, const FVector& to, bool face) {
    const float dx = to.X - p.location.X, dy = to.Y - p.location.Y;
    const float len = sqrtf(dx * dx + dy * dy);
    if (len < 1.f) return;
    if (face) Face(p, to, false);
    g_accel = FVector{dx / len * 2048.f, dy / len * 2048.f, 0.f};
    g_wantAccel = true;
    if (g_now - g_pmSeenAt < 0.5f) return;  // the controller's own move code walks
    if (p.physics != kPhysWalking && p.physics != kPhysSwimming && p.physics != kPhysFalling) return;
    FVector v = p.velocity;
    v.X = dx / len * 400.f;
    v.Y = dy / len * 400.f;
    WriteProp(p.pawn, "Velocity", v);
}

// ---- objective -----------------------------------------------------------------------------------------
// Guest gate test (2026-12-25, the user: "if a door needs unlocking or an activity completed, that activity needs to be
// completable by not just the host"): !ap gate on, on a guest, makes it lead the quest goals itself (the host's quests,
// synced to it) with its own uses, keypad codes, hacks and casts, so the host and the others must take the result from
// it. Travel may teleport; the quest-completing cheats stay host-only, so a gate is never skipped in this test.
static bool g_gateTest = false;
static bool LeadsGoals() { return IsHost() || g_gateTest; }

struct Goal {
    bool valid = false;
    FVector loc{};
    void* actor = nullptr;
    std::string name;
};

// The active quest's arrow target by name (QuestManager.ActiveQuest.ArrowActor), for objectives without the GPS set
// (10:01 Education EDU_GetLittleSister: GPSDestinationSet 0 for minutes, host stood still).
void* QuestArrowActor(const LocalPlayer& p, std::string& qname) {
    void* qm = GetObjectProp(p.pawn, "QuestManager");
    void* q = qm ? GetObjectProp(qm, "ActiveQuest") : nullptr;
    if (!q) return nullptr;
    qname = ObjectName(q);
    FNameValue n{};
    if (!ReadProp(q, "ArrowActor", n)) return nullptr;
    std::string want = NameEntryText(n);
    if (want.empty()) return nullptr;
    if (n.number > 0) want += "_" + std::to_string(n.number - 1);
    static std::string cachedName;
    static void* cached = nullptr;
    if (want == cachedName && cached && ActorLive(cached)) return cached;
    // A miss is retried every 2 s, not every frame (the Actor scan over ~55k objects cost the host most of its frames).
    static float missAt = -1e9f;
    if (want == cachedName && !cached && g_now - missAt < 2.f) return nullptr;
    missAt = g_now;
    cachedName = want;
    cached = nullptr;
    const std::string pre = MapPre();
    for (void* a : FindObjectsOfClass("Actor", want.c_str(), 64))
        if (_stricmp(ObjectName(a).c_str(), want.c_str()) == 0 && ObjectPath(a).compare(0, pre.size(), pre) == 0 && ActorLive(a)) {
            cached = a;
            break;
        }
    static std::string said;
    if (said != qname + want) {
        said = qname + want;
        Log("ap: quest %s arrow -> %s (%s)", qname.c_str(), want.c_str(), cached ? ObjectPath(cached).c_str() : "not found");
    }
    return cached;
}

Goal ReadGoal(const LocalPlayer& p) {
    Goal g;
    if (GetBoolProp(p.pawn, "GPSDestinationSet") == 1) {
        g.actor = GetObjectProp(p.pawn, "GPSDestinationActor");
        if (g.actor) g.loc = ActorLocation(g.actor);
        else ReadProp(p.pawn, "GPSDestination", g.loc);
        g.valid = Finite(g.loc) && !(g.loc.X == 0.f && g.loc.Y == 0.f && g.loc.Z == 0.f);
        g.name = g.actor ? ObjectPath(g.actor) : "GPSDestination " + V3(g.loc);
    }
    if (!g.valid) {
        std::string qn;
        if (void* a = QuestArrowActor(p, qn)) {
            g.actor = a;
            g.loc = ActorLocation(a);
            g.valid = Finite(g.loc);
            g.name = qn + " -> " + ObjectPath(a);
        }
    }
    return g;
}

// ---- quest targets from the level's own scripts -----------------------------------------------------------
// RedLight's quests have no arrow and no GPS (23:25, 23:27: RL_GoToTheChurch and RL_EnterDionysusPark were explored for
// 150 s and then cheat-completed). The level itself says where a quest is done: an ActionCompleteQuest (or
// ActionCompleteQuestObjective) whose QuestName is the quest or its parent sits in a Script, and that Script's TriggeredBy
// actors fire it: a trigger volume to walk into, an enemy whose death fires it, a button to use. A Script in that list
// is followed one more step. kQuestTargets adds per-level targets by actor name or location where the scripts say
// nothing useful (they come first).
// Main-line quest order per level (leaves only: parents like GTO_ResearchBrutes stay "not completed"). Used to start the
// next step when none is active (CHEAT), and to find where a step with no completion of its own ends: where the next
// one starts.
std::string ActiveQuestName(const LocalPlayer& p) {
    void* qm = p.pawn ? GetObjectProp(p.pawn, "QuestManager") : nullptr;
    void* q = qm ? GetObjectProp(qm, "ActiveQuest") : nullptr;
    return q ? ObjectName(q) : std::string();
}
// Pass 2 (2026-12-25): the keypad cheat entered the Ghetto clinic code at 10:33:37, during GTO_GetCamera1, before the
// code log was picked up (GetCamera -> 2 on ClinicCodeLog01, -> 3 on the PlayerGotCode_VT look). The code counts as
// found once the level's "find the code" steps are behind; only then is it entered without the screen.
static bool KeypadCodeKnown(const LocalPlayer& p) {
    static const char* kFindCode[] = {"GTO_GetCamera", "GTO_GetCamera1", "GTO_GetCamera2", "RL_FindTheCode", "RL_GetTheDoorCode",
                                      "RL_GetTheDoorCode2", "GUL_Lockin_FindCodeMessage1", "GUL_Lockin_FindCodeMessage2",
                                      "GUL_Lockin_CodeHalf1", "GUL_Lockin_CodeHalf2", "GUL_FindKeycode"};
    const std::string q = ActiveQuestName(p);
    for (const char* k : kFindCode) if (q == k) return false;
    return true;
}
static const char* kMainLine[] = {  // leaves only (parents like GTO_ResearchBrutes stay "not completed")
                                  // Education (Ryan Amusements), from its quest actions (pass 2, 2026-12-25): the ticket, the
                                  // park gate, the first Little Sister (Big Daddy, adopt, two gathers, the vent), the
                                  // Gatherer's Garden (Incinerate), the Big Sister, the door ice, the lockdown switch, the train.
                                  "EDU_GetTicket", "EDU_GetIntoPark", "EDU_GetLittleSister", "EDU_KillBigDaddy",
                                  "EDU_PickUpLittleSister", "EDU_GatherFromBodies", "EDU_GetToTheVent", "EDU_HarvestOrSave",
                                  "EDU_PurchaseIncinerate", "EDU_KillBigSister", "EDU_ThawFrozenDoor", "EDU_OpenTrainDoor",
                                  "EDU_GetToTrain",
                                  // Ghetto (Pauper's Drop), from its quest actions (pass 2): Grace's lobby door, the camera
                                  // (clinic code log, the code look, the keypad, the pickup), research, the blockage (Drill
                                  // Dash), the apartment, the clue, the gene key, the machine, the train.
                                  "GTO_FindGrace", "GTO_GetCamera1", "GTO_GetCamera2", "GTO_GetCamera3", "GTO_GetCamera4",
                                  "GTO_ResearchSplicers", "GTO_FindGrace2", "GTO_ResearchBrutes", "GTO_ResearchBrutes2",
                                  "GTO_ResearchBrutes3", "GTO_ResearchBruteCorpses",
                                  "GTO_ClearBlockage", "GTO_GoToApt", "GTO_FindClue", "GTO_TakeGeneKey",
                                  "GTO_UseGeneKey", "GTO_ExitLevel",
                                  // RedLight (Siren Alley), story order; only quests of the current map are found
                                  "RL_GoToTheChurch", "RL_FindTheCode", "RL_GetTheDoorCode", "RL_KillTheSpaniard",
                                  "RL_GetTheDoorCode2", "RL_UseTheDoorCode", "RL_DefeatPreacherMinions",
                                  "RL_GoToThePumpStation", "RL_DivertThePump", "RL_DefeatThePreacher",
                                  "RL_EnterDionysusPark2",
                                  // Gallery (Dionysus Park), from its quest actions (01:38): the start initiates
                                  // LocateTrainStation, Cohen's door replaces it with MeetStanley, the control booth starts
                                  // ResolveSisters (objectives: each sister saved or harvested), the last one starts ExitLevel
                                  // (TrainMoverSwitch). GALFindStanley/HuntTarget/GetKeyFromStanley/ReturnToRedlight: no
                                  // script in the level runs them on the main path.
                                  "GAL_LocateTrainStation", "GAL_MeetStanley", "GAL_ResolveSisters", "GAL_ExitLevel",
                                  // Abyss (Fontaine Futuristics): in the order the level's Quest_Add/Complete scripts are
                                  // laid out (by Y), which follows the story. ABY_FindGenKey has a Debug_Add twin: left out.
                                  "ABY_FindMiddleMan", "ABY_FindGil", "ABY_DefeatGuards", "ABY_TryEnterBuilding",
                                  "ABY_WaitEnterBuilding", "ABY_EnterBuilding", "ABY_UseVoice1", "ABY_FindSecSolution",
                                  "ABY_DestroySpeakers", "ABY_UnlockSecOffice", "ABY_UnlockAirlock", "ABY_GoToAirlock",
                                  "ABY_GoToSecretLabs", "ABY_ExploreLabs", "ABY_FindBreakers", "ABY_PowerUp",
                                  "ABY_FindIngredients", "ABY_LayTheBait", "ABY_MakeGenKey", "ABY_CollectGilGenKey",
                                  "ABY_MeetSurvivors", "ABY_GoToFontaineOffice", "ABY_LeaveTheAbyss",
                                  // Eden (Outer Persephone), from its quest actions (06:07): finding Eleanor starts the
                                  // decontamination switch, which starts the twin Big Sister fight; winning it starts the
                                  // chamber; the gas puts Delta down and the Little Sister part (GatherADAM, ReviveYourself)
                                  // follows; then the escape, Lamb's office, the three suit parts (the door panel starts
                                  // all three; CollectBigSisterSuitParts is their parent), Eleanor's plasmid and the
                                  // Gulag switch (ToGulagswitch: the level change).
                                  "EDN_FindEleanorLamb", "EDN_ActivateDecontaminationProcess", "EDN_DefendYourself",
                                  "EDN_EnterDecontaminationChamber", "EDN_GatherADAM", "EDN_ReviveYourself",
                                  "EDN_EscapeRoom", "EDN_SneakLambOffice", "EDN_LambOfficeSwitch", "EDN_CollectSuit",
                                  "EDN_CollectHelmet", "EDN_CollectWeapon", "EDN_BringCompleteBigSisterSuitToEleanor",
                                  "EDN_PickUpSummonBigSisterPlasmid", "EDN_ChaseLambIntoGulag",
                                  // Gulag (Inner Persephone), from its quest actions (06:55). The _H twins (harvest path)
                                  // are left out. The lock-in (EscapePrison and its Lockin_ steps, all completed by the
                                  // warden's flight) sits between GetKey and GetKey2.
                                  "GUL_GoUpstairs", "GUL_AccessHolding", "GUL_EndLockdown1", "GUL_GetKey", "GUL_EscapePrison",
                                  "GUL_Lockin_FindTunnel", "GUL_Lockin_FindCodeMessage1", "GUL_Lockin_FindCodeMessage2",
                                  "GUL_Lockin_CodeHalf1", "GUL_Lockin_CodeHalf2", "GUL_FindKeycode", "GUL_Lockin_EnterCode",
                                  "GUL_Lockin_BackDoor", "GUL_GetKey2", "GUL_EndLockdown2", "GUL_GoToHub", "GUL_FindBroRoom1",
                                  "GUL_DealWithBros1", "GUL_BroRoom1Prep", "GUL_FindBroRoom2", "GUL_DealWithBros2",
                                  "GUL_BroRoom2Prep", "GUL_BoilerStart2", "GUL_SurviveFinalBattle", "GUL_ThrowReleaseLever",
                                  "GUL_DestroyPipes", "GUL_EscapeToElevator",
                                  // WelcomeBack (Adonis), from its quest actions (2026-12-25): GoTicketWindow runs the
                                  // whole level and is started again after the big door (Script247 'Action_PlayerTKGearJam'
                                  // and the elevator's Lift_Script_Top), so it sits after BigDoorLock here. The final fight
                                  // (TV_BeginFinalFight), then the train (TrainMoverSwitch, the level change).
                                  "WEL_BigDoorLock", "WEL_GoTicketWindow", "WEL_DefendYourself", "WEL_RyanAmusements"};
struct QuestTarget {
    void* actor = nullptr;  // null: loc only
    FVector loc{};
    std::string why;
    int later = 0;  // 1, 2: a target of the next main-line steps (tried after this step's own)
    int depth = 0;  // scripts between the quest action and this target (callers, TriggeredBy scripts)
    void* script = nullptr;  // the script this target triggers (run by the quest cheat, not only CompleteQuest)
};
// Per quest: actors by object name or Label (first match), used before the GPS and the scripts' own targets. 2026-12-25
// (pass 2): Abyss's second half had GPS arrows on path nodes the bot never reached (CollectIngredients_QuestNode1-3),
// and pass 1 cheat-completed every step from FindBreakers on. The real objects, from the quests' Complete/Objective
// scripts and their MessageRAReacted senders (!ap questacts, !ap callers, !label):
//   FindIngredients: Quest_FoundIngredient from Quest_Ingredient0-3Frobbed (AdamPlant labels Ingredient0-3);
//   LayTheBait: Event_StartGilChamberEndBattle on GeneticKey (TankControlsSwitch0), then the chamber fight, whose
//     DeathWatcher -> Event_ChamberFight_Ender completes it;
//   MakeGenKey: Quest_Complete_ABY_MakeGilGenKey on TakeSampleControlsSpecial (TakeSampleControls0);
//   CollectGilGenKey: GilGenKey0 (ABY_GilGenKey0); MeetSurvivors: Event_PlayerOpensSecretRockwall on GenKeyDoorPanel1;
//   GoToFontaineOffice: Event_Ending2 on Pneumo (ElevatorDownSwitch0).
// First half (the GPS arrows there were path nodes too; pass 2 cheated DefeatGuards, TryEnterBuilding and
// WaitEnterBuilding at "no progress on PathNode182/403"):
//   DefeatGuards: Event_FFFoyer_AssassinDeathWatcher (the foyer's Big Sisters FFFoyer_Ambusher_Ass*: a fight);
//   TryEnterBuilding: BioScan_ScansPlayer from Event_FF_ThreatScan_Starts on SecurityDoor0Button (SplicerScanSwitch0);
//   WaitEnterBuilding: Event_FFFoyer_AmbushMadDaddy1_Dies (a Big Daddy that spawns: a fight);
//   EnterBuilding: Event_CollectedGilPassword (MessageReceivedInventory): the audio log log_GilPassword (Log_Pickup8);
//   UseVoice1 / FindSecSolution: Event_SecurityOfficeButtonUsed on SecurityOfficeButton (VoicePasswordSwitch0);
//   DestroySpeakers: Quest_Event_Speaker1/3/4/5Destroyed on Speaker*_DamagerHull (SecurityHackUnit: used = hacked);
//   UnlockSecOffice: TV_InsideSecOffice; UnlockAirlock: SecretLabUnlockButton; GoToAirlock: TV_EnteredBackdoorAirlock;
//   GoToSecretLabs: TV_EnteredGilsLair; FindBreakers: GilsChamberButton1/2 (CircuitBreaker); PowerUp: PowerMainButton.
// until: a quest whose completion retires the target (WelcomeBack's GoTicketWindow runs before and after the big door).
static const struct { const char* quest; const char* actor; float x, y, z; const char* until; } kQuestTargets[] = {
    {"ABY_DefeatGuards", "FFFoyer_Ambusher_Ass1", 0, 0, 0}, {"ABY_DefeatGuards", "FFFoyer_Ambusher_Ass2", 0, 0, 0},
    {"ABY_DefeatGuards", "FFFoyer_Ambusher_Ass3", 0, 0, 0},
    {"ABY_TryEnterBuilding", "SecurityDoor0Button", 0, 0, 0},
    {"ABY_WaitEnterBuilding", "FFFoyer_AmbushMadDaddy1", 0, 0, 0},
    {"ABY_EnterBuilding", "log_GilPassword", 0, 0, 0},
    {"ABY_UseVoice1", "SecurityOfficeButton", 0, 0, 0},
    // FindSecSolution ends when a speaker is shot (Quest_Event_Speaker*Destroyed -> Quest_Complete_ABY_FindSecSolution).
    {"ABY_FindSecSolution", "Speaker1_DamagerHull", 0, 0, 0}, {"ABY_FindSecSolution", "Speaker3_DamagerHull", 0, 0, 0},
    {"ABY_FindSecSolution", "Speaker4_DamagerHull", 0, 0, 0}, {"ABY_FindSecSolution", "Speaker5_DamagerHull", 0, 0, 0},
    {"ABY_DestroySpeakers", "Speaker1_DamagerHull", 0, 0, 0}, {"ABY_DestroySpeakers", "Speaker3_DamagerHull", 0, 0, 0},
    {"ABY_DestroySpeakers", "Speaker4_DamagerHull", 0, 0, 0}, {"ABY_DestroySpeakers", "Speaker5_DamagerHull", 0, 0, 0},
    // The speakers go when their SecurityHackUnits are hacked (12-30 20:54: units 2/5 and 3/4 finished the last two).
    {"ABY_DestroySpeakers", "SecurityHackUnit2", 0, 0, 0}, {"ABY_DestroySpeakers", "SecurityHackUnit3", 0, 0, 0},
    {"ABY_DestroySpeakers", "SecurityHackUnit4", 0, 0, 0}, {"ABY_DestroySpeakers", "SecurityHackUnit5", 0, 0, 0},
    {"ABY_UnlockSecOffice", "TV_InsideSecOffice", 0, 0, 0},
    {"ABY_UnlockAirlock", "SecretLabUnlockButton", 0, 0, 0},
    {"ABY_GoToAirlock", "TV_EnteredBackdoorAirlock", 0, 0, 0},
    {"ABY_GoToSecretLabs", "TV_EnteredGilsLair", 0, 0, 0},
    {"ABY_FindBreakers", "GilsChamberButton1", 0, 0, 0}, {"ABY_FindBreakers", "GilsChamberButton2", 0, 0, 0},
    {"ABY_PowerUp", "PowerMainButton", 0, 0, 0},
    {"ABY_FindIngredients", "Ingredient0", 0, 0, 0}, {"ABY_FindIngredients", "Ingredient1", 0, 0, 0},
    {"ABY_FindIngredients", "Ingredient2", 0, 0, 0}, {"ABY_FindIngredients", "Ingredient3", 0, 0, 0},
    {"ABY_LayTheBait", "GeneticKey", 0, 0, 0},
    {"ABY_MakeGenKey", "TakeSampleControlsSpecial", 0, 0, 0},
    {"ABY_CollectGilGenKey", "GilGenKey0", 0, 0, 0},
    {"ABY_MeetSurvivors", "GenKeyDoorPanel1", 0, 0, 0},
    {"ABY_GoToFontaineOffice", "Pneumo", 0, 0, 0},
    // Eden (Inner Persephone), from !ap questacts (2026-12-25 pass 2; pass 1 cheat-completed BringSuit and every step
    // after it): BringCompleteBigSisterSuitToEleanor ends in Script521 'SCRIPT_Eleanor_SaveOrHarvest' on
    // MessagePlayerUsedObject from ELEANOR_Eden (GenericReactiveAnimatedMesh16): the Little Sister uses Eleanor; the GPS
    // Marker154 next to her was never reached (the host was set back to (-2187, 10606) after every teleport).
    // PickUpSummonBigSisterPlasmid starts when the player looks at VT_Eleanor_Plasmid (Script409) and ends when the
    // plasmid is received (Script410/Script7); ChaseLambIntoGulag: TriggerRadius_FinalFight (Script434), then
    // ToGulagswitch (Script200, the level change).
    // CollectSuit / Weapon / Helmet: Script338 / 359 / 350 on MessagePlayerUsedObject from the QuestItem_BigSister*_Eden.
    {"EDN_CollectSuit", "QuestItem_BigSisterSuit_Eden", 0, 0, 0},
    {"EDN_CollectWeapon", "QuestItem_BigSisterWeapon_Eden", 0, 0, 0},
    {"EDN_CollectHelmet", "QuestItem_BigSisterHelmet_Eden", 0, 0, 0},
    {"EDN_BringCompleteBigSisterSuitToEleanor", "ELEANOR_Eden", 0, 0, 0},
    // Gulag (Outer Persephone), from !ap questacts (pass 2): AccessHolding ends on MessagePlayerFinishedHacking from the
    // holding door's HackableDoorControl0 (Script336 'HoldingDoorHackedScript'); the bot used the LockIndicator next to
    // it and the step was cheated.
    {"GUL_AccessHolding", "HackableDoorControl0", 0, 0, 0},
    // Ghetto (pass 2), by label from !ap questacts: GetCamera1 ends on the clinic code log (ClinicCodeLog01Pickup),
    // GetCamera2 on a look at PlayerGotCode_VT, GetCamera3 at the ClinicKeypad (MessageDoorKeypadUsed), GetCamera4 on the
    // camera pickup; ClearBlockage on a Drill Dash into NAR_CrumbleDebris; GoToApt PlayerEntersLivingRoomTR; FindClue
    // the poster's SecretSwitch; TakeGeneKey Grace's cigarette case (GraceCigarette, the spare path); UseGeneKey the
    // GeneKeyMachine.
    {"GTO_GetCamera1", "ClinicCodeLog01Pickup", 0, 0, 0},
    {"GTO_GetCamera2", "PlayerGotCode_VT", 0, 0, 0},
    {"GTO_GetCamera3", "ClinicKeypad", 0, 0, 0}, {"GTO_GetCamera3", "ResearchCameraQuestPickup", 0, 0, 0},
    {"GTO_GetCamera4", "ResearchCameraQuestPickup", 0, 0, 0},
    // ResearchSplicers: the one splicer to film (label CameraIntroScrub) is spawned by Script288 when a player enters
    // SpawnCameraIntroScrub_TR at (-924, 1067, -392), enabled by the camera pickup; no quest action names either, so the
    // scripts' scan sent the bot to the GPS place 450 uu off and nothing spawned (12-30, 4 runs). The splicer first, the
    // trigger while it is not there.
    {"GTO_ResearchSplicers", "CameraIntroScrub", 0, 0, 0}, {"GTO_ResearchSplicers", "SpawnCameraIntroScrub_TR", 0, 0, 0},
    // The research brutes (Diner, TownSquare, Market: their deaths and MessageResearchLevelCompleted move the steps on);
    // dead ones are skipped by the goal code.
    {"GTO_ResearchBrutes", "SpawnedBrute_Ghetto_Cam_Quest1", 0, 0, 0}, {"GTO_ResearchBrutes", "SpawnedBrute_Ghetto_Cam_Quest2", 0, 0, 0}, {"GTO_ResearchBrutes", "SpawnedBrute_Ghetto_Cam_Quest0", 0, 0, 0},
    {"GTO_ResearchBrutes2", "SpawnedBrute_Ghetto_Cam_Quest1", 0, 0, 0}, {"GTO_ResearchBrutes2", "SpawnedBrute_Ghetto_Cam_Quest2", 0, 0, 0}, {"GTO_ResearchBrutes2", "SpawnedBrute_Ghetto_Cam_Quest0", 0, 0, 0},
    {"GTO_ResearchBrutes3", "SpawnedBrute_Ghetto_Cam_Quest1", 0, 0, 0}, {"GTO_ResearchBrutes3", "SpawnedBrute_Ghetto_Cam_Quest2", 0, 0, 0}, {"GTO_ResearchBrutes3", "SpawnedBrute_Ghetto_Cam_Quest0", 0, 0, 0},
    {"GTO_ClearBlockage", "NAR_CrumbleDebris", 0, 0, 0},
    {"GTO_GoToApt", "PlayerEntersLivingRoomTR", 0, 0, 0},
    {"GTO_FindClue", "SecretSwitch", 0, 0, 0},
    {"GTO_TakeGeneKey", "GraceCigarette", 0, 0, 0},
    {"GTO_UseGeneKey", "GeneKeyMachine", 0, 0, 0},
    // The exit: the train switch (Script1148 'NAR_TrainLeavesTheStation' on MessageRAReacted by TrainMoverSwitch runs
    // the level change); the script's own target was Marker191 by the train doors (pass 2, 12:30: cheated).
    {"GTO_ExitLevel", "TrainMoverSwitch", 0, 0, 0}, {"GAL_ExitLevel", "TrainMoverSwitch", 0, 0, 0},
    // Siren Alley opens with RL_GoToTheChurch and its parent RL_EnterDionysusPark both started; the game then makes the
    // parent active with no active child, and its own target is the pump control across the level (pass 2, 12:35-12:39:
    // the bot went there past the church district's keypad door, and a cheat used the pump out of order). The code hunt
    // starts at the door-code log by the station (Script896 'Quest_2_GetTheCode' on its use: RL_FindTheCode and
    // RL_GetTheDoorCode).
    {"RL_EnterDionysusPark", "DoorCode_Log_PickUp", 0, 0, 0}, {"RL_GoToTheChurch", "DoorCode_Log_PickUp", 0, 0, 0},
    // Education (pass 2): ThawFrozenDoor ends on MessageRAReacted from TrainDoorIce (Script766); only the two large
    // bulges notify the scripts (ReactionNotifyScriptingSystem), the icicles just play an effect. Incinerate melts them
    // (CastAtGoal). OpenTrainDoor: the lockdown switch (Script3 on MessageRAReacted <- Lockdown_switch); GetToTrain:
    // TrainSwitch0 (Script499 <- TrainMoverSwitch).
    {"EDU_ThawFrozenDoor", "IceMeltable_BulgeLarge1", 0, 0, 0}, {"EDU_ThawFrozenDoor", "IceMeltable_BulgeLarge2", 0, 0, 0},
    // Script54 (EnteringDreamspaceTV) shows the switch; Script111 on its use blows up FirstBigDaddy and runs QuestLine_KillDaddy
    // (EDU_KillBigDaddy done, FirstLittleSister_A interactable again).
    {"EDU_KillBigDaddy", "KillBigDaddySwitch", 0, 0, 0},
    {"EDU_OpenTrainDoor", "Lockdown_switch", 0, 0, 0},
    {"EDU_GetToTrain", "TrainMoverSwitch", 0, 0, 0},
    // The rest, by the label each completing script is triggered by: GoUpstairs LambLockdownTV; Lockin_FindCodeMessage1
    // toiletContainer (searched); Lockin_EnterCode HoldingKeypad; Lockin_FindTunnel TunnelDiscoverTR; Lockin_CodeHalf1/2
    // and FindKeycode CodeHintVT (looked at); FindBroRoom1 BroRoom1FoundTV; BroRoom1Prep MedBroEndButton; FindBroRoom2
    // TherapyWardEntryMDTV; BroRoom2Prep TherBroEndButton; BoilerStart2 FinalBoilTR; ThrowReleaseLever
    // DockClampSwitch; DestroyPipes DockTube1/2 (objectives); EscapeToElevator FinalElevatorTrigger.
    {"GUL_GoUpstairs", "LambLockdownTV", 0, 0, 0},
    {"GUL_Lockin_FindCodeMessage1", "toiletContainer", 0, 0, 0},
    {"GUL_Lockin_EnterCode", "HoldingKeypad", 0, 0, 0},
    {"GUL_Lockin_FindTunnel", "TunnelDiscoverTR", 0, 0, 0},
    {"GUL_Lockin_CodeHalf1", "CodeHintVT", 0, 0, 0}, {"GUL_Lockin_CodeHalf2", "CodeHintVT", 0, 0, 0},
    {"GUL_FindKeycode", "CodeHintVT", 0, 0, 0},
    {"GUL_FindBroRoom1", "BroRoom1FoundTV", 0, 0, 0}, {"GUL_FindBroRoom1_H", "BroRoom1FoundTV", 0, 0, 0},
    {"GUL_BroRoom1Prep", "MedBroEndButton", 0, 0, 0},
    {"GUL_FindBroRoom2", "TherapyWardEntryMDTV", 0, 0, 0}, {"GUL_FindBroRoom2_H", "TherapyWardEntryMDTV", 0, 0, 0},
    {"GUL_BroRoom2Prep", "TherBroEndButton", 0, 0, 0},
    {"GUL_BoilerStart2", "FinalBoilTR", 0, 0, 0},
    {"GUL_ThrowReleaseLever", "DockClampSwitch", 0, 0, 0},
    {"GUL_DestroyPipes", "DockTube1", 0, 0, 0}, {"GUL_DestroyPipes", "DockTube2", 0, 0, 0},
    {"GUL_EscapeToElevator", "FinalElevatorTrigger", 0, 0, 0},
    {"EDN_ChaseLambIntoGulag", "TriggerRadius_FinalFight", 0, 0, 0},
    {"EDN_ChaseLambIntoGulag", "ToGulagswitch", 0, 0, 0},
    // WelcomeBack (2026-12-25, from !ap questacts / callers / labelrefs). The new-campaign run walked GoTicketWindow
    // toward its completing switch (IncineratorSwitch0, 23500 uu up at the station) and hit the graph's dead ends; the
    // way on is the big door. TV_QuestBigDoor runs Moment_CloseBigDoor -> Moment_GearJammer (a splicer jams a TV,
    // Label DoorGearJam, into the door's gears) and BigDoorLock; the jam is pulled out with Telekinesis from the
    // pneumo tube (kCastGoals; skipped while the player has no Telekinesis, the GPS then shows Marker_TK at the tube).
    // After the door: the elevator (Lift_Switch_Elevator: Script_ElevatorDialog / Lift_Script_Top on MessageRAReacted),
    // then the intercom at the station (NAR_IntercomSwitch -> NAR_MoverUp -> NAR_StartTenenbaum completes the step).
    {"WEL_GoTicketWindow", "TV_QuestBigDoor", 0, 0, 0, "WEL_BigDoorLock"},
    {"WEL_BigDoorLock", "DoorGearJam", 0, 0, 0},
    {"WEL_GoTicketWindow", "Lift_Switch_Elevator", 0, 0, 0}, {"WEL_CallElevator", "Lift_Switch_Elevator", 0, 0, 0},
    {"WEL_GoTicketWindow", "NAR_IntercomSwitch", 0, 0, 0},
    {"WEL_RyanAmusements", "TrainMoverSwitch", 0, 0, 0},
};
static bool QuestDone(const char* name) {
    for (void* c : FindObjectsOfClass("Quest", name, 4))
        if (ObjectName(c) == name) return GetBoolProp(c, "Completed") == 1;
    return false;
}
static bool HasListTargets(const std::string& quest) {
    for (const auto& k : kQuestTargets)
        if (*k.quest && quest == k.quest) return true;
    return false;
}
// The level's actor with this Label (cached per map; a spawned pawn gets its label late, so a miss is looked up again).
static void* ActorByLabel(const std::string& map, const char* label) {
    static std::string at;
    static std::multimap<std::string, void*> byLabel;
    static float builtAt = -1e9f;
    auto find = [&]() -> void* {
        auto r = byLabel.equal_range(label);
        for (auto it = r.first; it != r.second; ++it)
            if (ActorLive(it->second)) return it->second;
        return nullptr;
    };
    if (at == map) {
        if (void* a = find()) return a;
        if (g_now - builtAt < 10.f) return nullptr;
    }
    at = map, builtAt = g_now;
    byLabel.clear();
    const std::string pre = map + ".";
    for (void* o : FindObjectsOfClass("Actor", "", 200000)) {
        const int off = FindPropertyOffset(o, "Label");
        if (off < 0 || IsA(o, "Script")) continue;
        const std::string l = NameEntryText(*reinterpret_cast<FNameValue*>(static_cast<uint8_t*>(o) + off));
        if (!l.empty() && l != "None" && ObjectPath(o).compare(0, pre.size(), pre) == 0) byLabel.emplace(l, o);
    }
    return find();
}
static std::string ScriptLabel(void* sc) {
    const int ol = sc ? FindPropertyOffset(sc, "Label") : -1;
    return ol >= 0 ? NameEntryText(*reinterpret_cast<FNameValue*>(static_cast<uint8_t*>(sc) + ol)) : "";
}
// Actor.TriggeredBy is a string (TArray<TCHAR>) naming the Label of what runs the Script: "ThePimp", "ThePreacher",
// "QuestObjectDoorKeypad_2nddistrict", or "all" (any sender; no place). Read 2026-12-23 23:42 from RedLight.
static std::vector<std::string> NameArray(const void* o, const char* prop) {
    std::vector<std::string> out;
    RawArray a{};
    if (!ReadProp(o, prop, a) || !a.data || a.num <= 1 || a.num > 512) return out;
    std::vector<void*> raw(static_cast<size_t>(a.num + 1) / 2);
    const int got = CopyPtrs(a.data, static_cast<int>(raw.size()), raw.data());
    if (got != static_cast<int>(raw.size())) return out;
    const wchar_t* w = reinterpret_cast<const wchar_t*>(raw.data());
    std::string cur;
    for (int i = 0; i < a.num; ++i) {
        const wchar_t c = w[i];
        if (c == 0 || c == L',' || c == L';' || c == L' ' || c == L'|') {
            if (!cur.empty() && _stricmp(cur.c_str(), "all") != 0) out.push_back(cur);
            cur.clear();
            if (c == 0) break;
        } else if (c < 128) cur += static_cast<char>(c);
    }
    if (!cur.empty() && _stricmp(cur.c_str(), "all") != 0) out.push_back(cur);
    return out;
}
// Map actors by Label (built once per quest change; ~10k actors).
static std::multimap<std::string, void*> LabelIndex() {
    std::multimap<std::string, void*> m;
    const std::string pre = MapPre();
    for (void* a : FindObjectsOfClass("Actor", "", 200000)) {
        if (ObjectPath(a).compare(0, pre.size(), pre) != 0) continue;
        const std::string l = ScriptLabel(a);
        if (!l.empty()) {
            std::string low = l;
            for (auto& c : low) c = static_cast<char>(tolower(c));
            m.emplace(low, a);
        }
    }
    return m;
}
// Scripts run by another script's ActionExecuteScript (targetScript = their Label) have no message class and no
// TriggeredBy (RedLight Script691 'Quest_9_Rem_GoToPumpStation'): follow the callers.
static std::multimap<std::string, void*> CallerIndex() {
    std::multimap<std::string, void*> m;
    const std::string pre = MapPre();
    for (void* a : FindObjectsOfClass("ActionExecuteScript", "", 20000)) {
        if (ObjectPath(a).compare(0, pre.size(), pre) != 0) continue;
        FNameValue n{};
        void* sc = GetObjectProp(a, "parentScript");
        if (!sc || !ReadProp(a, "targetScript", n)) continue;
        std::string t = NameEntryText(n);
        for (auto& c : t) c = static_cast<char>(tolower(c));
        if (!t.empty()) m.emplace(t, sc);
    }
    return m;
}
struct ScriptIndex {
    std::multimap<std::string, void*> labels, callers;
};
static void AddScriptTriggers(void* sc, const std::string& via, int depth, const ScriptIndex& ix, std::set<void*>& seen,
                              std::vector<QuestTarget>& out) {
    if (!sc || depth > 3 || !seen.insert(sc).second) return;
    void* mc = GetObjectProp(sc, "scriptMessageClass");
    const std::string why = via + " " + ObjectName(sc) + " '" + ScriptLabel(sc) + "' on " + (mc ? ObjectName(mc) : "-");
    const size_t before = out.size();
    RawArray tbRaw{};
    const bool listed = ReadProp(sc, "TriggeredBy", tbRaw) && tbRaw.num > 1;
    for (const std::string& name : NameArray(sc, "TriggeredBy")) {
        std::string low = name;
        for (auto& c : low) c = static_cast<char>(tolower(c));
        auto r = ix.labels.equal_range(low);
        if (r.first == r.second) {
            QuestTarget qt;  // kept for the log; never a goal (loc 0)
            qt.why = why + " <- label " + name + " (no actor yet)";
            qt.loc = FVector{0, 0, 0};
            out.push_back(qt);
            // A pawn a script spawns later (RL_KillTheSpaniard: 'ThePimp'): ActionSpawnAI.SpawnedAILabel names it; go to
            // its SpawnLocationLabel, and to what runs the spawning script.
            for (void* sp : FindObjectsOfClass("ActionSpawnAI", "", 2000)) {
                FNameValue sl{}, ll{};
                if (!ReadProp(sp, "SpawnedAILabel", sl) || _stricmp(NameEntryText(sl).c_str(), name.c_str()) != 0) continue;
                if (ReadProp(sp, "SpawnLocationLabel", ll)) {
                    std::string loc = NameEntryText(ll);
                    for (auto& c : loc) c = static_cast<char>(tolower(c));
                    auto lr = ix.labels.equal_range(loc);
                    for (auto it = lr.first; it != lr.second; ++it) {
                        QuestTarget st;
                        st.actor = it->second;
                        st.loc = ActorLocation(it->second);
                        st.why = why + " <- " + name + " spawns at " + NameEntryText(ll);
                        st.depth = depth + 1;  // after what spawns it (the preacher appears when TriggerVolume40 is entered)
                        out.push_back(st);
                    }
                }
                AddScriptTriggers(GetObjectProp(sp, "parentScript"), why + " <- " + name + " spawned by", depth + 1, ix, seen, out);
            }
        }
        for (auto it = r.first; it != r.second; ++it) {
            void* t = it->second;
            // 'player' (MessagePlayerSavedGatherer by [player], 01:27 Gallery): the goal was our own pawn, used for 90 s.
            if (IsA(t, "Pawn") && IsA(t, "ShockPlayer")) continue;
            if (IsA(t, "Script")) { AddScriptTriggers(t, why + " <-", depth + 1, ix, seen, out); continue; }
            QuestTarget qt;
            qt.actor = t;
            qt.loc = ActorLocation(t);
            qt.why = why + " <- " + name;
            qt.depth = depth;
            qt.script = sc;
            out.push_back(qt);
        }
    }
    std::string mine = ScriptLabel(sc);
    for (auto& c : mine) c = static_cast<char>(tolower(c));
    if (!listed && !mine.empty()) {
        auto r = ix.callers.equal_range(mine);
        for (auto it = r.first; it != r.second; ++it) AddScriptTriggers(it->second, why + " <- called by", depth + 1, ix, seen, out);
    }
    bool real = false;  // a placeholder for a label with no actor yet does not count
    for (size_t i = before; i < out.size(); ++i) real |= out[i].actor != nullptr || out[i].loc.X != 0.f || out[i].loc.Y != 0.f;
    if (!real && (depth > 0 || !listed)) {  // nothing found: the script's own place (often next to what it is about)
        QuestTarget qt;
        qt.loc = ActorLocation(sc);
        qt.why = why + " (script place)";
        qt.depth = depth;
        qt.script = sc;
        // Only where the level is walkable: RedLight keeps its train-intro and quest-glue scripts in a corner outside the
        // map at (6000..7500, -10600..-13600, -1700), but its crawler-trap scripts next to the trap (-5600, 2048).
        const bool walkable = !NearestNodes(qt.loc, 1, 700.f, 400.f).empty();
        if (Finite(qt.loc) && !(qt.loc.X == 0.f && qt.loc.Y == 0.f) && walkable) out.push_back(qt);
    }
}
static bool EndsManyQuests(void* sc) {
    static std::map<void*, int> cache;
    static unsigned cacheGen = 0;
    ForgetOnLoad(cache, cacheGen);
    auto it = cache.find(sc);
    if (it != cache.end()) return it->second >= 3;
    std::set<std::string> names;
    for (const char* cls : {"ActionCompleteQuest", "ActionReplaceQuest"})
        for (void* a : FindObjectsOfClass(cls, "", 400)) {
            if (GetObjectProp(a, "parentScript") != sc) continue;
            FNameValue n{};
            if (ReadProp(a, "QuestName", n)) names.insert(NameEntryText(n));
        }
    cache[sc] = static_cast<int>(names.size());
    return names.size() >= 3;
}
static std::vector<QuestTarget> ResolveQuestTargets(const std::string& quest, const std::string& parent, int depth = 0) {
    std::vector<QuestTarget> out;
    const std::string pre = MapPre();
    // Built once per resolve (the later-step recursion reuses it within 2 s): the Actor scan is the slow part.
    static ScriptIndex ix;
    static float ixAt = -1e9f;
    static std::string ixMap;
    if (g_now - ixAt > 2.f || ixMap != g_map) {
        ix.labels = LabelIndex();
        ix.callers = CallerIndex();
        ixAt = g_now;
        ixMap = g_map;
    }
    for (const auto& k : kQuestTargets) {
        if (!*k.quest || quest != k.quest) continue;
        if (k.until && QuestDone(k.until)) continue;
        QuestTarget qt;
        if (*k.actor)
            for (void* a : FindObjectsOfClass("Actor", k.actor, 16))
                if (_stricmp(ObjectName(a).c_str(), k.actor) == 0 && ObjectPath(a).compare(0, pre.size(), pre) == 0) qt.actor = a;
        if (!qt.actor && *k.actor) qt.actor = ActorByLabel(g_map, k.actor);
        qt.loc = qt.actor ? ActorLocation(qt.actor) : FVector{k.x, k.y, k.z};
        qt.depth = -1;  // before the scripts' own targets
        qt.why = std::string("list ") + (*k.actor ? k.actor : V3(qt.loc).c_str());
        if (qt.actor && g_keypadDone.count(qt.actor)) continue;  // its code is in: on to the next listed target
        // A dead research brute is no target of a filming step (only of GTO_ResearchBruteCorpses).
        if (qt.actor && IsA(qt.actor, "Pawn") && !IsLiveEnemy(qt.actor) && quest.find("Corpse") == std::string::npos) continue;
        if (qt.actor || *k.actor == 0) out.push_back(qt);
    }
    // Pass 0: the quest's own completions. Pass 1 (none found): what starts the next step (<quest>2, or the next main-line
    // quest; RL_GoToTheChurch has no completion: arriving starts RL_GoToTheChurch2). Pass 2: the parent's completions.
    std::string next;
    for (size_t i = 0; i + 1 < sizeof(kMainLine) / sizeof(kMainLine[0]); ++i)
        if (quest == kMainLine[i]) next = kMainLine[i + 1];
    for (int pass = 0; pass < 4; ++pass) {
    if (depth > 0 && pass > 0) break;
    const std::string want = pass == 0 ? quest : pass == 1 ? quest + "2" : pass == 2 ? next : parent;
    if (want.empty() || (pass > 0 && !out.empty())) break;
    // ActionReplaceQuest: RL_GoToTheChurch2 -> RL_FindTheCode is how a step ends there.
    static const char* const kEnd[] = {"ActionCompleteQuest", "ActionCompleteQuestObjective", "ActionReplaceQuest"};
    static const char* const kStart[] = {"ActionInitiateQuest"};
    const bool starts = pass == 1 || pass == 2;
    for (const char* cls : starts ? std::vector<const char*>(kStart, kStart + 1) : std::vector<const char*>(kEnd, kEnd + 3)) {
        for (void* a : FindObjectsOfClass(cls, "", 400)) {
            if (ObjectPath(a).compare(0, pre.size(), pre) != 0) continue;
            FNameValue n{};
            if (!ReadProp(a, "QuestName", n)) continue;
            const std::string qn = NameEntryText(n);
            if (qn.empty() || _stricmp(qn.c_str(), want.c_str()) != 0) continue;
            void* sc = GetObjectProp(a, "parentScript");
            const size_t first = out.size();
            std::set<void*> seen;
            const std::string c(cls);
            AddScriptTriggers(sc, (c == "ActionCompleteQuest" ? "complete" : c == "ActionReplaceQuest" ? "replace" : starts ? "next starts" : "objective") + std::string("(") + qn + ")", 0, ix,
                              seen, out);
            // A script that ends three or more quests is a clean-up for skipping ahead (RedLight Script751
            // 'Event_ccrawlertraps_script' completes FindTheCode, GetTheDoorCode and UseTheDoorCode): its targets last.
            if (sc && EndsManyQuests(sc))
                for (size_t i = first; i < out.size(); ++i) out[i].depth += 3, out[i].why += " [clean-up]";
        }
    }
    }
    // Then the next two main-line steps' own targets (23:57: RL_GoToTheChurch's only target, the airlock door, did
    // nothing; the church keypad of RL_FindTheCode is where the walk goes on).
    if (depth == 0 && !next.empty()) {
        std::string n2 = next;
        for (int step = 1; step <= 2 && !n2.empty(); ++step) {
            for (auto t : ResolveQuestTargets(n2, "", step)) {
                if (t.later) continue;
                t.later = step;
                t.why = "later step " + n2 + ": " + t.why;
                out.push_back(t);
            }
            std::string after;
            for (size_t i = 0; i + 1 < sizeof(kMainLine) / sizeof(kMainLine[0]); ++i)
                if (n2 == kMainLine[i]) after = kMainLine[i + 1];
            n2 = after;
        }
    }
    // One entry per actor / place (the same keypad came through five scripts).
    std::vector<QuestTarget> uniq;
    std::set<std::string> keys;
    for (auto& t : out)
        if (keys.insert(t.actor ? ObjectPath(t.actor) : V3(t.loc)).second) uniq.push_back(t);
    return uniq;
}

// The active quest, only when this map's scripts name it (01:37: on Gallery the host's ActiveQuest was still
// RL_GetTheDoorCode2 from RedLight's cheats; the 150 s cheat then walked RedLight's main line in Gallery). All levels'
// quests are objects of every map, so the name alone does not say where it belongs.
static const std::set<std::string>& QuestNamesHere() {
    static std::set<std::string> names;
    static std::string namesMap;
    if (namesMap != g_map) {
        names.clear();
        namesMap = g_map;
        const std::string pre = MapPre();
        for (const char* cls : {"ActionInitiateQuest", "ActionCompleteQuest", "ActionCompleteQuestObjective", "ActionReplaceQuest",
                                "ActionChangeQuestArrowActor"})
            for (void* x : FindObjectsOfClass(cls, "", 400)) {
                if (ObjectPath(x).compare(0, pre.size(), pre) != 0) continue;
                FNameValue n{};
                if (ReadProp(x, "QuestName", n)) names.insert(NameEntryText(n));
                if (ReadProp(x, "ReplacementQuestName", n)) names.insert(NameEntryText(n));
            }
    }
    return names;
}
static void* ActiveQuestHere(void* qm) {
    void* q = qm ? GetObjectProp(qm, "ActiveQuest") : nullptr;
    if (!q) return nullptr;
    const auto& names = QuestNamesHere();
    const std::string qn = ObjectName(q);
    std::string parent;
    FNameValue pn{};
    if (ReadProp(q, "ParentName", pn)) parent = NameEntryText(pn);
    if (names.empty() || names.count(qn) || (!parent.empty() && names.count(parent))) return q;
    static void* warned = nullptr;
    if (warned != q) warned = q, Log("ap: active quest %s is not of %s (no quest action here): treated as none", qn.c_str(), g_map.c_str());
    // A finished level's main-line step still Active (RL_GetTheDoorCode2, left from pass 1's RedLight cheats and kept by
    // the save chain): each time the current step completed, the game made it the active quest again, the GPS went
    // blank and explore sent the host 7600 uu down Eden (the "+-7700 falls", 2026-12-25). Main-line steps never span
    // levels, so it is cleared: Completed 1, Active 0 and, if the manager points at it, no active quest (Active 0 alone:
    // the manager made it active again at the next completed step, 04:44). Plain property writes: no quest function, so
    // no script chain, award or ADAM runs (its ADAMAward is 0 anyway). The next save no longer carries it.
    if (GetBoolProp(q, "Completed") != 1) {
        bool mainLine = false;
        for (const char* n : kMainLine) if (qn == n) mainLine = true;
        if (mainLine) {
            const bool off = SetBoolProp(q, "Completed", true) && SetBoolProp(q, "Active", false);
            const int o = CheckedPropOffset(qm, "ActiveQuest", "ObjectProperty", 4);
            if (o >= 0 && *reinterpret_cast<void**>(static_cast<uint8_t*>(qm) + o) == q)
                *reinterpret_cast<void**>(static_cast<uint8_t*>(qm) + o) = nullptr;
            Log("ap: cleared the leftover %s (another level's main-line step: Completed 1, Active 0: %d)", qn.c_str(), off);
        }
    }
    return nullptr;
}
// The goal is a later main-line step's target (not this step's own): no keypad cheat there (00:06: the church keypad
// was cheat-opened while RL_GoToTheChurch was active, which would skip the code hunt).
static bool g_goalIsLater = false;
static bool g_goalFromList = false;  // the script goal is a kQuestTargets entry (not a script's own trigger or place)
static std::set<void*> g_questTried;           // targets reached (or given up) while the quest stayed active
static std::set<std::string> g_questTriedLoc;  // the same for actor-less targets (by V3 text)
// The goal for an active quest with neither GPS nor arrow: the nearest target the scripts give that is still live and
// not yet reached. Re-resolved when the quest changes.
static bool CastGoalLacksPlasmid(const LocalPlayer& p, void* goal);
static bool QuestScriptGoal(const LocalPlayer& p, Goal& g) {
    void* qm = GetObjectProp(p.pawn, "QuestManager");
    void* q = ActiveQuestHere(qm);
    // A parent made active (23:52: RL_EnterDionysusPark after RL_GoToTheChurch started) stands for its first open child,
    // in main-line order.
    if (q) {
        auto kids = ObjArray(q, "Children");
        void* pick = nullptr;
        for (const char* name : kMainLine) {
            for (void* c : kids)  // active ones only (00:40: RL_GoToTheChurch, never completed but long over)
                if (ObjectName(c) == name && GetBoolProp(c, "Completed") != 1 && GetBoolProp(c, "Active") == 1) { pick = c; break; }
            if (pick) break;
        }
        if (pick) q = pick;
    }
    static void* lastQ = nullptr;
    static std::vector<QuestTarget> targets;
    static float resolvedAt = -1e9f, refreshAt = -1e9f;
    if (!q) return false;
    // Nothing live to go to: resolve again every 15 s (RL_KillTheSpaniard: 'ThePimp' is a label a spawned pawn gets later).
    const bool refresh = q == lastQ && g_now - resolvedAt > 15.f;  // every 15 s: a spawned pawn gets its label late
    if (q != lastQ || refresh) {
        resolvedAt = g_now;
        if (q != lastQ) g_questTried.clear(), g_questTriedLoc.clear();
        const bool quiet = q == lastQ;
        lastQ = q;
        FNameValue pn{};
        const std::string parent = ReadProp(q, "ParentName", pn) ? NameEntryText(pn) : "";
        const size_t had = targets.size();
        targets = ResolveQuestTargets(ObjectName(q), parent);
        // A radius trigger that has had all its entries (MaxEnterCount) does nothing more: Ghetto run 2 (12-30 18:46)
        // stood in the spent SpawnCameraIntroScrub_TR for 4 min, nearer than the splicer it had spawned.
        targets.erase(std::remove_if(targets.begin(), targets.end(), [](const QuestTarget& t) {
                          // The level's info actor is no place to go (Abyss DestroySpeakers fell to LevelInfo0, 12-30 20:46).
                          if (t.actor && (IsA(t.actor, "LevelInfo") || IsA(t.actor, "WorldInfo"))) return true;
                          if (!t.actor || !IsA(t.actor, "TriggerRadius")) return false;
                          int32_t mx = -1, n = 0;
                          return ReadProp(t.actor, "MaxEnterCount", mx) && ReadProp(t.actor, "EnterCount", n) && mx > 0 && n >= mx;
                      }), targets.end());
        if (!quiet || targets.size() != had) Log("ap: quest %s (parent %s): %u script targets", ObjectName(q).c_str(), parent.empty() ? "-" : parent.c_str(),
            static_cast<unsigned>(targets.size()));
        for (size_t i = 0; i < targets.size() && i < 12 && (!quiet || targets.size() != had); ++i)
            Log("ap:   target %s at %s: %s", targets[i].actor ? ObjectPath(targets[i].actor).c_str() : "(place)",
                V3(targets[i].loc).c_str(), targets[i].why.c_str());
    }
    const QuestTarget* best = nullptr;
    float bd = 1e30f;
    // The target picked last time, kept while it is about as near as the new best (hysteresis). Under EDU_KillBigSister
    // the guest bot flipped every frame between IceMeltable_BulgeLarge1 and 2 (8018 / 8020 uu, 12-26 13:05) and stood.
    static void* prevQ = nullptr;
    static void* prevActor = nullptr;
    static FVector prevLoc{};
    const QuestTarget* prev = nullptr;
    float dPrev = 1e30f;
    for (auto& t : targets) {
        FVector l = t.loc;
        if (t.actor) {
            if (g_questTried.count(t.actor) || !ActorLive(t.actor)) continue;
            if (GetBoolProp(t.actor, "Disabled") == 1) continue;
            if (CastGoalLacksPlasmid(p, t.actor)) continue;  // the gear jam before the player has Telekinesis
            if (GetBoolProp(t.actor, "TriggerOnlyOnce") == 1 && GetBoolProp(t.actor, "AlreadyTriggeredEntered") == 1) continue;
            if (IsA(t.actor, "Pawn") || IsA(t.actor, "SecurityHackUnit")) {  // a speaker that was shot: Health 0
                float h = 0.f;
                if (ReadProp(t.actor, "Health", h) && h <= 0.f) continue;
            }
            // A listed object not shown (log_GilPassword before the ambush ends; AdamPlant0 'Ingredient0', the hidden
            // copy that appears in Gil's chamber: the bot stood at it 90 s, 03:12): not a target. Volumes are hidden.
            if (t.depth < 0 && GetBoolProp(t.actor, "bHidden") == 1 && !IsA(t.actor, "Trigger") && !IsA(t.actor, "Volume"))
                continue;
            l = ActorLocation(t.actor);
        } else if (g_questTriedLoc.count(V3(l)) || (l.X == 0.f && l.Y == 0.f && l.Z == 0.f)) continue;
        // A script's own place is a last resort (RedLight keeps many in one corner at (7500, -10900)).
        // Direct first: RL_GetTheDoorCode is completed in the pimp's room (a script place) and, as clean-up, by the church
        // keypad through a caller chain (00:18: the keypad was picked). Then actors before places, later steps last.
        const float d = Dist(l, p.location) + t.depth * 2e6f + (t.actor ? 0.f : 1e6f) + t.later * 1e7f;
        if (d < bd) bd = d, best = &t;
        if (prevQ == q && (t.actor ? t.actor == prevActor : !prevActor && V3(t.loc) == V3(prevLoc))) prev = &t, dPrev = d;
    }
    // Margin: 500 uu, or 10% of the new best's own distance (not of its tiered score).
    if (best && prev && prev != best &&
        dPrev < bd + (std::max)(500.f, 0.1f * Dist(best->actor ? ActorLocation(best->actor) : best->loc, p.location)))
        best = prev, bd = dPrev;
    if (best) prevQ = q, prevActor = best->actor, prevLoc = best->loc;
    if (!best) {
        if (refreshAt > g_now) refreshAt = g_now;  // the 15 s retry clock starts at the first miss
        return false;
    }
    refreshAt = g_now + 1e6f;
    g_goalIsLater = best->later > 0;
    g_goalFromList = best->depth < 0;
    g.valid = true;
    g.actor = best->actor;
    g.loc = best->actor ? ActorLocation(best->actor) : best->loc;
    g.name = ObjectName(q) + " script -> " + (best->actor ? ObjectPath(best->actor) : V3(g.loc));
    g_goalScript = best->script;
    // Reached and the quest is still active after 20 s there: try the next target.
    static const void* atT = nullptr;
    static float atSince = 0.f;
    const bool reached = Dist2D(g.loc, p.location) < 300.f && fabsf(g.loc.Z - p.location.Z) < 300.f;
    if (!reached) atT = nullptr;
    else if (atT != best) atT = best, atSince = g_now;
    else if (g_now - atSince > 20.f) {
        Log("ap: quest %s: at %s for 20 s, still active: next target", ObjectName(q).c_str(), g.name.c_str());
        if (best->actor) g_questTried.insert(best->actor);
        else g_questTriedLoc.insert(V3(best->loc));
        atT = nullptr;
    }
    return true;
}

// ---- combat --------------------------------------------------------------------------------------------
std::map<void*, float> g_noDamage;  // enemies the autopilot's hits did not hurt (scripted), and when; retried after 45 s
bool IsLiveEnemy(void* a) {
    if (!a || !IsA(a, "BaseShockAI") || !ActorLive(a)) return false;
    // Retried later: right after a load hits did nothing to a splicer that then shot the guest for minutes (12:25-12:32).
    auto nd = g_noDamage.find(a);
    if (nd != g_noDamage.end()) {
        if (g_now - nd->second < 45.f) return false;
        g_noDamage.erase(nd);
    }
    if (GetBoolProp(a, "bHidden") == 1) return false;
    if (PuppetOwnerOf(a) >= 0) return false;
    float h = 0.f;
    if (!ReadProp(a, "Health", h) || h <= 0.f) return false;
    const std::string c = ClassName(a);
    if (c.find("Gatherer") != std::string::npos || c.find("Scout") != std::string::npos) return false;  // sisters
    return true;
}

// A live enemy within r of a or b (checked once a second): a fight the quest step may wait on, even out of the bot's
// 1200 uu fight scan (Gulag DealWithBros2, 07:26: TherapyBossMDB and an Assassin still alive, nobody in range for 20 s,
// and the quest was cheated mid-fight).
bool IsLiveEnemy(void* a);
int HasLineOfSight(const LocalPlayer& p, const FVector& to);
bool EnemyNear(const FVector& a, const FVector& b, float r) {
    static float at = -1e9f;
    static bool was = false;
    if (g_now - at < 1.f) return was;
    at = g_now;
    was = false;
    const std::string pre = MapPre();
    for (void* e : FindObjectsOfClass("BaseShockAI", "", 2000)) {
        if (!IsLiveEnemy(e) || ObjectPath(e).compare(0, pre.size(), pre) != 0) continue;
        const FVector l = ActorLocation(e);
        if (Dist(l, a) < r || Dist(l, b) < r) { was = true; break; }
    }
    return was;
}
std::map<void*, float> g_noAssist;  // resist the assist hits (Big Daddies, Big Sisters): when, and the health then
bool g_firing = false;
float g_fireUntil = 0.f;
void* g_fightTarget = nullptr;
float g_lastFightAt = -1e9f;
static bool ResearchAtGoal(const LocalPlayer& p, void* goal, float dGoal);
void Fight(const LocalPlayer& p) {
    static float scanAt = 0.f;
    static void* target = nullptr;
    static void* said = nullptr;
    if (g_now - scanAt > 0.5f) {
        scanAt = g_now;
        target = nullptr;
        float best = 1200.f;
        const std::string pre = MapPre();
        void* farOne = nullptr;
        float farD = 3000.f;
        for (void* a : FindObjectsOfClass("BaseShockAI", "", 2000)) {
            if (!IsLiveEnemy(a) || ObjectPath(a).compare(0, pre.size(), pre) != 0) continue;
            const float d = Dist(ActorLocation(a), p.location);
            if (d < best) best = d, target = a;
            else if (d < farD) farD = d, farOne = a;
        }
        // None in 1200 uu: the nearest one in sight up to 3000 uu (Gulag DealWithBros2: the second Big Daddy and an
        // Assassin stayed out of range and the step waited on them).
        if (!target && farOne && HasLineOfSight(p, ActorLocation(farOne)) == 1) target = farOne;
    }
    g_fightTarget = target && IsLiveEnemy(target) ? target : nullptr;
    if (g_fightTarget) g_lastFightAt = g_now;
    if (g_fightTarget != said) {
        said = g_fightTarget;
        if (said) Log("ap: fighting %s (%.0f uu)", ObjectPath(said).c_str(), Dist(ActorLocation(said), p.location));
    }
    if (target && IsLiveEnemy(target) && ResearchAtGoal(p, target, Dist(ActorLocation(target), p.location))) return;  // film it first
    if (target && IsLiveEnemy(target)) {
        FVector t = ActorLocation(target);
        Face(p, t, true);
        if (!g_firing) {
            uint8_t alt[4] = {};
            CallFunction(p.pawn, L"BeginFiring", alt, FunctionParmsSize(p.pawn, L"BeginFiring") == 4 ? 4 : 0);
            g_firing = true;
        }
        g_fireUntil = g_now + 0.6f;
        // Test cheat like god mode: keep the magazine full while fighting (11:24: rivets 0-0, melee did no damage, the
        // Kamikaze splicer kept 84 hp for minutes).
        // Shots not landing (11:25: the Kamikaze splicer kept 84 hp for minutes with the gun dry and melee missing): an enemy
        // within 600 uu whose health has not dropped for 4 s takes a rivet hit through the normal damage path each second.
        // Once started, a hit each second until it dies; one that does not lose health from 3 such hits (scripted /
        // invulnerable, 11:28 SpawnedHumanAggressorPistol1 kept 120) is left alone from then on.
        static void* hpOf = nullptr;
        static float hpWas = 0.f, hpSince = 0.f, hitAt = 0.f;
        static int hits = 0;
        static float hpAtFirstHit = 0.f;
        static bool useFire = false;
        float hp = 0.f;
        ReadProp(target, "Health", hp);
        if (hpOf != target) hpOf = target, hpWas = hp, hpSince = g_now, hits = 0, useFire = false;
        if (hits == 0 && hp < hpWas - 0.5f) hpWas = hp, hpSince = g_now;
        // One that resisted the assist hits and has not lost health for 90 s of fighting since (Gulag's MadDaddy
        // MachineGun2 stayed at 1200 for 2+ minutes, 07:07-07:09, and DealWithBros2 waits on its MessagePawnDied): a
        // logged CHEAT kill through its own death code, so the level's scripts run as after a real kill.
        {
            auto na = g_noAssist.find(target);
            static float naHp = -1.f;
            static void* naOf = nullptr;
            if (na != g_noAssist.end()) {
                if (naOf != target) naOf = target, naHp = hp;
                if (hp < naHp - 0.5f) naHp = hp, na->second = g_now;
                else if (g_now - na->second > 90.f && Dist(t, p.location) < 1500.f) {
                    Log("ap: %s resisted every hit for %.0f s (hp %.0f): CHEAT kill through its own death code",
                        ObjectPath(target).c_str(), g_now - na->second, hp);
                    KillEnemyLocally(target);
                    Log("ap: %s health now %.0f", ObjectPath(target).c_str(), EnemyHealth(target));
                    g_noAssist.erase(na);
                }
            }
        }
        if (Dist(t, p.location) < 600.f && g_now - hpSince > 4.f && g_now - hitAt > 1.f && !g_noAssist.count(target)) {
            hitAt = g_now;
            if (hits == 0) hpAtFirstHit = hp;
            // Fire and weapon hits by turns once a weapon hit was resisted (02:56: fire alone took a splicer down 1 hp a
            // second for 200+ hits; burning ones resist fire).
            const bool fireNow = useFire && hits % 2 == 0;
            const bool ok = AutopilotHit(target, fireNow);
            ++hits;
            static int quietHits = 0;
            if (hits <= 6 || hits % 20 == 0)
                Log("ap: %s: %s hit #%d -> %d (hp %.0f, +%d not logged)", ObjectPath(target).c_str(), fireNow ? "fire" : "rivet", hits, ok, hp,
                    quietHits), quietHits = 0;
            else
                ++quietHits;
            // No health lost over the last 4 cheat hits (11:54 Pistol2 sat at 10 hp through 200+ hits): immune.
            static float hpRing[4] = {};
            const float old4 = hpRing[hits % 4];
            hpRing[hits % 4] = hp;
            if (!useFire && ((hits >= 3 && hp >= hpAtFirstHit - 0.5f) || (hits >= 5 && hp >= old4 - 0.5f))) {
                useFire = true;  // weapon hits resisted: Incinerate's stimuli next, before calling it immune
                hits = 0;
                Log("ap: %s resists weapon hits (hp %.0f): fire hits next", ObjectPath(target).c_str(), hp);
            } else if ((hits >= 3 && hp >= hpAtFirstHit - 0.5f) || (hits >= 5 && hp >= old4 - 0.5f)) {
                // Spawned splicers left with the no-damage flags (12:38 Pistol2/Pistol4 from the save, shooting the guest's
                // body; earlier puppet bodies or a hit cut short by a restart): clear them once and keep fighting.
                const int f1 = GetBoolProp(target, "bDoNotTakeAnyDamage"), f2 = GetBoolProp(target, "bDoNotDieButTakeDamage");
                static std::set<void*> cleared;
                static unsigned clearedGen = 0;
                ForgetOnLoad(cleared, clearedGen);
                if ((f1 == 1 || f2 == 1) && ClassName(target).compare(0, 7, "Spawned") == 0 && !cleared.count(target)) {
                    cleared.insert(target);
                    SetBoolProp(target, "bDoNotTakeAnyDamage", false);
                    SetBoolProp(target, "bDoNotDieButTakeDamage", false);
                    hits = 0;
                    Log("ap: %s had bDoNotTakeAnyDamage %d bDoNotDieButTakeDamage %d: cleared", ObjectPath(target).c_str(), f1, f2);
                } else if (ClassName(target).find("Daddy") != std::string::npos || ClassName(target).find("BigSister") != std::string::npos ||
                           ClassName(target).find("Assassin") != std::string::npos) {  // Big Sisters are Assassin classes (Gulag DealWithBros1, 08:12)
                    // A Big Daddy / Big Sister resists the assist hits (MadDaddyResistanceSet: Abyss, Gulag 06:42 every
                    // assist hit 0.0) but not real fire: Gulag's SpawnedMadDaddy_Gulag_MachineGun2 went 1018 -> 371 while
                    // it was "not a target", and the bot pressed the next step's button instead of fighting (DealWithBros2).
                    // It stays a target; only the assist hits stop.
                    g_noAssist[target] = g_now;
                    Log("ap: %s resists the assist hits (hp %.0f): still fought, no more assist hits", ObjectPath(target).c_str(), hp);
                } else {
                    g_noDamage[target] = g_now;
                    Log("ap: %s takes no damage (flags %d %d): not a target for 45 s", ObjectPath(target).c_str(), f1, f2);
                }
            }
        }
        // Close in: a quick melee too (the rivet gun ran dry, 10:28 "0-0"; melee needs no ammo).
        static float meleeAt = 0.f;
        if (Dist(t, p.location) < 170.f && g_now - meleeAt > 0.9f && FunctionParmsSize(p.controller, L"BeginQuickMeleeAttack") == 0) {
            meleeAt = g_now;
            CallFunction(p.controller, L"BeginQuickMeleeAttack");
        }
    } else {
        target = nullptr;
    }
    if (g_firing && g_now > g_fireUntil) {
        CallFunction(p.pawn, L"CeaseFiring");
        g_firing = false;
    }
}
bool InCombat() { return g_firing; }

// ---- use -----------------------------------------------------------------------------------------------
std::map<void*, float> g_usedAt;
std::map<void*, int> g_useCount;
void* g_useTarget = nullptr;
float g_useSince = 0.f;
const char* g_useWhy = "";
// A real key press, posted to the game window (works in the background; console Use / pc.Use / Adopt do not pick a
// Little Sister up, the F key does, 13:58). Released on a later frame.
BOOL CALLBACK FindMainWnd(HWND h, LPARAM lp);
float g_keyUpAt = -1.f;
UINT g_keyUpVk = 0;
LPARAM g_keyUpScan = 0;
// Keys reach only this game: a WM_KEYDOWN/UP posted to its own window and the hooked GetAsyncKeyState/GetKeyState
// (InjectKey). Never SendInput / keybd_event, never a focus change (the old focus-steal path is gone).
void PressKey(UINT vk, UINT scan) {
    HWND w = nullptr;
    EnumWindows(&FindMainWnd, reinterpret_cast<LPARAM>(&w));
    if (!w) return;
    PostMessageW(w, WM_KEYDOWN, vk, 1 | (static_cast<LPARAM>(scan) << 16));
    g_keyUpAt = g_now + 0.2f, g_keyUpVk = vk, g_keyUpScan = scan;
}
void KeyTick() {
    if (g_keyUpAt < 0.f || g_now < g_keyUpAt) return;
    HWND w = nullptr;
    EnumWindows(&FindMainWnd, reinterpret_cast<LPARAM>(&w));
    if (w) PostMessageW(w, WM_KEYUP, g_keyUpVk, 1 | (g_keyUpScan << 16) | 0xC0000000);
    g_keyUpAt = -1.f;
}
// A pending use: keeps facing the target; true while it holds the view (no other facing this frame).
// A real hack by Hack Tool dart (2026-12-25, Gulag AccessHolding = MessagePlayerFinishedHacking from
// HackableDoorControl0). pc.Use() opened nothing there, and LaunchHackingScreen only shows the meter (the native
// minigame does not run: progress.md "Real hacking minigame"). The dart is what worked: select the Hack Tool, face the
// target, fire; ArmDartHack times the presses from the minigame's open. Then the old weapon back.
static void* g_dartTarget = nullptr;
static void* g_dartPrev = nullptr;
static float g_dartAt = 0.f;
static int g_dartStage = 0;
static bool SelectWeapon(const LocalPlayer& p, void* w) {
    if (!w) return false;
    if (GetObjectProp(p.pawn, "CrtWeapon") == w) return true;
    // UISelectWeapon returns 1 and leaves the rivet gun in hand for the camera and the drill (11:40, 12:21); the
    // game's own "previous weapon" key takes any held weapon: it is made the previous weapon and that switch pressed.
    static float at = -1e9f;
    if (g_now - at < 1.5f) return true;  // a switch is under way
    at = g_now;
    if (FindPropertyOffset(p.pawn, "PrevWeapon") >= 0 && FunctionParmsSize(p.controller, L"SwitchToPreviousWeapon") == 0) {
        WriteProp<void*>(p.pawn, "PrevWeapon", w);
        return CallFunction(p.controller, L"SwitchToPreviousWeapon", nullptr, 0);
    }
    const int size = FunctionParmsSize(p.pawn, L"UISelectWeapon");
    uint8_t parms[32] = {};
    memcpy(parms, &w, 4);
    return size >= 4 && size <= 32 && CallFunction(p.pawn, L"UISelectWeapon", parms, static_cast<size_t>(size));
}
// Drill Dash at the goal (GTO_ClearBlockage ends on MessageHitByDaddyDash on NAR_CrumbleDebris): drill in hand, facing
// the debris, the drill spun (fire held) and the dash key pressed (ShockPlayer.DashButtonPressed), once in 3 s.
static const char* const kDashQuests[] = {"GTO_ClearBlockage"};
static bool DashAtGoal(const LocalPlayer& p, void* goal, float dGoal);
static void EnterKeypadCode(void* keypad, const char* why);
static bool StartDartHack(const LocalPlayer& p, void* target) {
    if (g_dartTarget) return true;
    if (!IsHackable(target)) {  // a SecurityBotSpawner: GetHackInfo but no OnHackSucceeded (12-26)
        static void* said = nullptr;
        if (said != target) said = target, Log("ap: %s is not a hack target (no OnHackSucceeded): no dart", ObjectPath(target).c_str());
        return false;
    }
    void* tool = nullptr;
    for (void* o : FindObjectsOfClass("PlayerDistanceHackingTool", "", 8))
        if (ActorLive(o) && (GetObjectProp(o, "Owner") == p.pawn || GetObjectProp(o, "Instigator") == p.pawn ||
                             GetObjectProp(o, "Holder") == p.pawn)) tool = o;  // the host's tool: Holder only (12-25)
    if (!tool) {
        static void* said = nullptr;
        if (said != target) said = target, Log("ap: hack %s: no Hack Tool here", ObjectPath(target).c_str());
        return false;
    }
    g_dartPrev = GetObjectProp(p.pawn, "Weapon");
    const bool sel = g_dartPrev == tool || SelectWeapon(p, tool);
    Log("ap: hack %s by dart: Hack Tool %s selected -> %d", ObjectPath(target).c_str(), ObjectPath(tool).c_str(), sel);
    if (!sel) return false;
    g_dartTarget = target, g_dartAt = g_now, g_dartStage = 1;
    return true;
}
// True while a dart hack holds the bot (switching, aiming, the minigame).
static bool DartHackTick(const LocalPlayer& p) {
    if (!g_dartTarget) return false;
    const float t = g_now - g_dartAt;
    if (!ActorLive(g_dartTarget) || HackedState(g_dartTarget) == 1 || t > 12.f) {
        Log("ap: dart hack of %s %s after %.1f s", ObjectPath(g_dartTarget).c_str(),
            ActorLive(g_dartTarget) && HackedState(g_dartTarget) == 1 ? "done (hacked)" : "over (not hacked)", t);
        if (g_dartPrev && g_dartPrev != GetObjectProp(p.pawn, "Weapon")) SelectWeapon(p, g_dartPrev);
        g_dartTarget = nullptr, g_dartStage = 0;
        return false;
    }
    Face(p, ActorLocation(g_dartTarget), true);
    if (g_firing && g_now > g_fireUntil) CallFunction(p.pawn, L"CeaseFiring"), g_firing = false;  // one dart
    if (g_dartStage == 1 && t > 1.5f) {
        g_dartStage = 2;
        ArmDartHack(g_dartTarget);
        uint8_t alt[4] = {};
        const bool ok = CallFunction(p.pawn, L"BeginFiring", alt, FunctionParmsSize(p.pawn, L"BeginFiring") == 4 ? 4 : 0);
        g_firing = true, g_fireUntil = g_now + 0.3f;
        Log("ap: dart fired at %s -> %d", ObjectPath(g_dartTarget).c_str(), ok);
    }
    return true;
}
bool UseStep(const LocalPlayer& p) {
    if (!g_useTarget) return false;
    if (!ActorLive(g_useTarget) || g_now - g_useSince > 1.5f) {
        g_useTarget = nullptr;
        return false;
    }
    const FVector l = ActorLocation(g_useTarget);
    Face(p, l, true);
    if (g_now - g_useSince < 0.4f) return true;
    // The Use key is "Adopt | Use | onRelease UseStopped" (User.ini): a Little Sister needs the Adopt exec (11:44, Use
    // alone left the ADOPT prompt up).
    if (ClassName(g_useTarget).find("Gatherer") != std::string::npos) {
        // In-process injection first (DirectInput keyboard + key state, no focus change). Only after three
        // tries without the pick-up: the window is brought to the front for one real key (logged).
        static void* tgt = nullptr;
        static int tries = 0;
        if (tgt != g_useTarget) tgt = g_useTarget, tries = 0;
        // No focus steals at all (2026-12-23 20:45: test copies stay in the background, muted): Adopt() on every
        // try, and an injected key in between, never a window brought to the front.
        ++tries;
        const bool steal = false;
        // Which script functions a working pick-up runs (to call them directly, with no key at all).
        static bool traced = false;
        if (steal && !traced) traced = true, StartEventTrace(4);
        {
            static int diag = 0;
            if (diag++ < 6) {
                HWND fg = GetForegroundWindow();
                DWORD fpid = 0;
                GetWindowThreadProcessId(fg, &fpid);
                Log("ap: input check before F: foreground pid %lu (mine %lu)", fpid, GetCurrentProcessId());
            }
        }
        // What the F key runs (trace of a working pick-up, 19:04): InteractionMaster.Process_KeyEvent ->
        // ShockPlayerController.Adopt (no parameters; it finds the sister in view). Called directly: no key,
        // no focus. Injected keys did not reach the game while another game copy had the focus.
        if (tries <= 2 || tries % 2 == 1) {
            Face(p, ActorLocation(g_useTarget), true);
            const bool ok = CallFunction(p.controller, L"Adopt");
            Log("ap: Adopt() for %s (try %d, no key, no focus change) -> %d", ObjectPath(g_useTarget).c_str(), tries, ok);
            g_useTarget = nullptr;
            return true;
        }
        InjectKey(0x21, 300, 'F');
        PressKey('F', 0x21);
        Log("ap: F key for %s (try %d, %s)", ObjectPath(g_useTarget).c_str(), tries,
            steal ? "FOCUS STEAL: window brought to the front" : "injected in-process");
        g_useTarget = nullptr;
        return true;
    }
    // Use() works on what is in focus. A quest object still there after 3 such uses (Abyss's CircuitBreaker1: 30+ uses
    // over 2 min, then the quest was cheated, 2026-12-25 02:21) gets the use itself: pc.DispatchOnUsedEvents(it), what
    // the F key ends in (it ran the breaker's UsedReactions at once).
    {
        // Counted per object: the bot cycles through several things at an objective (03:42: two SecurityHackUnits and a
        // belt in turn), and a count of the last target alone never got past 1.
        static std::map<void*, int> useN;
        static unsigned useNGen = 0;
        ForgetOnLoad(useN, useNGen);
        int& uses = useN[g_useTarget];
        // Never on a volume / trigger: no OnUsed there, and the engine's "Failed to find function OnUsed in
        // TriggerVolume95" was a fatal error (caught, 03:06:36).
        if (++uses > 3 && !strcmp(g_useWhy, "objective") && !IsA(g_useTarget, "ShockDoor") && !IsA(g_useTarget, "Pawn") &&
            !IsA(g_useTarget, "Volume") && !IsA(g_useTarget, "Triggers") && !IsA(g_useTarget, "Trigger") &&
            FunctionParmsSize(p.controller, L"DispatchOnUsedEvents") == 4) {
            void* t = g_useTarget;
            Log("ap: use of %s did nothing 3 times: DispatchOnUsedEvents -> %d", ObjectPath(t).c_str(),
                CallFunction(p.controller, L"DispatchOnUsedEvents", &t, 4));
            uses = 0;
            // A reactive actor (power panels by WelcomeBack's big door, NonPhysicalReactiveActor0/26: the step waits on
            // MessageRAReacted, and Use only "did nothing"): zapped with Electro Bolt next.
            if (IsA(t, "ReactiveActor") || IsA(t, "NonPhysicalReactiveActor")) g_zapTarget = t, g_zapSince = g_now;
            g_useTarget = nullptr;
            return false;
        }
    }
    // A hackable thing (a door control, a turret, a safe): the minigame the Use opens is played for real, timed.
    // Not a body (11:14: the bot dart-hacked the brute corpse SpawnedBrute_Ghetto_Cam_Quest2 it was meant to film).
    if (IsHackable(g_useTarget) && HackedState(g_useTarget) != 1 &&
        !(IsA(g_useTarget, "Pawn") && !IsLiveEnemy(g_useTarget))) {
        static void* armedFor = nullptr;
        static float armedAt = -1e9f;
        if (armedFor != g_useTarget || g_now - armedAt > 20.f) {
            armedFor = g_useTarget, armedAt = g_now;
            if (StartDartHack(p, g_useTarget)) {
                g_useTarget = nullptr;
                return false;
            }
            // No Hack Tool (Gulag 12-30 22:30, PTGUL0's kit: HackableDoorControl0 for GUL_AccessHolding, Use did
            // nothing): the minigame a close-up hack opens, played with the same timing.
            if (ArmBotHack(g_useTarget)) {
                g_useTarget = nullptr;
                return false;
            }
        }
    }
    const bool ok = CallFunction(p.controller, L"Use");
    ExecConsole(L"UseStopped");  // the key's release, as the alias does
    Log("ap: use %s (%s) at %s for %s -> %d", ObjectPath(g_useTarget).c_str(), ClassName(g_useTarget).c_str(), V3(l).c_str(), g_useWhy, ok);
    // An elevator's own button: pressed once, then the bot stands still on the car (WelcomeBack 17:24:48: the car left
    // with the button, the bot "did not reach" it and hopped off the car, and rode nothing).
    if (ok && IsA(g_useTarget, "ElevatorButton") && !strcmp(g_useWhy, "objective")) {
        g_elevatorUsedAt = g_now;
        g_questTried.insert(g_useTarget);
    }
    g_useTarget = nullptr;
    return false;
}
// Usable actors of the level, rescanned every 2 s (8 full object scans per frame took most of the host's frame time).
const std::vector<void*>& Usables() {
    static const char* kUsable[] = {"ShockDoor", "DoorKeypadControl", "Button", "Lever", "UsableActor", "Switch", "Pickup", "Container",
                                   // RedLight's exit switch (01:00: Marker334 next to it was "used" for 5 min) and pump control
                                   "AirlockControlSwitch", "QuestObject_PumpControl",
                                   // Eden's Big Sister suit parts (QuestItem_BigSister*_Eden labels) are NonPhysicalReactiveActors
                                   // 160 uu from their GPS Marker (06:28: Marker151 was "used" instead of the suit)
                                   "NonPhysicalReactiveActor",
                                   // Abyss's quest objects (kQuestTargets): ADAM plants, the sample controls, the gene key
                                   // door panel and Gil's gene key
                                   "AdamPlant", "TakeSampleControls", "GenKeyDoorPanel", "ABY_GilGenKey", "CircuitBreaker",
                                   "VoicePasswordSwitch", "SecurityHackUnit"};
    static std::vector<void*> list;
    static float at = -1e9f;
    if (g_now - at > 2.f || g_now < at) {
        at = g_now;
        list.clear();
        for (const char* cls : kUsable)
            for (void* a : FindObjectsOfClass(cls, "", 400)) list.push_back(a);
    }
    return list;
}
bool TryUseNear(const LocalPlayer& p, const FVector& at, float r, const char* why) {
    if (g_useTarget) return true;
    {
        for (void* a : Usables()) {
            if (!ActorLive(a)) continue;
            const FVector l = ActorLocation(a);
            if (Dist(l, at) > r || Dist(l, p.location) > 220.f) continue;
            auto it = g_usedAt.find(a);
            if (it != g_usedAt.end() && g_now - it->second < 8.f) continue;
            if (ClassName(a).find("Pickup") != std::string::npos && ++g_useCount[a] > 2) continue;  // a pickup that stays
            // Elevator buttons only as a goal: a "stuck" press mid-ride sends the car back (WelcomeBack 17:36:02, 17:36:21).
            if (IsA(a, "ElevatorButton") && strcmp(why, "objective") != 0) continue;
            // A keypad opens the combination screen (it pauses the game) and needs a code from the level: two tries,
            // then skipped (Ghetto DoorKeypadControl0 was used every 8 s for minutes, 21:37-21:42).
            if (ClassName(a).find("Keypad") != std::string::npos && ++g_useCount[a] > 2) {
                if (g_useCount[a] == 3 && g_goalIsLater) {
                    // Counted again from 0, so the cheat is still there once it is this step's own keypad (00:46: the church
                    // keypad's one chance was spent during RL_GoToTheChurch, and RL_UseTheDoorCode only tried the door).
                    Log("ap: keypad %s: no code cheat (a later step's target)", ObjectPath(a).c_str());
                    g_useCount[a] = 0;
                }
                else if (g_useCount[a] == 3 && !KeypadCodeKnown(p)) {
                    Log("ap: keypad %s: the code is not found yet (step %s): left shut", ObjectPath(a).c_str(), ActiveQuestName(p).c_str());
                    g_useCount[a] = 0;
                }
                else if (g_useCount[a] == 3) {
                    // The combination screen can't be driven (Flash UI): once the level's code was found, enter it the
                    // way the keypad reports it (DoorKeypadControl.KeypadUsed(success), which the state sync also sends).
                    EnterKeypadCode(a, "used");
                }
                continue;
            }
            // A door used 3 times that stays shut (locked by the story: Ghetto GTO_dinerdoor3, bLocked=1) is skipped.
            if (IsA(a, "Door") && GetBoolProp(a, "bDoorOpen") != 1 && ++g_useCount[a] > 3) {
                if (g_useCount[a] == 4) {
                    Log("ap: door %s stays shut after 3 uses (locked %d): skipped", ObjectPath(a).c_str(), GetBoolProp(a, "bLocked"));
                    // A hackable door (WelcomeBack's FirstDoor: Script_HackFirstDoor on MessagePlayerFinishedHacking from
                    // HackableDoorControl0 next to it, 15:51 the bot stood at it for minutes): hacked. By dart when the
                    // Hack Tool is here; else the minigame's end (Success) as the game reports it, since the minigame
                    // cannot run in a background copy (progress.md "Real hacking minigame").
                    void* ctl = nullptr;
                    for (void* h : FindObjectsOfClass("HackableDoorControl", "", 64))
                        if (ActorLive(h) && Dist(ActorLocation(h), ActorLocation(a)) < 700.f) ctl = h;
                    if (ctl && GetBoolProp(a, "bLocked") == 1 && !StartDartHack(p, ctl)) {
                        const std::string args = ObjectName(ctl) + " Success";
                        Log("ap: door %s is hacked at %s: CHEAT minigame end Success (no minigame in a background copy)",
                            ObjectPath(a).c_str(), ObjectPath(ctl).c_str());
                        DebugHackDone(args.c_str());
                        g_useCount[a] = 0;
                    }
                }
                continue;
            }
            g_usedAt[a] = g_now;
            // Use takes what the crosshair is on, found in the player tick: look at it for 0.4 s first (09:52, the
            // Lockdown key took 6+ face-and-use-at-once tries).
            g_useTarget = a;
            g_useSince = g_now;
            g_useWhy = why;
            Face(p, l, true);
            return true;
        }
    }
    return false;
}

void* NearestUsable(const FVector& at, float r) {
    void* best = nullptr;
    float bd = r;
    {
        for (void* a : Usables()) {
            if (!ActorLive(a) || GetBoolProp(a, "bHidden") == 1) continue;
            auto uc = g_useCount.find(a);
            if (uc != g_useCount.end() && uc->second > 2) continue;
            const float d = Dist(ActorLocation(a), at);
            if (d < bd) bd = d, best = a;
        }
    }
    return best;
}

// ---- modal popups ----------------------------------------------------------------------------------
// Training / help boxes ("There is a LITTLE SISTER ahead ... PRESS SPACE TO CONTINUE", 09:25 the user saw both copies wait on
// one) take the input until dismissed. Their show functions are hooked; 3 s later (time to read) CloseWarning + DismissTraining.
// Fallback: the autopilot has not moved for 15 s -> every menu close function the controller has, once per 15 s.
float g_popupAt = -1.f;
bool OnPopup(void* self, void* func, void*) {
    if (g_on && self == g_localPc) {
        g_popupAt = g_now;
        Log("ap: popup shown (%s): dismissing in 3 s", ObjectPath(func).c_str());
    }
    return false;
}
void HookPopups(const LocalPlayer& p) {
    static void* hookedOn = nullptr;
    if (hookedOn == p.controller || !EnsureScriptHook()) return;
    hookedOn = p.controller;
    for (const wchar_t* fn : {L"ShowTrainingHelp", L"WarningMessageBox", L"ShowContextHelp"})
        if (void* f = FindFunctionObject(p.controller, fn)) HookScriptFunction(f, &OnPopup);
}
void AcceptPopup(const char* why) {
    Log("ap: accepting popup (%s): Space -> %d/%d", why, ExecConsole(L"TopMovieFunction AcceptOrSelect"), ExecConsole(L"AcceptOrSelect"));
}
void ClosePopups(const LocalPlayer& p, const char* why) {
    // Only these two: CloseMaps / CloseInGameManual / CloseLogs / CloseQuests with nothing open brought the frontend
    // main menu up over the level (09:37 and 09:45, host copies, right after the 15 s fallback ran).
    static const wchar_t* kClose[] = {L"CloseWarning", L"DismissTraining"};
    std::string done;
    // Space on the PC binds to "TopMovieFunction AcceptOrSelect" then "AcceptOrSelect": a training box closed only with
    // DismissTraining left the tonic it was shown for on the floor (12-27 09:02, Ghetto: the tonic pickup completes when the
    // box is accepted). PauseTick accepts first, the way a player does (AcceptPopup), and closes only if still paused.
    for (const wchar_t* fn : kClose)
        if (FunctionParmsSize(p.controller, fn) == 0 && CallFunction(p.controller, fn)) done += " " + std::string(fn, fn + wcslen(fn));
    // The Use key's alias ends with "TopMovieFunction APressed": the Flash top movie's accept (a prompt's A / Space).
    done += " APressed=" + std::to_string(ExecConsole(L"TopMovieFunction APressed"));
    // A training or warning box pauses the game (Level.Pauser), and closing it this way leaves the pause on (12-24 13:11:
    // nothing could fire or switch weapons until ForceUnPause). The pause this close was for is lifted with it.
    void* li = p.pawn ? GetObjectProp(p.pawn, "Level") : nullptr;
    if (li && GetObjectProp(li, "Pauser")) done += " ForceUnPause=" + std::to_string(CallFunction(p.controller, L"ForceUnPause"));
    Log("ap: closing popups (%s):%s", why, done.c_str());
}
BOOL CALLBACK FindMainWnd(HWND h, LPARAM lp) {
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid == GetCurrentProcessId() && IsWindowVisible(h) && !GetWindow(h, GW_OWNER)) {
        *reinterpret_cast<HWND*>(lp) = h;
        return FALSE;
    }
    return TRUE;
}
// The pause menu (a stray ESC at startup opened it on both visible copies, 09:31): Level.Pauser set for 6 s -> ESC to the window.
void PauseTick(const LocalPlayer& p) {
    static float pausedSince = -1.f, sentAt = -1e9f;
    void* li = GetObjectProp(p.pawn, "Level");
    const bool paused = li && GetObjectProp(li, "Pauser") != nullptr;
    if (!paused) {
        pausedSince = -1.f;
        return;
    }
    if (pausedSince < 0.f) pausedSince = g_now;
    // A training box pauses the game too (11:11 "first GENE TONIC": Pauser set, the help tag not): close it after 3 s;
    // ESC only when still paused after that (the pause menu).
    static float closedAt = -1e9f, acceptedAt = -1e9f;
    if (g_now - pausedSince > 3.f && g_now - acceptedAt > 6.f && g_now - closedAt > 6.f) {
        acceptedAt = g_now;
        AcceptPopup("game paused 3 s");
        return;
    }
    if (g_now - pausedSince > 5.f && g_now - closedAt > 6.f) {
        closedAt = g_now;
        ClosePopups(p, "game paused 5 s, Space did not close it");
        // The gather-ADAM training box closed but left the game paused (12:26-12:31, the Little Sister's gather clock stood
        // still): ShockPlayerController.ForceUnPause once the box has been closed and the pause stays.
        // A menu a Use opened (13:07 a vending machine, next to the carried Little Sister): CancelOrExit, the menus' Escape.
        // The LORE ITEMS reader (a NarrativeCollectibleItem's) closes only with the manual's Escape, "TopMovieFunction
        // UpLevel", once per level of the reader (item -> list -> category -> closed: 12-27 09:25, four presses).
        if (g_now - pausedSince > 9.f) {
            int up = 0;
            for (int i = 0; i < 4; ++i) up += ExecConsole(L"TopMovieFunction UpLevel");
            Log("ap: still paused %.0f s after closing popups: UpLevel x%d, CancelOrExit -> %d, ForceUnPause -> %d", g_now - pausedSince, up,
                ExecConsole(L"CancelOrExit"), CallFunction(p.controller, L"ForceUnPause"));
        }
        return;
    }
    // ESC toggles the pause menu: posting it opened the menu during the adopt sequence (11:45). Kept off.
    if (false && g_now - pausedSince > 8.f && g_now - sentAt > 8.f) {
        sentAt = g_now;
        HWND w = nullptr;
        EnumWindows(&FindMainWnd, reinterpret_cast<LPARAM>(&w));
        if (w) {
            PostMessageW(w, WM_KEYDOWN, VK_ESCAPE, 0x00010001);
            PostMessageW(w, WM_KEYUP, VK_ESCAPE, 0xC0010001);
        }
        Log("ap: game paused for 6 s (pause menu?): ESC posted to %p", w);
    }
}
// The frontend main menu left drawn over a loaded level (09:37, host 68252: LOADGAME from the main menu loaded Education
// but the menu movie stayed on top, also after Continue). In a level with bIsInMainMenu set for 3 s: the GUI's CloseAll.
void* FindFunc(const char* path) {
    for (void* f : FindObjectsOfClass("Function", path, 8))
        if (ObjectPath(f) == path) return f;
    return nullptr;
}
void MenuTick(const LocalPlayer& p, bool force) {
    static float since = -1.f, triedAt = -1e9f;
    auto gui = FindObjectsOfClass("FlashGUIController", "", 2);
    void* g = nullptr;
    for (void* o : gui)
        if (ObjectPath(o).find("Default__") == std::string::npos) g = o;
    const int inMain = g ? GetBoolProp(g, "bIsInMainMenu") : -1;
    if (inMain != 1 && !force) {
        since = -1.f;
        return;
    }
    if (since < 0.f) since = g_now;
    if (!force && (g_now - since < 3.f || g_now - triedAt < 10.f)) return;
    triedAt = g_now;
    std::string done;
    for (const char* path : {"Engine.BaseGUIController.CloseAll", "Engine.FlashGUIController.LeftMainMenu"}) {
        void* f = FindFunc(path);
        const int n = FunctionObjectParmsSize(f);
        uint8_t parms[64] = {};
        if (f && n >= 0 && n <= 64) {
            if (n >= 4) parms[0] = 1;  // bCancel / bForce
            done += std::string(" ") + path + "(" + std::to_string(n) + ")=" + std::to_string(CallFunctionObject(g, f, parms, sizeof(parms)));
        }
    }
    uint8_t cm[16] = {1};  // PlayerController.ClientCloseMenu(bCloseAll=1, bCancel=0)
    if (FunctionParmsSize(p.controller, L"ClientCloseMenu") == 8)
        done += " ClientCloseMenu=" + std::to_string(CallFunction(p.controller, L"ClientCloseMenu", cm, sizeof(cm)));
    Log("ap: main menu over the level (bIsInMainMenu %d, gui %s): closing:%s", inMain, g ? ObjectPath(g).c_str() : "none", done.c_str());
}
void PopupTick(const LocalPlayer& p) {
    HookPopups(p);
    PauseTick(p);
    // The training box sets ShockPlayerController.CurrentTrainingHelpTag (10:40 "first GENE TONIC" box: the show hooks
    // never fired and the pawn kept hopping, so the not-moving fallback never ran either).
    {
        static float since = -1.f, closedAt = -1e9f;
        FNameValue tag{};
        const bool shown = ReadProp(p.controller, "CurrentTrainingHelpTag", tag) && !NameEntryText(tag).empty();
        if (!shown) since = -1.f;
        else if (since < 0.f) since = g_now, Log("ap: training box '%s' shown", NameEntryText(tag).c_str());
        else if (g_now - since > 3.f && g_now - closedAt > 3.f) {
            closedAt = g_now;
            ClosePopups(p, "training box shown 3 s");
        }
    }
    // MenuTick(p, false): bIsInMainMenu stays 1 in every level loaded from the main menu (09:43, both copies, no menu
    // drawn), so it is no signal; the close stays a command (!ap closemenu).
    if (g_popupAt >= 0.f && g_now - g_popupAt > 3.f) {
        g_popupAt = -1.f;
        ClosePopups(p, "shown 3 s ago");
    }
    static FVector last{};
    static float still = 0.f, closedAt = -1e9f;
    if (Dist2D(p.location, last) > 40.f) last = p.location, still = g_now;
    if (g_wantAccel && g_now - still > 15.f && g_now - closedAt > 15.f) {
        closedAt = g_now;
        ClosePopups(p, "not moved for 15 s");
    }
}

FVector g_lastGoal{};  // the last GPS / quest arrow objective (explore starts near it)
bool g_lastGoalValid = false;
std::set<void*> g_visited;  // explore: trigger volumes reached or given up
void* g_exploreTo = nullptr;
// ---- state ---------------------------------------------------------------------------------------------
std::vector<FVector> g_path;
size_t g_wp = 0;
FVector g_planGoal{};
float g_planAt = -1e9f;
FVector g_stuckFrom{};
float g_stuckAt = 0.f;
int g_stuckTier = 0;
std::string g_goalName;
float g_goalSince = 0.f;
float g_statusAt = 0.f;
// Stress test (2026-12-24, `!ap stress on`, `!ap area k n`, `!ap patrol`): every copy, host too, walks between its own
// two patrol points and fights what it meets. No leash, no snap to the host, no route/unstuck teleports, no fall rescue
// or move-aside (session.cpp asks StressNoTeleport()), no quest cheats (LeadTick does not run).
bool g_stress = false;
FVector g_patrol[2]{};
bool g_patrolSet = false;
int g_patrolIdx = 0;
int g_stressStalls = 0;

void ResetForMap(const LocalPlayer& p) {
    g_map = CurrentMapName();
    g_noAssist.clear();
    BuildGraph(p);
    g_path.clear();
    g_wp = 0;
    g_planAt = -1e9f;
    g_stuckFrom = p.location;
    g_stuckAt = g_now;
    g_stuckTier = 0;
    g_usedAt.clear();
    g_visited.clear();
    g_exploreTo = nullptr;
    g_lastGoalValid = false;
    g_noDamage.clear();
    ExecConsole(L"God");  // toggles; checked below
}

float g_deadSince = -1.f;
bool g_godWanted = true;  // !ap god off: a real death test (the guest dying in a fight)
void EnsureGod(const LocalPlayer& p) {
    static float at = 0.f;
    if (g_now - at < 3.f || !p.controller) return;
    at = g_now;
    const int god = GetBoolProp(p.controller, "bGodMode");
    if ((god == 0 && g_godWanted) || (god == 1 && !g_godWanted)) ExecConsole(L"God");
}

float g_inputHeldAt = -1e9f;  // last frame a story script held the player's input (NullInput, BathysphereUIActive...)
// Fell out of the world (WelcomeBack 15:22, new campaign: Z -2e9 and falling for 6 min; every route teleport kept
// the fall's velocity and the pawn went on falling): 3000 uu below the lowest nav node, the pawn is put back on the
// last node it stood near, with no velocity and world collision back on (console Walk). The cause there: the pawn
// arrives with bCollideWorld 0 (both copies, natural travel and the autosave), so it fell through every floor and
// each rescue fell again. Not while a script holds the player (a cinematic may move it anywhere), and not on a
// garbage location.
bool OutOfWorldRescue(const LocalPlayer& p) {
    if (g_nodes.empty() || !p.pawn || g_stress) return false;
    if (g_now - g_inputHeldAt < 2.f || !std::isfinite(p.location.Z)) return false;
    // No world collision while the player can move: put back on (it falls through every floor without it).
    {
        static float checkAt = -1e9f;
        if (g_now - checkAt > 2.f) {
            checkAt = g_now;
            if (GetBoolProp(p.pawn, "bCollideWorld") == 0) {
                ExecConsole(L"Walk");
                Log("ap: my pawn has no world collision (bCollideWorld 0) while I can move: CHEAT console Walk -> %d",
                    GetBoolProp(p.pawn, "bCollideWorld"));
            }
        }
    }
    static std::string forMap;
    static float minZ = 0.f;
    static FVector good{};
    static bool haveGood = false;
    if (forMap != g_map) {
        forMap = g_map, haveGood = false, minZ = 1e30f;
        for (const Node& n : g_nodes) minZ = (std::min)(minZ, n.p.Z);
    }
    if (p.location.Z > minZ - 3000.f && Finite(p.location)) {
        static float at = -1e9f;
        if (g_now - at > 2.f) {  // the nearest node, every 2 s
            at = g_now;
            float bd = 1e30f;
            for (const Node& n : g_nodes) {
                const float d = Dist(n.p, p.location);
                if (d < bd) bd = d, good = n.p;
            }
            haveGood = bd < 400.f || haveGood;
        }
        return false;
    }
    if (!haveGood) return false;
    static float rescuedAt = -1e9f;
    if (g_now - rescuedAt < 3.f) return true;
    rescuedAt = g_now;
    const int vo = FindPropertyOffset(p.pawn, "Velocity");
    if (vo >= 0) memset(reinterpret_cast<uint8_t*>(p.pawn) + vo, 0, sizeof(FVector));
    FVector to = good;
    to.Z += 60.f;
    const bool ok = MoveActorTo(p.pawn, to, true);
    ExecConsole(L"Walk");  // world collision on, walking physics (BS2's enum differs from UE2's: walking is 2)
    g_path.clear(), g_planAt = -1e9f;
    Log("ap: fell out of the world (z %.0f, lowest node %.0f): CHEAT back to the last node %s, velocity 0 -> %d", p.location.Z, minZ,
        V3(to).c_str(), ok);
    return true;
}

void Unstuck(const LocalPlayer& p) {
    // Only time spent trying to move counts: WelcomeBack 15:22:00 (new campaign) stood 16 s with no objective and a
    // training box, then fired the 2.5, 6 and 12 s steps in one tick; the 12 s hop left the start room's floor and
    // both players fell out of the world. A gap of over 1 s since the last check restarts the clock.
    static float lastCheck = -1e9f;
    if (g_now - lastCheck > 1.f) g_stuckFrom = p.location, g_stuckAt = g_now, g_stuckTier = 0;
    lastCheck = g_now;
    // Moving up or down counts as moving (an elevator car: 17:42:09 a "stuck 12 s" hop off the rising car).
    if (Dist2D(p.location, g_stuckFrom) > 80.f || fabsf(p.location.Z - g_stuckFrom.Z) > 150.f) {
        g_stuckFrom = p.location;
        g_stuckAt = g_now;
        g_stuckTier = 0;
        return;
    }
    const float t = g_now - g_stuckAt;
    if (t > 2.5f && g_stuckTier == 0) {
        g_stuckTier = 1;
        if (!CallFunction(p.pawn, L"DoJump", nullptr, 0)) ExecConsole(L"Jump");
        TryUseNear(p, p.location, 250.f, "stuck");
        Log("ap: stuck 2.5 s at %s: jump + use", V3(p.location).c_str());
    } else if (t > 6.f && g_stuckTier == 1) {
        g_stuckTier = 2;
        if (g_wp < g_path.size() && g_wp > 0 && !g_lastIds.empty()) {
            const size_t a = (std::min)(g_wp - 1, g_lastIds.size() - 1), b = (std::min)(g_wp, g_lastIds.size() - 1);
            g_edgePenalty[{g_lastIds[a], g_lastIds[b]}] += 3000.f;
        }
        g_planAt = -1e9f;  // re-plan
        Log("ap: stuck 6 s: edge penalized, re-plan");
    } else if (t > 12.f && g_stuckTier == 2 && g_stress) {
        // Stress test: no teleports at all. Penalise the edge again, re-plan, and after the second 12 s stall on the same
        // patrol leg turn round to the other patrol point.
        if (g_wp < g_path.size() && g_wp > 0 && !g_lastIds.empty()) {
            const size_t a = (std::min)(g_wp - 1, g_lastIds.size() - 1), b = (std::min)(g_wp, g_lastIds.size() - 1);
            g_edgePenalty[{g_lastIds[a], g_lastIds[b]}] += 3000.f;
        }
        g_planAt = -1e9f;
        if (++g_stressStalls >= 2) g_stressStalls = 0, g_patrolIdx ^= 1;
        Log("ap: stuck 12 s at %s (stress test: no teleport), re-plan%s", V3(p.location).c_str(), g_stressStalls ? "" : ", other patrol point");
        g_stuckFrom = p.location;
        g_stuckAt = g_now;
        g_stuckTier = 0;
    } else if (t > 12.f && g_stuckTier == 2) {
        g_stuckTier = 3;
        // Stuck again where the last 12 s move happened (13:13-13:17 four times below a ledge waypoint at z+217: moved up,
        // fell back): skip ahead one more waypoint each repeat.
        static FVector lastAt{};
        static int repeats = 0;
        repeats = Dist(lastAt, p.location) < 300.f ? repeats + 1 : 0;
        lastAt = p.location;
        if (repeats > 0 && g_wp + 1 < g_path.size()) {
            const size_t k = (std::min)(g_wp + static_cast<size_t>(repeats), g_path.size() - 1);
            FVector to = g_path[k];
            to.Z += 50.f;
            Log("ap: stuck 12 s at %s again (%d): moved on to waypoint %u %s (%d)", V3(p.location).c_str(), repeats,
                static_cast<unsigned>(k), V3(to).c_str(), MoveActorTo(p.pawn, to, true));
            g_wp = k + 1;
        } else if (g_wp < g_path.size()) {
            FVector to = g_path[g_wp];
            const float d = Dist(to, p.location);
            if (d > 700.f) {  // far: a collision-checked hop of 200 uu toward it
                to = FVector{p.location.X + (to.X - p.location.X) / d * 200.f, p.location.Y + (to.Y - p.location.Y) / d * 200.f,
                             p.location.Z + (to.Z - p.location.Z) / d * 200.f + 30.f};
                Log("ap: stuck 12 s at %s: hop toward the waypoint %s (%d)", V3(p.location).c_str(), V3(to).c_str(), MoveActorTo(p.pawn, to, false));
            } else {
                to.Z += 40.f;
                Log("ap: stuck 12 s at %s: moved to waypoint %s (%d)", V3(p.location).c_str(), V3(to).c_str(), MoveActorTo(p.pawn, to, true));
                ++g_wp;
            }
        } else {
            // No waypoint left to move to (round 16 Horde: a guest on a ledge with a direct hunt goal and no planned path
            // stood there through every unstick): CHEAT to the nearest path node at least 150 uu away, a farther one on
            // each repeat at the same place.
            const std::vector<int> ns = NearestNodes(p.location, 6, 4000.f, 600.f);
            std::vector<int> cand;
            for (int i : ns)
                if (Dist(g_nodes[i].p, p.location) > 150.f) cand.push_back(i);
            if (!cand.empty()) {
                FVector to = g_nodes[cand[(std::min)(static_cast<size_t>(repeats), cand.size() - 1)]].p;
                to.Z += 50.f;
                Log("ap: stuck 12 s at %s with no waypoint (%d): CHEAT to path node %s (%d)", V3(p.location).c_str(), repeats,
                    V3(to).c_str(), MoveActorTo(p.pawn, to, true));
                g_planAt = -1e9f;
            } else {
                Log("ap: stuck 12 s at %s with no waypoint and no path node near", V3(p.location).c_str());
            }
        }
        g_stuckFrom = p.location;
        g_stuckAt = g_now;
        g_stuckTier = 0;
    }
}

// Explore when the game gives no objective (10:13 Education EDU_GetLittleSister: no GPS, no quest arrow; the Big Daddy and
// the Little Sister spawn from a story trigger further on): walk into the nearest live story trigger volume not yet
// visited (not Disabled, not a fired once-only), then the next. Reached within 150 uu, or given up after 90 s.
float g_exploreSince = 0.f;
float g_exploreDist = 0.f;
float g_noGoalSince = -1.f;
// An ADAM corpse the adopted Little Sister can gather from: a Booty with the Adam_Alert overlay (the overlay goes when she
// starts; ShockPlayer.GatheringBooty is set while she gathers).
static bool IsAdamBooty(void* b) {
    if (!b || ClassName(b).find("Booty") == std::string::npos) return false;
    void* ov = GetObjectProp(b, "OverlayMaterial");
    return ov && ObjectName(ov).find("Adam_Alert") != std::string::npos;
}
static bool IsBooty(void* b) { return b && IsA(b, "Booty"); }  // not "has DeployGathererVerbText": every ShockAI has it (12:37)
static int DeployOn(const LocalPlayer& p, void* booty);
static bool SafeReadPtr(uintptr_t a, uintptr_t& out) {
    __try {
        out = *reinterpret_cast<const uintptr_t*>(a);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
float g_deployAt = -1e9f;
// The booty the adopted Little Sister is gathering from now, or null. ShockPlayer.GatheringBooty stays set after she is
// done and picked up again (12:57), so she must also not be carried.
static void* SisterGatheringAt(const LocalPlayer& p) {
    void* sis = GetObjectProp(p.pawn, "AdoptedGatherer");
    void* b = GetObjectProp(p.pawn, "GatheringBooty");
    if (!sis || !b || !IsA(b, "Booty") || GetBoolProp(sis, "bIsBeingCarried") == 1) return nullptr;
    // GatheringBooty also stays set when she stopped or never started (13:35: standing, bIsGathering 0, the ambush clock
    // still): only while bIsGathering, or for 30 s after we sent her (she walks there first).
    if (GetBoolProp(sis, "bIsGathering") != 1 && g_now - g_deployAt > 30.f) return nullptr;
    return b;
}
// Looks at an enabled one-shot view trigger near `at` (within its MinimumDistance of us, or 800 uu), each for 2 s and
// once in 20 s. True while looking (the caller holds still). Eden 05:41: the host stood 70 uu from VT_Eleanor_Plasmid
// (InPlayerViewTrigger10) facing the vault door the other way; the GPS goal was there, explore never ran, and the step
// that the look starts (Script409 'SCRIPT_EleanorOffersPlasmid') never came.
static bool LookAtViewTriggerNear(const LocalPlayer& p, const FVector& at, float radius, const char* why) {
    static void* looking = nullptr;
    static float lookUntil = 0.f, scanAt = -1e9f;
    static std::map<void*, float> looked;
    static unsigned lookedGen = 0;
    ForgetOnLoad(looked, lookedGen);
    if (looking && g_now < lookUntil && ActorLive(looking) && GetBoolProp(looking, "enabled") == 1) {
        Face(p, ActorLocation(looking), true);
        return true;
    }
    looking = nullptr;
    if (g_now - scanAt < 2.f) return false;
    scanAt = g_now;
    const std::string pre = MapPre();
    float best = 1e30f;
    for (void* t : FindObjectsOfClass("InPlayerViewTrigger", "", 400)) {
        if (!ActorLive(t) || ObjectPath(t).compare(0, pre.size(), pre) != 0) continue;
        if (GetBoolProp(t, "enabled") != 1 || GetBoolProp(t, "KeepEnabledAfterTriggered") == 1) continue;
        auto it = looked.find(t);
        if (it != looked.end() && g_now - it->second < 20.f) continue;
        const FVector l = ActorLocation(t);
        if (Dist(l, at) > radius) continue;
        const float minD = FloatProp(t, "MinimumDistance", 0.f);
        const float d = Dist(l, p.location);
        if (d > (minD > 0.f ? minD * 0.9f : 2500.f)) continue;
        if (d < best) best = d, looking = t;
    }
    if (!looking) return false;
    looked[looking] = g_now;
    lookUntil = g_now + 2.f;
    Log("ap: %s: looking at view trigger %s (%.0f uu)", why, ObjectPath(looking).c_str(), best);
    Face(p, ActorLocation(looking), true);
    return true;
}
static constexpr float kOtherLayerZ = 2000.f;  // a height gap this big is another layer of a stacked level (Eden:
                                               // view copy 2200..3300, real level -5600..-250)
bool ExploreGoal(const LocalPlayer& p, Goal& g) {
    // Story view triggers (InPlayerViewTrigger: "the player looks at it") are never walked into. With no objective, an
    // enabled one-shot view trigger within 2500 uu is looked at for 2 s (each at most once a minute); the bot stands
    // meanwhile. Gulag's ending (Script549 on EscapeExplosionVT -> PlayAscentBink) waits on one (07:38: the host
    // explored the level after the final elevator instead).
    {
        static std::map<void*, float> lookedAt;
        static unsigned lookedAtGen = 0;
        ForgetOnLoad(lookedAt, lookedAtGen);
        static void* looking = nullptr;
        static float lookUntil = 0.f, scanVt = -1e9f;
        if (looking && g_now < lookUntil && ActorLive(looking) && GetBoolProp(looking, "enabled") == 1) {
            Face(p, ActorLocation(looking), true);
            return false;
        }
        looking = nullptr;
        // A view trigger only fires within its MinimumDistance (Eden's VT_Eleanor_Plasmid, InPlayerViewTrigger10: 800 uu;
        // the bot looked at it from 974 and 1847 uu, 05:34, and EDN_PickUpSummonBigSisterPlasmid never started): walked
        // up to first (up to 60 s), then looked at.
        static void* approach = nullptr;
        static float approachSince = 0.f;
        if (approach) {
            const float minD = FloatProp(approach, "MinimumDistance", 0.f);
            if (!ActorLive(approach) || GetBoolProp(approach, "enabled") != 1 || g_now - approachSince > 60.f) {
                approach = nullptr;
            } else if (minD <= 0.f || Dist(ActorLocation(approach), p.location) < minD * 0.7f) {
                looking = approach;
                approach = nullptr;
                lookedAt[looking] = g_now;
                lookUntil = g_now + 2.f;
                Log("ap: explore: looking at view trigger %s (%.0f uu, within its %.0f)", ObjectPath(looking).c_str(),
                    Dist(ActorLocation(looking), p.location), minD);
                Face(p, ActorLocation(looking), true);
                return false;
            } else {
                g.valid = true;
                g.actor = nullptr;
                g.loc = ActorLocation(approach);
                g.name = "explore view trigger " + ObjectPath(approach);
                return true;
            }
        }
        if (!SisterGatheringAt(p) && g_now - scanVt > 3.f) {
            scanVt = g_now;
            const std::string pre = MapPre();
            float best = 2500.f;
            for (void* t : FindObjectsOfClass("InPlayerViewTrigger", "", 400)) {
                if (!ActorLive(t) || ObjectPath(t).compare(0, pre.size(), pre) != 0) continue;
                if (GetBoolProp(t, "enabled") != 1 || GetBoolProp(t, "KeepEnabledAfterTriggered") == 1) continue;
                auto it = lookedAt.find(t);
                if (it != lookedAt.end() && g_now - it->second < 60.f) continue;
                const float d = Dist(ActorLocation(t), p.location);
                if (d < best) best = d, looking = t;
            }
            const float minD = looking ? FloatProp(looking, "MinimumDistance", 0.f) : 0.f;
            if (looking && minD > 0.f && best > minD * 0.7f) {
                Log("ap: explore: walking up to view trigger %s (%.0f uu, it needs under %.0f)", ObjectPath(looking).c_str(), best, minD);
                approach = looking;
                approachSince = g_now;
                lookedAt[looking] = g_now;
                looking = nullptr;
                return false;
            }
            if (looking) {
                lookedAt[looking] = g_now;
                lookUntil = g_now + 2.f;
                Log("ap: explore: looking at view trigger %s (%.0f uu)", ObjectPath(looking).c_str(), best);
                Face(p, ActorLocation(looking), true);
                return false;
            }
        }
    }
    void* gathering = SisterGatheringAt(p);
    if (gathering && ActorLive(gathering)) g_exploreTo = gathering;  // stay with her while she gathers
    if (g_exploreTo && (!ActorLive(g_exploreTo) || g_visited.count(g_exploreTo))) g_exploreTo = nullptr;
    if (g_exploreTo && IsBooty(g_exploreTo) && g_exploreTo != gathering && !IsAdamBooty(g_exploreTo)) {
        Log("ap: explore: %s gathered", ObjectPath(g_exploreTo).c_str());
        g_visited.insert(g_exploreTo);
        g_exploreTo = nullptr;
    }
    if (g_exploreTo) {
        const float d = Dist(ActorLocation(g_exploreTo), p.location);
        // Volume pivots are often off the floor: within 400 uu across and 250 up/down counts.
        const FVector l = ActorLocation(g_exploreTo);
        const bool reached = Dist2D(l, p.location) < 400.f && fabsf(l.Z - p.location.Z) < 250.f;
        // Time allowed: 60 s plus the walk there at ~150 uu/s from where it was picked (a far one got 60 s and was dropped
        // half way, 11:09).
        const float limit = 60.f + g_exploreDist / 150.f;
        const bool booty = IsBooty(g_exploreTo);
        if (g_exploreTo != gathering && (((reached || d < 150.f) && !booty) || g_now - g_exploreSince > limit + (booty ? 480.f : 0.f))) {
            Log("ap: explore: %s %s", ObjectPath(g_exploreTo).c_str(), reached || d < 150.f ? "reached" : "given up (time)");
            g_visited.insert(g_exploreTo);
            g_exploreTo = nullptr;
        }
    }
    static float scanAt = -1e9f;  // the scans below take ~15 ms (01:49: 14 s of every 30 s): once a second at most
    if (!g_exploreTo && g_now - scanAt < 1.f) return false;
    if (!g_exploreTo) {
        scanAt = g_now;
        const std::string pre = MapPre();
        float best = 1e30f;
        int live = 0;
        for (void* a : FindObjectsOfClass("TriggerVolume", "", 2000)) {
            if (g_visited.count(a) || !ActorLive(a) || ObjectPath(a).compare(0, pre.size(), pre) != 0) continue;
            if (GetBoolProp(a, "Disabled") == 1) continue;
            if (GetBoolProp(a, "TriggerOnlyOnce") == 1 && GetBoolProp(a, "AlreadyTriggeredEntered") == 1) continue;
            ++live;
            const FVector l = ActorLocation(a);
            // Not on another layer of a stacked level (Eden: the Little Sister view copy is ~7700 uu above the real level;
            // the game itself moves the player between them through script triggers). Measured from the last objective
            // (below), the gas sequence's last goal was down there: explore picked TriggerVolume3 7600 uu down and the
            // route teleport cheated the host across, twice per run (the "+-7700 falls", 2026-12-25).
            if (fabsf(l.Z - p.location.Z) > kOtherLayerZ) continue;
            // Near the last real objective first (10:5x: the Little Sister tutorial happens past Marker1, the GPS goal before
            // EDU_GetLittleSister; nearest-to-the-player sent the host around the museum for 20 min).
            const FVector& from = g_lastGoalValid ? g_lastGoal : p.location;
            const float d = Dist2D(l, from) + fabsf(l.Z - from.Z) * 3.f;
            if (d < best) best = d, g_exploreTo = a;
        }
        // Glowing ADAM corpses first, with a Little Sister adopted (EDU_GatherFromBodies, 11:46: no GPS, no arrow).
        for (void* a : GetObjectProp(p.pawn, "AdoptedGatherer") ? FindObjectsOfClass("Booty", nullptr, 64) : std::vector<void*>()) {
            if (g_visited.count(a) || !ActorLive(a) || !IsAdamBooty(a) || ObjectPath(a).compare(0, pre.size(), pre) != 0) continue;
            if (fabsf(ActorLocation(a).Z - p.location.Z) > kOtherLayerZ) continue;
            const float d = Dist(ActorLocation(a), p.location) - 2e6f;
            if (d < best) best = d, g_exploreTo = a;
        }
        // Little Sister vents first (unless far from the last objective) (the first one in Education is where her Big Daddy shows up, 10:35).
        for (void* a : FindObjectsOfClass("Actor", "GathererVent", 64)) {
            if (g_visited.count(a) || !ActorLive(a) || ObjectPath(a).compare(0, pre.size(), pre) != 0) continue;
            const float dl = g_lastGoalValid ? Dist(ActorLocation(a), g_lastGoal) : 0.f;
            if (dl > 3000.f || fabsf(ActorLocation(a).Z - p.location.Z) > kOtherLayerZ) continue;
            const float d = Dist(ActorLocation(a), p.location) - 1e6f;
            if (d < best) best = d, g_exploreTo = a;
        }
        // Reachable on foot over the path network, or it is skipped (04:55: TriggerVolume13, 10000 uu across and 2500
        // down on the real level, was picked from the view copy; with no route the 25 s cheat teleported the host there).
        // Booty is exempt (the sister walks; NearestNodes already checked it).
        if (g_exploreTo && !IsBooty(g_exploreTo)) {
            std::vector<FVector> route;
            if (!AStar(p.location, ActorLocation(g_exploreTo), route)) {
                Log("ap: explore: %s has no route from here: skipped", ObjectPath(g_exploreTo).c_str());
                g_visited.insert(g_exploreTo);
                g_exploreTo = nullptr;
            }
        }
        if (g_exploreTo) {
            g_exploreSince = g_now;
            g_exploreDist = Dist(ActorLocation(g_exploreTo), p.location);
            Log("ap: explore: no objective, %d live trigger volumes; next %s at %s", live, ObjectPath(g_exploreTo).c_str(),
                V3(ActorLocation(g_exploreTo)).c_str());
        }
    }
    if (!g_exploreTo) return false;
    g.valid = true;
    g.actor = IsBooty(g_exploreTo) ? g_exploreTo : nullptr;  // an ADAM corpse is gathered from; a volume walked into
    g.loc = ActorLocation(g_exploreTo);
    g.name = "explore " + ObjectPath(g_exploreTo);
    return true;
}


// A quest done by dealing with the level's Little Sisters (Gallery GAL_ResolveSisters: an objective per sister saved or
// harvested; its scripts only name 'player'). In order: the adopted sister's gathers (ADAM corpses), picking her up again
// after a gather, the nearest vent (Use there = rescue); with none adopted, the nearest sister's Big Daddy (Fight takes it
// on within 1200 uu), then the sister herself once he is dead (Adopt at the objective).
// Education's first sister is the tutorial: EDU_PickUpLittleSister (adopt), EDU_GatherFromBodies (2 gathers: the ADAM for
// the Incinerate buy), EDU_GetToTheVent, EDU_HarvestOrSave (the choice at the vent). Round 21 the bot followed their
// GPS / scripts instead, cheated past the gathers and stood at the vent with no sister on its back.
static bool IsSisterQuest(const std::string& qn) {
    return qn.find("ResolveSisters") != std::string::npos || qn == "EDU_PickUpLittleSister" || qn == "EDU_GatherFromBodies" ||
           qn == "EDU_GetToTheVent" || qn == "EDU_HarvestOrSave";
}
static bool SisterHuntGoalScan(const LocalPlayer& p, Goal& g);
// Object scans are slow (01:50: 15 s of every 30 s): the pick is redone once a second, or when it is gone.
static bool SisterHuntGoal(const LocalPlayer& p, Goal& g) {
    static float at = -1e9f;
    static Goal last;
    static bool had = false;
    if (g_now - at < 1.f && (!had || (last.actor && ActorLive(last.actor)))) {
        if (had) g = last, g.loc = ActorLocation(last.actor);
        return had;
    }
    at = g_now;
    last = Goal{};
    had = SisterHuntGoalScan(p, last);
    if (had) g = last;
    return had;
}
static bool SisterHuntGoalScan(const LocalPlayer& p, Goal& g) {
    const std::string pre = MapPre();
    auto set = [&](void* a, const char* what) {
        g.valid = true;
        g.actor = a;
        g.loc = ActorLocation(a);
        g.name = std::string("sister ") + what + " " + ObjectPath(a);
        return true;
    };
    void* sis = GetObjectProp(p.pawn, "AdoptedGatherer");
    if (sis && !IsHost() && IsNetActive() && SisterOwner(ObjectName(sis)) != LocalPlayerId()) sis = nullptr;  // not mine
    if (sis && ActorLive(sis)) {
        // Sent to a corpse she never starts on within 60 s (02:06-02:08: BreadwinnerBooty10 on a ledge; DeployGatherer
        // every 30 s kept "gathering" true): that corpse is given up, she goes to another.
        static std::map<void*, float> firstSent;
        static unsigned firstSentGen = 0;
        ForgetOnLoad(firstSent, firstSentGen);
        void* dep = GetObjectProp(sis, "AdoptionDeployedBooty");
        // Timed from the first time she is seen sent there (03:36: the corpse loses its ADAM overlay as soon as she starts,
        // and bIsGathering drops between the gather's phases; going by either cut every gather short).
        if (dep && GetBoolProp(sis, "bIsBeingCarried") != 1 && GetBoolProp(sis, "bDoneDeployedGathering") != 1) {
            auto it = firstSent.emplace(dep, g_now).first;
            if (g_now - it->second > 90.f && GetBoolProp(sis, "bIsGathering") != 1 && g_visited.insert(dep).second)
                Log("ap: the Little Sister did not finish at %s in 90 s: another corpse", ObjectPath(dep).c_str());
        }
        if (void* b = SisterGatheringAt(p))
            if (!g_visited.count(b)) return set(b, "gather");
        // GathersRemaining is the sister's own (vent) count; the adoption count is MaxAdoptionGathers - AdoptionGathers.
        int mx = 2, done = 0;
        ReadProp(sis, "MaxAdoptionGathers", mx);
        ReadProp(sis, "AdoptionGathers", done);
        const int left = mx - done;
        if (GetBoolProp(sis, "bIsBeingCarried") != 1) {
            // Set down and not done: guard her while the corpse is still an ADAM corpse and she was sent there less than
            // 60 s ago. Otherwise (01:54: a corpse on a ledge she never reached; 02:26: a gather cut short by a splicer
            // wave, the corpse drained, bDoneDeployedGathering 0) Adopt() does nothing (20-30 tries): she is picked up
            // with bForceAllowPickup (CHEAT) and the next corpse is chosen from the back.
            if (GetBoolProp(sis, "bDoneDeployedGathering") != 1 && dep) {
                auto it = firstSent.find(dep);
                const bool fresh = it == firstSent.end() || g_now - it->second <= 90.f || GetBoolProp(sis, "bIsGathering") == 1;
                if (!g_visited.count(dep) && fresh && left > 0) return set(dep, "gather");
                if (g_visited.insert(dep).second) Log("ap: the Little Sister is done with %s without a finished gather", ObjectPath(dep).c_str());
                static std::pair<void*, void*> forced{};
                const bool on = GetBoolProp(sis, "bForceAllowPickup") == 1 || SetBoolProp(sis, "bForceAllowPickup", true);
                if (forced != std::make_pair(sis, dep)) {
                    forced = {sis, dep};
                    Log("ap: CHEAT bForceAllowPickup on %s (after %s) -> %d", ObjectPath(sis).c_str(), ObjectPath(dep).c_str(), on);
                    // Unstick (test bot): her gathers never finish on some copies (open bug: GatherResourceAction stays
                    // interrupted, its move goal turning, 12-26 Gallery g1). After 3 corpses with none finished she is
                    // counted full, so the run goes on to the vent and the sister quest; the gathers stay open.
                    static std::map<void*, int> unfinished;
                    if (++unfinished[sis] >= 3 && done < mx && WriteProp(sis, "AdoptionGathers", mx))
                        Log("ap: CHEAT AdoptionGathers %d -> %d on %s after %d corpses without a finished gather (to the vent)", done, mx,
                            ObjectPath(sis).c_str(), unfinished[sis]);
                }
            }
            return set(sis, "pick up");
        }
        void* best = nullptr;
        float bd = 1e30f;
        if (left > 0)
            for (void* a : FindObjectsOfClass("Booty", nullptr, 64)) {
                if (g_visited.count(a) || !ActorLive(a) || !IsAdamBooty(a) || ObjectPath(a).compare(0, pre.size(), pre) != 0) continue;
                const FVector l = ActorLocation(a);
                if (NearestNodes(l, 1, 300.f, 150.f).empty()) continue;  // on a ledge or a roof: she cannot walk there
                const float d = Dist(l, p.location);
                if (d < bd) bd = d, best = a;
            }
        if (best) return set(best, "ADAM corpse");
        for (void* v : FindObjectsOfClass("PlacedGathererVent", "", 32)) {
            if (!ActorLive(v) || ObjectPath(v).compare(0, pre.size(), pre) != 0) continue;
            const float d = Dist(ActorLocation(v), p.location);
            if (d < bd) bd = d, best = v;
        }
        return best ? set(best, left > 0 ? "vent (no ADAM corpse left)" : "vent") : false;
    }
    void* best = nullptr;
    float bd = 1e30f;
    // Turns (co-op): the host hands every other orphaned sister to a guest (world.cpp ClaimSister); a sister owned by
    // someone else is theirs alone. A guest bot only goes for the sisters it was given.
    uint8_t guestId = 0;
    for (const PlayerState& r : RemotePlayers())
        if (r.map == g_map && !(r.flags & kPlayerDead)) { guestId = r.id; break; }
    static std::map<std::string, bool> decided;
    static int orphans = 0;
    static std::string decidedMap;
    if (decidedMap != g_map) decidedMap = g_map, decided.clear(), orphans = 0;
    for (void* s : FindObjectsOfClass("Gatherer", "", 32)) {
        if (SisterResolved(s) || ObjectPath(s).compare(0, pre.size(), pre) != 0) continue;
        const uint8_t owner = SisterOwner(ObjectName(s));
        // A guest also goes for a sister nobody has yet (first come: at her it asks the host, world.cpp kind 2), as a
        // person playing the guest would; with a person as host no bot hands sisters out.
        const bool unclaimed = !IsHost() && IsNetActive() && owner == 0 && !SisterClaimed(HostSisterName(s));
        if (IsHost() ? owner != 0 : (owner != LocalPlayerId() && !unclaimed)) continue;
        void* bdy = GetObjectProp(s, "ProtectorEscort");
        float h = 0.f;
        void* t = bdy && ActorLive(bdy) && ReadProp(bdy, "Health", h) && h > 0.f ? bdy : s;
        // The host only hands a sister out once her Big Daddy is down in its game. The guest's own copy can still name a
        // live escort (21:18 Gallery: Bouncer0's ProtectorEscort was SpawnedBouncer_Gallery3 here, Gallery0 on the host),
        // and the guest bot never went for her. Ownership is the host's word: she is reachable. An unclaimed one: her
        // Big Daddy here first (his death is the host's, through this guest's hits on his replica).
        if (!IsHost() && !unclaimed) t = s;
        if (t == s && GetBoolProp(s, "bHidden") == 1) continue;  // in her vent, no Big Daddy: not reachable now
        if (IsHost() && t == s && guestId && IsNetActive() && !decided.count(ObjectName(s))) {
            decided[ObjectName(s)] = true;
            if (orphans++ % 2 == 1) {
                ClaimSister(ObjectName(s), guestId);
                Log("ap: %s is player %u's turn: left to it", ObjectPath(s).c_str(), guestId);
                continue;
            }
            Log("ap: %s is my turn", ObjectPath(s).c_str());
        }
        const float d = Dist(ActorLocation(t), p.location);
        if (d < bd) bd = d, best = t;
    }
    if (!best) return false;
    return set(best, IsA(best, "Gatherer") ? "adopt" : "Big Daddy");
}

bool g_saveWanted = false;
float g_savedAt = -1e9f;
double g_lt[4] = {};  // LeadTick profile: ReadGoal, sister, explore (ms)
double QpcMs() {
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return c.QuadPart * 1000.0 / f.QuadPart;
}
// What a Gatherer's Garden purchase would have done once its quest is cheated complete: the plasmid, the next quest.
// Both CompleteQuest cheats call it (20:38 the no-progress one completed EDU_PurchaseIncinerate without it).
// The level's own exit (Ghetto ExitLevelScript -> ActionChangeLevel6, persist): latentExecute travels with the
// inventory kept, as the real train does (23:17: Ghetto -> RedLight with drill, rivets, camera, shotgun, plasmids).
// Used after an exit quest had to be cheated, because then the train never leaves.
static bool RunLevelExit() {
    void* best = nullptr;
    for (void* a : FindObjectsOfClass("ActionChangeLevel", "", 16)) {
        void* sc = GetObjectProp(a, "parentScript");
        const int ol = sc ? FindPropertyOffset(sc, "Label") : -1;
        std::string label = ol >= 0 ? NameEntryText(*reinterpret_cast<FNameValue*>(static_cast<uint8_t*>(sc) + ol)) : "";
        for (auto& c : label) c = static_cast<char>(tolower(c));
        if (label.find("exit") != std::string::npos || label.find("train") != std::string::npos) { best = a; break; }
    }
    if (!best) {  // no "exit"/"train" label: list them, take a lone one
        auto all = FindObjectsOfClass("ActionChangeLevel", "", 16);
        for (void* a : all) {
            void* sc = GetObjectProp(a, "parentScript");
            Log("ap: level exit candidate %s (script %s)", ObjectPath(a).c_str(), sc ? ObjectPath(sc).c_str() : "-");
        }
        if (all.size() == 1) best = all[0];
    }
    if (!best) return false;
    uint8_t parms[16] = {};
    const int size = FunctionParmsSize(best, L"latentExecute");
    const bool ok = size >= 0 && size <= 16 && CallFunction(best, L"latentExecute", parms, static_cast<size_t>(size));
    Log("ap: CHEAT level exit %s.latentExecute -> %d", ObjectPath(best).c_str(), ok);
    return ok;
}
static void PurchaseFollowUp(const LocalPlayer& p, void* qm, const std::string& qn) {
    if (qn.find("ExitLevel") != std::string::npos || qn.find("GetToTrain") != std::string::npos) RunLevelExit();
    // TestAddAvailablePlasmid: AddAvailablePlasmid opens the gene bank screen, which then cannot be closed.
    static const struct { const char* quest; const char* plasmid; const char* next; } kBuys[] = {
        {"EDU_PurchaseIncinerate", "IncinerationBasicPlasmid", "EDU_ThawFrozenDoor"},
        // Not purchases, but the same shape: a step the autopilot can't do whose next quest only its success starts.
        {"GTO_GetCamera1", nullptr, "GTO_GetCamera2"},  // touching the locked clinic door starts "find the code"
        {"GTO_GetCamera2", nullptr, "GTO_GetCamera3"},  // the code found: back to the clinic keypad
    };
    for (const auto& b : kBuys) {
        if (qn != b.quest) continue;
        FNameValue pn, nn;
        uint8_t pp[12] = {};
        if (b.plasmid && LookupName(b.plasmid, pn)) {
            memcpy(pp, &pn, sizeof(pn));
            pp[8] = 1;
            Log("ap: CHEAT TestAddAvailablePlasmid(%s) -> %d", b.plasmid, CallFunction(p.pawn, L"TestAddAvailablePlasmid", pp, 12));
        }
        uint8_t qp[16] = {};
        if (LookupName(b.next, nn)) {
            memcpy(qp, &nn, sizeof(nn));
            qp[8] = 1;
            Log("ap: CHEAT InitiateQuest(%s) -> %d", b.next, CallFunction(qm, L"InitiateQuest", qp, 16));
            uint8_t ap[12] = {};
            memcpy(ap, &nn, sizeof(nn));
            ap[8] = 1;
            Log("ap: CHEAT SetQuestActive(%s) -> %d", b.next, CallFunction(qm, L"SetQuestActive", ap, 12));
        }
        return;
    }
    // A cheat-completed main-line step: its own follow-up (often a ReplaceQuest in the script the real action runs) never
    // happens, so start the next open main-line step that is not its child (00:40: RL_FindTheCode cheated, nothing active,
    // and the parent RL_EnterDionysusPark sent the host back to the start).
    size_t at = SIZE_MAX;
    for (size_t i = 0; i < sizeof(kMainLine) / sizeof(kMainLine[0]); ++i)
        if (qn == kMainLine[i]) at = i;
    bool laterHere = false;  // a later main-line step of this level still exists as a Quest object on this map
    for (size_t i = at + 1; at != SIZE_MAX && i < sizeof(kMainLine) / sizeof(kMainLine[0]); ++i) {
        void* found = nullptr;
        for (void* c : FindObjectsOfClass("Quest", kMainLine[i], 4))
            if (ObjectName(c) == kMainLine[i]) found = c;
        const std::string pre = qn.substr(0, qn.find('_') + 1);
        if (found && std::string(kMainLine[i]).compare(0, pre.size(), pre) == 0) laterHere = true;
        if (!found || GetBoolProp(found, "Completed") == 1) continue;
        FNameValue pn{}, nn{};
        if (ReadProp(found, "ParentName", pn) && NameEntryText(pn) == qn) continue;
        if (!LookupName(kMainLine[i], nn)) break;
        uint8_t qp[16] = {};
        memcpy(qp, &nn, sizeof(nn));
        qp[8] = 1;
        const bool a = CallFunction(qm, L"InitiateQuest", qp, 16);
        uint8_t ap[12] = {};
        memcpy(ap, &nn, sizeof(nn));
        ap[8] = 1;
        Log("ap: after the cheated %s: CHEAT start the next main-line step %s (InitiateQuest %d, SetQuestActive %d)", qn.c_str(),
            kMainLine[i], a, CallFunction(qm, L"SetQuestActive", ap, 12));
        return;
    }
    // The last step of this level was cheated and the level's own exit never runs (05:50: ABY_GoToFontaineOffice
    // cheated; ABY_LeaveTheAbyss has no Quest object on Abyss, so nothing was left to start): take the level exit.
    if (at != SIZE_MAX && !laterHere) {
        Log("ap: %s was this level's last main-line step: level exit", qn.c_str());
        RunLevelExit();
    }
}

// ---- plasmids the story needs (pass 2 Education, 2026-12-25) ------------------------------------------------------
// EDU_ThawFrozenDoor ends on MessageRAReacted from the TrainDoorIce label (Script766): IceMeltable_BulgeLarge1/2 carry
// ReactionNotifyScriptingSystem in DamagedReactions (threshold 1), the icicles only an effect. Pass 1 and the first
// pass-2 run "used" the icicles for 90 s and cheat-completed the step. A cast is pc.UseActiveAbility, then
// UseActiveAbilityRelease (BeginFiring(alt) only fires the weapon: EVE stayed 92); it cost 45 EVE (92 -> 47, 09:40).
// The selected plasmid is ShockPlayer.UISelectAbilityClass(<Ability class>) (ActiveAbility read back).
static bool PlasmidNameCall(void* pawn, const wchar_t* fn, const char* plasmid) {
    FNameValue nv;
    uint8_t q[12] = {};
    if (!LookupName(plasmid, nv)) return false;
    memcpy(q, &nv, sizeof(nv));
    return FunctionParmsSize(pawn, fn) == 12 && CallFunction(pawn, fn, q, 12) && (q[8] & 1);
}
// Available, equipped (a free plasmid slot, else the last one: the gene bank's job, done without its screen) and
// selected. False when the player does not have it.
static bool ReadyPlasmid(const LocalPlayer& p, const char* plasmid, const char* ability) {
    if (!p.pawn || !PlasmidNameCall(p.pawn, L"IsPlasmidAvailable", plasmid)) return false;
    if (!PlasmidNameCall(p.pawn, L"IsPlasmidEquipped", plasmid)) {
        uint8_t t[8] = {};
        int used = CallFunction(p.pawn, L"NumEquippedPlasmids", t, 8) ? *reinterpret_cast<int32_t*>(t + 4) : 0;
        memset(t, 0, sizeof(t));
        int slots = CallFunction(p.pawn, L"GetNumTrackSlots", t, 8) ? *reinterpret_cast<int32_t*>(t + 4) : 0;
        // GetNumTrackSlots(0) read 0 on Education (10:18: Incinerate replaced Electro Bolt in slot 0); the always-unlocked
        // count (3 there) is the floor.
        int base = 0;
        ReadProp(p.pawn, "NumAlwaysUnlockedPlasmidSlots", base);
        if (slots < base) slots = base;
        const int32_t slot = used < slots ? used : (slots > 0 ? slots - 1 : 0);
        FNameValue nv;
        uint8_t e[24] = {};
        if (LookupName(plasmid, nv)) {
            memcpy(e, &nv, sizeof(nv));
            memcpy(e + 8, &slot, 4);
            const int size = FunctionParmsSize(p.pawn, L"TestEquipPlasmid");
            CallFunction(p.pawn, L"TestEquipPlasmid", e, size > 0 && size <= 24 ? static_cast<size_t>(size) : 12);
        }
        Log("ap: equip %s in plasmid slot %d (%d used of %d; the gene bank's step, no screen) -> %d", plasmid, slot, used, slots,
            PlasmidNameCall(p.pawn, L"IsPlasmidEquipped", plasmid));
    }
    void* cls = FindLoadedClass(ability);
    if (!cls) return false;
    if (GetObjectProp(p.pawn, "ActiveAbility") != cls) {
        CallFunction(p.pawn, L"UISelectAbilityClass", &cls, 4);
        // The UI select never took in any log (12-30 WelcomeBack: a guest stood at the TV jam selecting Telekinesis for
        // minutes); SetActiveAbilityClass(class, true) does.
        if (GetObjectProp(p.pawn, "ActiveAbility") != cls && FunctionParmsSize(p.pawn, L"SetActiveAbilityClass") == 8) {
            struct { void* c; int32_t b; } a{cls, 1};
            CallFunction(p.pawn, L"SetActiveAbilityClass", &a, sizeof(a));
        }
        Log("ap: select %s -> %d", ability, GetObjectProp(p.pawn, "ActiveAbility") == cls);
    }
    return GetObjectProp(p.pawn, "ActiveAbility") == cls;
}
float g_castAt = -1e9f;  // last plasmid cast at a story goal (holds the no-progress cheats)
static bool g_castHeld = false;
static float g_castHeldAt = 0.f;
// One cast: press, release 0.4 s later (called every frame while casting; Face first).
static void CastTick(const LocalPlayer& p, float every) {
    if (g_castHeld && g_now - g_castHeldAt > 0.4f) {
        CallFunction(p.controller, L"UseActiveAbilityRelease");
        g_castHeld = false;
    }
    if (!g_castHeld && g_now - g_castAt > every) {
        float eve = 0.f;
        CallFunction(p.pawn, L"GetBioAmmo", &eve, 4);
        float mx = 100.f;
        CallFunction(p.pawn, L"GetMaxBioAmmo", &mx, 4);
        if (eve < 0.5f * mx) {  // test cheat like the full magazine in fights: the bot does not hunt EVE hypos for this
            float d = mx - eve, after = 0.f;
            CallFunction(p.pawn, L"AddBioAmmo", &d, sizeof(d));
            CallFunction(p.pawn, L"GetBioAmmo", &after, 4);
            static float saidAt = -1e9f;
            if (g_now - saidAt > 60.f) saidAt = g_now, Log("ap: CHEAT EVE %.0f -> %.0f (max %.0f) for a story cast", eve, after, mx);
        }
        CallFunction(p.controller, L"UseActiveAbility");
        g_castHeld = true, g_castHeldAt = g_now, g_castAt = g_now;
    }
}
// A goal that only a plasmid ends: {goal class, or "" and the goal's Label; plasmid, ability}.
// WelcomeBack WEL_BigDoorLock (2026-12-25): the big door is jammed by a TV in its gears (Label DoorGearJam, made
// telekinesis-able by Script134 'Moment_GearJammer'). The step ends in Script247 'Action_PlayerTKGearJam', run by
// Script268 on MessageTelekinesisStartedPullingActor (the pull's stand-in, Label SpecialFakeTKObject). Use and Electro
// Bolt on the power panels did nothing, and two runs cheat-completed it (CompleteQuest, then Script26).
static const struct { const char* cls; const char* label; const char* plasmid; const char* ability; } kCastGoals[] = {
    {"IceMeltable_Bulge", "", "IncinerationBasicPlasmid", "IncinerationBasicAbility"},
    {"IceMeltable_BulgeLarge", "", "IncinerationBasicPlasmid", "IncinerationBasicAbility"},
    {"IcicleMeltable", "", "IncinerationBasicPlasmid", "IncinerationBasicAbility"},
    {"", "DoorGearJam", "TelekinesisBasicPlasmid", "TelekinesisBasicAbility"},
};
static std::string ActorLabel(void* a) {
    const int off = a ? FindPropertyOffset(a, "Label") : -1;
    return off >= 0 ? NameEntryText(*reinterpret_cast<FNameValue*>(static_cast<uint8_t*>(a) + off)) : "";
}
static bool CastGoalMatches(void* goal, const char* cls, const char* label) {
    return *cls ? IsA(goal, cls) : ActorLabel(goal) == label;
}
// A cast goal whose plasmid the player does not have yet (the gear jam before the pneumo tube's Telekinesis).
static bool CastGoalLacksPlasmid(const LocalPlayer& p, void* goal) {
    for (const auto& c : kCastGoals)
        if (goal && CastGoalMatches(goal, c.cls, c.label)) return !p.pawn || !PlasmidNameCall(p.pawn, L"IsPlasmidAvailable", c.plasmid);
    return false;
}
// !ap cast <label>: the cast goal by that Label for 15 s, whatever the objective (test).
static void* g_castCmd = nullptr;
static float g_castCmdAt = -1e9f;
// True while it holds the bot: within 1500 uu of a goal of those classes, in sight: face it and cast.
static bool CastAtGoal(const LocalPlayer& p, void* goal, float dGoal) {
    if (g_castCmd && g_now - g_castCmdAt < 15.f && ObjectInGObjects(g_castCmd) && ActorLive(g_castCmd))
        goal = g_castCmd, dGoal = Dist(ActorLocation(g_castCmd), p.location);
    else
        g_castCmd = nullptr;
    if (g_zapTarget) {
        if (!ObjectInGObjects(g_zapTarget) || !ActorLive(g_zapTarget) || g_now - g_zapSince > 8.f ||
            Dist(ActorLocation(g_zapTarget), p.location) > 1500.f) {
            g_zapTarget = nullptr;
        } else if (ReadyPlasmid(p, "ElectroBoltBasicPlasmid", "ElectroBoltBasicAbility")) {
            static void* said = nullptr;
            if (said != g_zapTarget) said = g_zapTarget, Log("ap: Use did nothing on %s: casting Electro Bolt at it", ObjectPath(g_zapTarget).c_str());
            Face(p, ActorLocation(g_zapTarget), true);
            CastTick(p, 2.f);
            return true;
        } else {
            g_zapTarget = nullptr;
        }
    }
    if (!goal || dGoal > 1500.f || !ActorLive(goal)) return false;
    for (const auto& c : kCastGoals) {
        if (!CastGoalMatches(goal, c.cls, c.label)) continue;
        static void* said = nullptr;
        if (HasLineOfSight(p, ActorLocation(goal)) != 1 && dGoal > 400.f) return false;  // walk closer first
        if (!ReadyPlasmid(p, c.plasmid, c.ability)) {
            if (said != goal) said = goal, Log("ap: %s needs %s, which I do not have", ObjectPath(goal).c_str(), c.plasmid);
            return false;
        }
        // Casts that did nothing for 20 s (12-30 WelcomeBack: 2 min at 572 uu through the mesh before the gear jam):
        // walk up to 300 uu, then cast again.
        static void* castGoal = nullptr;
        static float castSince = 0.f;
        if (castGoal != goal) castGoal = goal, castSince = g_now;
        // Every 35 s: 20 s of casts, then 15 s of walking closer (when farther than 300 uu).
        const float cyc = std::fmod(g_now - castSince, 35.f);
        if (g_now - castSince > 20.f && cyc >= 20.f && dGoal > 300.f) {
            static float saidCloser = -1e9f;
            if (g_now - saidCloser > 30.f)
                saidCloser = g_now, Log("ap: casting at %s did nothing for %.0f s at %.0f uu: walking closer", ObjectPath(goal).c_str(),
                                        g_now - castSince, dGoal);
            return false;
        }
        if (said != goal) said = goal, Log("ap: casting %s at %s (%.0f uu)", c.plasmid, ObjectPath(goal).c_str(), dGoal);
        // The origin can sit under the floor or inside other geometry (12-30 Education: the door ice's origin is 50 uu
        // under the floor; 8 min of casts hit the ice in front, never it). Each 10 s of casting aims a bit higher.
        auto aim = ActorLocation(goal);
        static const float kLift[4] = {0.f, 80.f, 160.f, 40.f};
        aim.Z += kLift[static_cast<int>((g_now - castSince) / 10.f) & 3];
        Face(p, aim, true);
        CastTick(p, 2.5f);
        return true;
    }
    return false;
}

// Research steps (Ghetto pass 2: GTO_ResearchBrutes* end on MessageResearchLevelCompleted, and after a brute was
// killed unfilmed the game asks for its corpse, GTO_ResearchBruteCorpses, 11:08): the Research Camera is selected and
// fired at the goal pawn. A live one: the recording is started (fire 0.5 s once in 12 s) and the fight goes on with the
// weapon before; a corpse: photographed (fire held while facing it).
static bool ResearchAtGoal(const LocalPlayer& p, void* goal, float dGoal) {
    if (!goal || dGoal > 1000.f || !IsA(goal, "Pawn")) return false;
    // Only what the step asks for (11:18-11:21 the bot stood filming SMGTurret_Ghetto0 and the doormen during
    // GTO_ResearchBrutes2): brutes for the brute steps, splicers (not machines) for the splicer step.
    const std::string q = ActiveQuestName(p), cn = ClassName(goal);
    if (q.find("Research") == std::string::npos) return false;
    if (q.find("Brute") != std::string::npos ? cn.find("Brute") == std::string::npos
                                              : (cn.find("Spawned") == std::string::npos || cn.find("Turret") != std::string::npos))
        return false;
    // The held camera has no Owner or Instigator (11:15: both None); this copy's world has one camera, the player's.
    // Looked up once in 5 s (each tick it was 3300 class scans in 30 s).
    static void* cam = nullptr;
    static float camAt = -1e9f;
    if (g_now - camAt > 5.f || (cam && !ObjectInGObjects(cam))) {
        camAt = g_now, cam = nullptr;
        for (void* o : FindObjectsOfClass("PlayerResearchVideoCamera", "", 8))
            if (ActorLive(o) && ObjectPath(o).compare(0, g_map.size() + 1, g_map + ".") == 0) cam = o;
    }
    if (!cam) return false;
    static void* prev = nullptr;
    static float startedAt = -1e9f;
    static void* said = nullptr;
    static int selTries = 0;
    static float selAt = -1e9f;
    void* cur = GetObjectProp(p.pawn, "CrtWeapon");  // ShockPlayer's held weapon (there is no "Weapon": 11:33)
    const bool live = IsLiveEnemy(goal);
    if (live && g_now - startedAt > 1.5f && g_now - startedAt < 12.f) {  // recording runs: fight with the weapon before
        static float backAt = -1e9f;
        if (cur == cam && prev && prev != cam && g_now - backAt > 3.f) {
            backAt = g_now;
            CallFunction(p.controller, L"SwitchToPreviousWeapon", nullptr, 0);
        }
        return false;
    }
    if (said != goal) said = goal, Log("ap: research %s with the camera (%s, %.0f uu)", ObjectPath(goal).c_str(), live ? "live" : "corpse", dGoal);
    if (cur != cam) {
        // UISelectWeapon refuses the camera (11:40: -> 1, still the rivet gun 4 s later); the game's own "previous
        // weapon" key takes it (11:42), so the camera is made the previous weapon and that switch is pressed.
        if (g_now < selAt) return false;
        if (g_now - selAt > 2.f) {
            if (++selTries > 4) {  // not taken: fight on with the gun, try again in 12 s
                selTries = 0, selAt = g_now + 10.f;
                Log("ap: research: the camera is not taken (held %s): fighting on", cur ? ObjectName(cur).c_str() : "-");
                return false;
            }
            if (g_firing) CallFunction(p.pawn, L"CeaseFiring"), g_firing = false;  // a held trigger blocks the switch
            selAt = g_now, prev = cur;
            WriteProp<void*>(p.pawn, "PrevWeapon", cam);
            Log("ap: research: camera via SwitchToPreviousWeapon -> %d",
                CallFunction(p.controller, L"SwitchToPreviousWeapon", nullptr, 0));
        }
        return true;
    }
    selTries = 0;
    Face(p, ActorLocation(goal), true);
    // One press: 0.5 s down, then released (the fire was held for good while this returned before Fight's own
    // release, 11:49-11:51: no recording and no damage). A corpse is photographed again every 4 s.
    if (g_firing && g_now > g_fireUntil) CallFunction(p.pawn, L"CeaseFiring"), g_firing = false;
    if (!g_firing && g_now - startedAt > (live ? 12.f : 4.f)) {
        uint8_t alt[4] = {};
        const bool ok = CallFunction(p.pawn, L"BeginFiring", alt, FunctionParmsSize(p.pawn, L"BeginFiring") == 4 ? 4 : 0);
        g_firing = true, g_fireUntil = g_now + 0.5f, startedAt = g_now;
        Log("ap: research: filming %s -> %d", ObjectPath(goal).c_str(), ok);
    }
    g_castAt = g_now;  // holds the no-progress cheats like a story cast
    return true;
}

static bool DashAtGoal(const LocalPlayer& p, void* goal, float dGoal) {
    if (!goal || dGoal > 700.f) return false;
    const std::string q = ActiveQuestName(p);
    bool want = false;
    for (const char* k : kDashQuests) want |= q == k;
    if (!want) return false;
    static void* drill = nullptr;
    static float drillAt = -1e9f;
    if (g_now - drillAt > 5.f || (drill && !ObjectInGObjects(drill))) {
        drillAt = g_now, drill = nullptr;
        for (void* o : FindObjectsOfClass("PlayerDrill", "", 8))
            if (ActorLive(o) && ObjectPath(o).compare(0, g_map.size() + 1, g_map + ".") == 0) drill = o;
    }
    if (!drill) return false;
    static void* said = nullptr;
    if (said != goal) said = goal, Log("ap: drill dash at %s for %s (%.0f uu)", ObjectPath(goal).c_str(), q.c_str(), dGoal);
    if (GetObjectProp(p.pawn, "CrtWeapon") != drill) {
        if (g_firing) CallFunction(p.pawn, L"CeaseFiring"), g_firing = false;
        SelectWeapon(p, drill);
        return true;
    }
    Face(p, ActorLocation(goal), true);
    if (!g_firing) {
        uint8_t alt[4] = {};
        CallFunction(p.pawn, L"BeginFiring", alt, FunctionParmsSize(p.pawn, L"BeginFiring") == 4 ? 4 : 0);
        g_firing = true;
    }
    g_fireUntil = g_now + 0.5f;
    static float dashAt = -1e9f;
    if (g_now - dashAt > 3.f) {
        dashAt = g_now;
        Log("ap: drill dash: DashButtonPressed -> %d", CallFunction(p.pawn, L"DashButtonPressed", nullptr, 0));
    }
    g_castAt = g_now;  // holds the no-progress cheats like a story cast
    return true;
}

// Gatherer's Garden (GrowthStation, a VendingStation): its menu is native Flash the bot cannot drive. What a purchase
// does is give the item (MessageReceivedInventory: Script700 'QuestLine_BuyIncinerate' completes EDU_PurchaseIncinerate
// and starts EDU_ThawFrozenDoor itself) and take the ADAM. The bot does that at the machine: the plasmid from the
// station's VendingLootSpec (Education_Growth's first entry is Plasmids.IncinerationBasicPlasmid), and the ADAM taken by
// hand. Logged as BUY (no menu); the step it ends is a
// logged CHEAT (below).
// True when the script and every script it runs (the *ExecuteScript actions, by label, 3 deep) holds no
// ActionAwardAchievement and no ActionEndGame: the only scripts the bot runs itself.
static bool ScriptChainSafe(void* sc, int depth = 0) {
    if (!sc) return true;
    if (depth > 3) return false;
    const std::string pre = ObjectPath(sc) + ".";
    for (void* o : FindObjectsOfClass("Action", "", 200000)) {
        if (ObjectPath(o).compare(0, pre.size(), pre) != 0) continue;
        const std::string cn = ClassName(o);
        // An achievement action the test block has disabled (achievements.cpp: bIsEnabled 0) never awards: skipped
        // like any disabled action (12-30 Ghetto: Script1043, the splicer photo script that starts the next step,
        // holds one).
        if (cn == "ActionAwardAchievement" && GetBoolProp(o, "bIsEnabled") == 0) continue;
        if (cn == "ActionAwardAchievement" || cn == "ActionEndGame") {
            Log("ap: script %s holds %s: not run by the bot", ObjectPath(sc).c_str(), cn.c_str());
            return false;
        }
        FNameValue t{};
        if (cn.find("ExecuteScript") == std::string::npos || !ReadProp(o, "targetScript", t)) continue;
        const std::string lb = NameEntryText(t);
        for (void* s2 : FindObjectsOfClass("Script", "", 20000))
            if (s2 != sc && _stricmp(ScriptLabel(s2).c_str(), lb.c_str()) == 0 && !ScriptChainSafe(s2, depth + 1)) return false;
    }
    return true;
}
// Runs a level script's own top-level actions in order (Action.latentExecute, as RunLevelExit does for the level
// change), for a script whose message the bot cannot make the game send. Script notes are skipped.
static int RunScriptActions(void* sc) {
    struct { void** data; int32_t num, max; } acts{};
    if (!sc || !ReadProp(sc, "Actions", acts) || !acts.data || acts.num <= 0 || acts.num > 256) return -1;
    if (!ScriptChainSafe(sc)) return -1;
    int ran = 0;
    std::string list;
    for (int i = 0; i < acts.num; ++i) {
        void* a = acts.data[i];
        if (!a || !ObjectInGObjects(a) || IsA(a, "ActionScriptNote")) continue;
        // A disabled action is skipped, as the game's own run does: Ghetto Script296's pair spawn ships with bIsEnabled
        // False (a cut Town Square pair); run anyway, its Rosie took no bullets on any copy (round 17).
        if (GetBoolProp(a, "bIsEnabled") == 0) {
            list += ClassName(a).substr(6) + "(disabled) ";
            continue;
        }
        // Latent waits never end when called outside the script's own state code: Script1212's ActionWait608
        // .latentExecute spun the game thread for good (10:52, hang watchdog). Waits and loops are skipped.
        const std::string acn = ClassName(a);
        if (acn.find("Wait") != std::string::npos || acn.find("Loop") != std::string::npos) {
            list += acn.substr(6) + "(skipped) ";
            continue;
        }
        {  // a nested wait or loop (inside an If) spins the same way
            const std::string sub = ObjectPath(a) + ".";
            bool latent = false;
            for (void* w : FindObjectsOfClass("Action", "", 200000))
                if (ObjectPath(w).compare(0, sub.size(), sub) == 0) {
                    const std::string wc = ClassName(w);
                    latent |= wc.find("Wait") != std::string::npos || wc.find("Loop") != std::string::npos;
                }
            if (latent) {
                list += acn.substr(6) + "(skipped: holds a wait) ";
                continue;
            }
        }
        uint8_t parms[32] = {};
        const int size = FunctionParmsSize(a, L"latentExecute");
        const bool ok = size >= 0 && size <= 32 && CallFunction(a, L"latentExecute", parms, static_cast<size_t>(size));
        ran += ok;
        list += ClassName(a).substr(6) + (ok ? " " : "(x) ");
    }
    Log("ap: ran %d of %d actions of %s '%s': %s", ran, acts.num, ObjectPath(sc).c_str(), ScriptLabel(sc).c_str(), list.c_str());
    return ran;
}
// The level's scripts that wait for "received <item>" (MessageReceivedInventory whose filter has that ActualClass).
static std::vector<void*> ReceivedInventoryScripts(void* itemClass) {
    std::vector<void*> out;
    const std::string pre = MapPre();
    for (void* sc : FindObjectsOfClass("Script", "", 20000)) {
        if (_strnicmp(ObjectPath(sc).c_str(), pre.c_str(), pre.size()) != 0) continue;  // "Redlight" map, "RedLight." objects
        void* mc = GetObjectProp(sc, "scriptMessageClass");
        void* f = GetObjectProp(sc, "messageFilter");
        if (mc && f && ObjectName(mc) == "MessageReceivedInventory" && GetObjectProp(f, "ActualClass") == itemClass) out.push_back(sc);
    }
    return out;
}
// The level's scripts on <message class> triggered by <label> (TriggeredBy holds labels), run as that message would.
static int RunScriptsOnMessage(const char* msgClass, const std::string& label) {
    int n = 0;
    const std::string pre = MapPre();
    for (void* sc : FindObjectsOfClass("Script", "", 20000)) {
        if (_strnicmp(ObjectPath(sc).c_str(), pre.c_str(), pre.size()) != 0) continue;  // "Redlight" map, "RedLight." objects
        void* mc = GetObjectProp(sc, "scriptMessageClass");
        if (!mc || ObjectName(mc) != msgClass) continue;
        bool by = false;
        for (const std::string& x : NameArray(sc, "TriggeredBy")) by |= _stricmp(x.c_str(), label.c_str()) == 0;
        if (by && RunScriptActions(sc) > 0) ++n;
    }
    return n;
}
// Before a quest cheat: the quest's own completing script (depth 0), so what it does besides completing runs too
// (WelcomeBack WEL_BigDoorLock: Script_BigDoor_AfterDinner opens the big door and starts the next step; 16:08 and
// 16:32 CompleteQuest alone left the bot exploring with no quest). True when the quest is over after it.
static bool RunQuestCompletingScript(void* q, const char* why) {
    if (!q) return false;
    FNameValue pn{};
    const std::string parent = ReadProp(q, "ParentName", pn) ? NameEntryText(pn) : "";
    void* sc = nullptr;
    for (const QuestTarget& t : ResolveQuestTargets(ObjectName(q), parent))
        if (t.depth == 0 && t.script && t.why.find("complete(") != std::string::npos) { sc = t.script; break; }
    if (!sc) return false;
    const int ran = RunScriptActions(sc);
    Log("ap: %s: CHEAT ran %s's completing script %s '%s' (%d actions)", why, ObjectName(q).c_str(), ObjectName(sc).c_str(),
        ScriptLabel(sc).c_str(), ran);
    return GetBoolProp(q, "Completed") == 1 || GetBoolProp(q, "Active") != 1;
}
// Steps whose real end is a use the bot may not find: the use's own script, run in its own state code (as `!ap runscript`),
// before any CompleteQuest. Education EDU_KillBigDaddy: CompleteQuest alone left FirstBigDaddy alive and
// FirstLittleSister_A non-interactable (round 21: no sister to adopt, so no gathers, no choice and no ADAM).
static const char* const kUnstickScripts[][2] = {{"EDU_KillBigDaddy", "Switch_KillBigDaddy"}};
static bool RunUnstickScript(void* q, const char* why) {
    if (!q) return false;
    const std::string qn = ObjectName(q), pre = MapPre();
    for (const auto& u : kUnstickScripts) {
        if (qn != u[0]) continue;
        for (void* sc : FindObjectsOfClass("Script", "", 2000)) {
            if (ScriptLabel(sc) != u[1] || ObjectPath(sc).compare(0, pre.size(), pre) != 0) continue;
            NoteMyStoryScript(sc);
            const bool ok = ScriptChainSafe(sc) && GetBoolProp(sc, "bIsExecuting") != 1 && FunctionParmsSize(sc, L"executeFromExec") == 0 &&
                            CallFunction(sc, L"executeFromExec", nullptr, 0);
            Log("ap: %s: CHEAT ran %s's step script %s '%s' in its own state code -> %d", why, qn.c_str(), ObjectName(sc).c_str(), u[1], ok);
            return ok;
        }
    }
    return false;
}
struct FStrRaw { wchar_t* data; int32_t num, max; };
static int ReadStrRaw(const void* o, int off, char* out, int cap) {  // ASCII copy; -1 on a bad read
    __try {
        const FStrRaw f = *reinterpret_cast<const FStrRaw*>(static_cast<const uint8_t*>(o) + off);
        int n = 0;
        if (f.data && f.num > 0 && f.num < cap)
            for (int i = 0; i < f.num && f.data[i]; ++i) out[n++] = static_cast<char>(f.data[i] < 128 ? f.data[i] : '?');
        out[n] = 0;
        return n;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out[0] = 0;
        return -1;
    }
}
static std::string ReadStrAt(const void* o, int off) {
    char b[64];
    if (!o || off < 0 || ReadStrRaw(o, off, b, sizeof(b)) <= 0) return "";
    return b;
}
// The first all-digit string property of an object (a BooleanStatement's constant: RedLight Script_748 tests Keycode == "1919").
static std::string FirstStrProp(const void* o) {
    for (const std::string& l : DescribeProperties(o, "")) {
        if (l.find(" StrProperty @") == std::string::npos) continue;
        const std::string v = ReadStrAt(o, static_cast<int>(strtol(l.c_str() + l.rfind('@') + 1, nullptr, 16)));
        // a keycode is digits only (round 21: the first string here was the statement's editor text "+ Actor")
        if (!v.empty() && v.find_first_not_of("0123456789") == std::string::npos) return v;
    }
    return "";
}
// The game's success path (DoorKeypadControl.OnMovieEvent 'SelectedValue', disassembled): it dispatches
// MessageDoorKeypadUsed(Keycode, DoorLabel = the keypad's Label) through the level's MessageDispatcher. The level's
// keypad script filters on DoorLabel (messageFilter, not TriggeredBy) and then tests the message's Keycode itself:
// RedLight Script_748 'Quest_DoorKeypad_2nddistrict_script' runs Event_ccrawlertraps_script (RL_UseTheDoorCode done,
// MaintDoor_Mover opens) and ActionDoorKeypadUsed(Keycode == "1919"). Running its actions by hand found no script
// (round 20: TriggeredBy is empty) and, with no message, would take the wrong-code branch. Returns the scripts reached
// (-1: no keypad script with a filter for this label, or the message could not be made).
// A MessageDoorKeypadUsed(Keycode, DoorLabel) made as the keypad makes it: MessageDoorKeypadUsed.static.Allocate(context)
// on proto (a keypad script's filter, else the class default object; null: the class default), then construct_StrName.
// Also the host's mirror of a guest's keypad script (triggers.cpp): that script tests the message's Keycode itself, and
// a run with no message takes the wrong-code branch. nullptr if it could not be made.
void* KeypadMsgMake(void* proto, void* context, const std::string& code, const std::string& label) {
    if (!proto) proto = ClassDefaultObject(FindLoadedClass("MessageDoorKeypadUsed"));
    if (!proto || !context || code.empty() || code.size() > 16) return nullptr;
    // MessageDoorKeypadUsed.static.Allocate(self), as the keypad does (the native uses its context's class).
    const int asz = FunctionParmsSize(proto, L"Allocate");
    const int actx = FunctionParamOffset(proto, L"Allocate", "Context");
    const int aret = FunctionParamOffset(proto, L"Allocate", "ReturnValue");
    if (asz <= 0 || asz > 64 || actx < 0 || aret < 0 || aret + static_cast<int>(sizeof(void*)) > asz) return Log("ap: keypad: Allocate not callable (%d)", asz), nullptr;
    alignas(8) uint8_t ap[64] = {};
    *reinterpret_cast<void**>(ap + actx) = context;
    if (!CallFunction(proto, L"Allocate", ap, static_cast<size_t>(asz))) return Log("ap: keypad: Allocate failed"), nullptr;
    void* msg = *reinterpret_cast<void**>(ap + aret);
    if (!msg || ClassName(msg) != "MessageDoorKeypadUsed" || msg == proto) {
        Log("ap: keypad: Allocate gave %s", msg ? ClassName(msg).c_str() : "None");
        return nullptr;
    }
    // construct_StrName(inKeycode, inDoorLabel): the engine copies the string into the message.
    std::wstring wcode(code.begin(), code.end());
    FStrRaw ks{wcode.data(), static_cast<int32_t>(wcode.size() + 1), static_cast<int32_t>(wcode.size() + 1)};
    FNameValue dl{};
    LookupName(label.c_str(), dl);
    const int csz = FunctionParmsSize(msg, L"construct_StrName");
    const int ck = FunctionParamOffset(msg, L"construct_StrName", "inKeycode");
    const int cl = FunctionParamOffset(msg, L"construct_StrName", "inDoorLabel");
    if (csz <= 0 || csz > 64 || ck < 0 || cl < 0 || ck + static_cast<int>(sizeof(FStrRaw)) > csz || cl + static_cast<int>(sizeof(FNameValue)) > csz) return Log("ap: keypad: construct_StrName not callable"), nullptr;
    alignas(8) uint8_t cp[64] = {};
    memcpy(cp + ck, &ks, sizeof(ks));
    memcpy(cp + cl, &dl, sizeof(dl));
    if (!CallFunction(msg, L"construct_StrName", cp, static_cast<size_t>(csz))) return Log("ap: keypad: construct_StrName failed"), nullptr;
    return msg;
}
// The Keycode of a MessageDoorKeypadUsed (digits only; "" if none or not digits).
std::string KeypadMsgCode(const void* msg) {
    const std::string c = ReadStrAt(msg, FindPropertyOffset(msg, "Keycode"));
    return !c.empty() && c.size() <= 16 && c.find_first_not_of("0123456789") == std::string::npos ? c : "";
}
static int DispatchKeypadMessage(void* keypad, const std::string& label) {
    void* proto = nullptr;  // a MessageDoorKeypadUsed (a keypad script's filter, else the class default object): Allocate's context
    std::vector<void*> scripts;
    std::string code = ReadStrAt(keypad, FindPropertyOffset(keypad, "CodeDiscoveredByPlayer"));
    const std::string pre = MapPre();
    for (void* sc : FindObjectsOfClass("Script", "", 20000)) {
        if (_strnicmp(ObjectPath(sc).c_str(), pre.c_str(), pre.size()) != 0) continue;  // "Redlight" map, "RedLight." objects
        void* mc = GetObjectProp(sc, "scriptMessageClass");
        void* f = GetObjectProp(sc, "messageFilter");
        if (!mc || ObjectName(mc) != "MessageDoorKeypadUsed") continue;
        // RedLight Script748 (live, round 21): messageFilter None, TriggeredBy = the keypad's label
        bool mine = false;
        FNameValue dl{};
        if (f) mine = ReadProp(f, "DoorLabel", dl) && _stricmp(NameEntryText(dl).c_str(), label.c_str()) == 0;
        else for (const std::string& x : NameArray(sc, "TriggeredBy")) mine |= _stricmp(x.c_str(), label.c_str()) == 0;
        if (!mine) continue;
        if (f) proto = f;
        scripts.push_back(sc);
        if (code.empty()) {  // not found in the level yet (the code log): the script's own Keycode test constant
            const std::string sub = ObjectPath(sc) + ".";
            for (void* b : FindObjectsOfClass("BooleanStatement", "", 20000))
                if (code.empty() && ObjectPath(b).compare(0, sub.size(), sub) == 0) code = FirstStrProp(b);
        }
    }
    if (!proto && !scripts.empty()) proto = ClassDefaultObject(FindLoadedClass("MessageDoorKeypadUsed"));
    if (!proto || code.empty()) {
        Log("ap: keypad %s: no MessageDoorKeypadUsed script for label '%s' (%zu, code '%s', class default %p)",
            ObjectPath(keypad).c_str(), label.c_str(), scripts.size(), code.c_str(), proto);
        return -1;
    }
    void* msg = KeypadMsgMake(proto, keypad, code, label);
    if (!msg) return -1;
    void* mp[1] = {msg};
    const bool sent = FunctionParmsSize(keypad, L"dispatchMessage") == static_cast<int>(sizeof(void*)) && CallFunction(keypad, L"dispatchMessage", mp, sizeof(mp));
    Log("ap: keypad %s: dispatchMessage(MessageDoorKeypadUsed '%s', %s) -> %d (%zu keypad scripts: %s)", ObjectPath(keypad).c_str(),
        code.c_str(), label.c_str(), sent, scripts.size(), ScriptLabel(scripts[0]).c_str());
    return sent ? static_cast<int>(scripts.size()) : -1;
}
static void EnterKeypadCode(void* keypad, const char* why) {
    g_keypadDone.insert(keypad);
    FNameValue lb{};
    const std::string label = ReadProp(keypad, "Label", lb) ? NameEntryText(lb) : "";
    const int sent = label.empty() ? -1 : DispatchKeypadMessage(keypad, label);
    if (sent > 0) {  // the level's script tests the code and calls KeypadUsed(success) itself (ActionDoorKeypadUsed)
        Log("ap: keypad %s (%s): KEYPAD code entered the game's way (%d scripts reached)", ObjectPath(keypad).c_str(), why, sent);
        return;
    }
    uint8_t ok[4] = {1, 0, 0, 0};
    const bool used = CallFunction(keypad, L"KeypadUsed", ok, sizeof(ok));
    const int ran = label.empty() ? 0 : RunScriptsOnMessage("MessageDoorKeypadUsed", label);
    Log("ap: keypad %s (%s): KEYPAD code found, entered without the screen: KeypadUsed(1) -> %d, %d keypad scripts run",
        ObjectPath(keypad).c_str(), why, used, ran);
}
static const char* const kNextAfterBuy[][2] = {{"EDU_PurchaseIncinerate", "EDU_ThawFrozenDoor"}};
static const struct { const char* quest; const char* item; int adam; } kGardenBuys[] = {
    {"EDU_PurchaseIncinerate", "IncinerationBasicPlasmid", 40},
};
// The game's own pickup path: ShockPlayer.OnPickedUpInventoryItem(ItemClass, Amount) (an event the native inventory code
// calls; disassembled: it ends in dispatchMessage(MessageReceivedInventory(ItemClass, Amount)), which every level script
// gets through its dispatcher: onMessage -> filter -> execute). 1 = called, 0 = failed, -1 = no such event.
static int DispatchReceivedInventory(void* pawn, void* itemClass, int amount) {
    const int size = FunctionParmsSize(pawn, L"OnPickedUpInventoryItem");
    if (size != 8) return -1;
    struct { void* cls; int32_t amount; } parms{itemClass, amount};
    const bool ok = CallFunction(pawn, L"OnPickedUpInventoryItem", &parms, sizeof(parms));
    Log("ap: BUY: OnPickedUpInventoryItem(%s, %d) -> %d (MessageReceivedInventory through the game's dispatcher)",
        ObjectName(itemClass).c_str(), amount, ok);
    return ok ? 1 : 0;
}
// A Gatherer's Garden plasmid purchase at the station within 300 uu: the plasmid (TestAddAvailablePlasmid: GiveItemClass
// opens the gene bank screen for a plasmid, 10:07-10:11 a blank menu every 3 s), the ADAM, then the purchase's
// MessageReceivedInventory through the game's dispatcher. A ReceivedInventory script the dispatch did not reach has its
// actions run by hand (RunScriptActions, chain-checked) and is reported to the story mirror. Returns the purchase scripts
// that ran (-1: not bought).
static int BuyPlasmidAtGarden(const LocalPlayer& p, const char* item, int cost) {
    void* station = nullptr;
    for (void* s : FindObjectsOfClass("GrowthStation", "", 16))
        if (ActorLive(s) && Dist(ActorLocation(s), p.location) < 300.f) station = s;
    if (!station) {
        Log("ap: BUY %s: no Gatherer's Garden within 300 uu", item);
        return -1;
    }
    void* cls = FindLoadedClass(item);
    const int off = CheckedPropOffset(p.pawn, "ADAM", "IntProperty", 4);
    int32_t* adam = off >= 0 ? reinterpret_cast<int32_t*>(static_cast<uint8_t*>(p.pawn) + off) : nullptr;
    if (!cls || !adam) return -1;
    if (*adam < cost) {
        Log("ap: BUY %s at %s: ADAM %d < %d, not bought", item, ObjectPath(station).c_str(), *adam, cost);
        return -1;
    }
    Face(p, ActorLocation(station), true);
    FNameValue pn;
    uint8_t parms[12] = {};
    bool ok = LookupName(item, pn);
    if (ok) {
        memcpy(parms, &pn, sizeof(pn));
        parms[8] = 1;
        ok = CallFunction(p.pawn, L"TestAddAvailablePlasmid", parms, 12);
    }
    const bool has = PlasmidNameCall(p.pawn, L"IsPlasmidAvailable", item);
    if (has) *adam -= cost;
    Log("ap: BUY %s at %s (no menu: TestAddAvailablePlasmid -> %d, available %d), ADAM now %d", item, ObjectPath(station).c_str(), ok,
        has, *adam);
    if (!has) return -1;
    // The purchase's MessageReceivedInventory runs the level's purchase scripts (Script700 'QuestLine_BuyIncinerate':
    // it completes EDU_PurchaseIncinerate, starts EDU_ThawFrozenDoor, and switches TrainDoorIce / KitchenDoorIce to
    // IceWallResistanceSet; without that the door ice stays invulnerable). GiveItemClass and Script.onMessage / execute
    // with the script's own filter did not run it (10:01); the dispatch is tried first, by hand only where it did not reach.
    int ran = 0;
    const std::vector<void*> scs = ReceivedInventoryScripts(cls);
    std::vector<unsigned> before;
    for (void* sc : scs) before.push_back(ScriptExecuteCount(sc));
    const int disp = DispatchReceivedInventory(p.pawn, cls, 1);
    for (size_t i = 0; i < scs.size(); ++i) {
        const bool reached = ScriptExecuteWatched() && ScriptExecuteCount(scs[i]) > before[i];
        Log("ap: BUY: %s '%s' %s", ObjectPath(scs[i]).c_str(), ScriptLabel(scs[i]).c_str(),
            reached ? "ran from the game's dispatch (Script.execute)"
                    : disp == 1 ? "not reached by the dispatch: its actions run by hand" : "no dispatch: its actions run by hand");
        if (reached) {
            ++ran;
            continue;
        }
        NoteMyStoryScript(scs[i]);  // mirrored to the other copies (msg 99) as a real purchase would be
        ran += RunScriptActions(scs[i]) > 0;
    }
    return ran;
}
static bool GardenBuy(const LocalPlayer& p, const std::string& quest) {
    // A gate-test guest buys too (2026-12-26 Education: the guest bot stood at Marker4 for the whole run, the buy was
    // host-only). The level's purchase scripts then run on its copy, and its quest completion goes to the host
    // (parity.cpp OnGuestQuestMsg). The quest cheat fallback below stays the host's.
    if (!p.pawn || !LeadsGoals()) return false;
    for (const auto& b : kGardenBuys) {
        if (quest != b.quest) continue;
        if (PlasmidNameCall(p.pawn, L"IsPlasmidAvailable", b.item)) return false;
        bool atStation = false;
        for (void* s : FindObjectsOfClass("GrowthStation", "", 16))
            if (ActorLive(s) && Dist(ActorLocation(s), p.location) < 300.f) atStation = true;
        if (!atStation) return false;
        static float at = -1e9f;
        if (g_now - at < 10.f) return true;
        at = g_now;
        const int ran = BuyPlasmidAtGarden(p, b.item, b.adam);
        if (ran < 0) return false;
        if (!ran && IsHost()) {
            void* qm = GetObjectProp(p.pawn, "QuestManager");
            FNameValue nv;
            if (qm && LookupName(b.quest, nv)) {
                uint8_t parms[12] = {};
                memcpy(parms, &nv, sizeof(nv));
                parms[8] = 1;
                Log("ap: BUY: no purchase script ran: CHEAT CompleteQuest(%s) -> %d", b.quest,
                    CallFunction(qm, L"CompleteQuest", parms, sizeof(parms)));
                for (const auto& k : kNextAfterBuy)
                    if (quest == k[0] && LookupName(k[1], nv)) {
                        uint8_t qp[16] = {};
                        memcpy(qp, &nv, sizeof(nv));
                        qp[8] = 1;
                        Log("ap: BUY: CHEAT InitiateQuest(%s) -> %d", k[1], CallFunction(qm, L"InitiateQuest", qp, 16));
                        uint8_t ap[12] = {};
                        memcpy(ap, &nv, sizeof(nv));
                        ap[8] = 1;
                        CallFunction(qm, L"SetQuestActive", ap, 12);
                    }
            }
        }
        return true;
    }
    return false;
}

int HasLineOfSight(const LocalPlayer& p, const FVector& to);
void LeadTick(const LocalPlayer& p) {
    double t = QpcMs();
    Goal goal = ReadGoal(p);
    g_lt[0] += QpcMs() - t;
    t = QpcMs();
    // EDU_PickUpLittleSister keeps pointing at her after she is on the player's back (13:07: the look-and-Use at her hit a
    // vending machine): carried means done here; explore (the next ADAM corpse) instead.
    if (goal.valid && goal.actor && goal.actor == GetObjectProp(p.pawn, "AdoptedGatherer") && GetBoolProp(goal.actor, "bIsBeingCarried") == 1)
        goal.valid = false;
    g_goalIsLater = false;
    if (!LeadsGoals()) {  // a guest leads only for its own Little Sister turn (GuestSisterTurn)
        goal = Goal{};
        SisterHuntGoalScan(p, goal);
    } else {
        void* q = ActiveQuestHere(GetObjectProp(p.pawn, "QuestManager"));
        if (q && IsSisterQuest(ObjectName(q))) {
            Goal sg;
            if (SisterHuntGoal(p, sg)) goal = sg;
        }
    }
    // The GPS on a Little Sister outside a sister quest (Gallery 20:45, Bouncer2 orphaned): the turns still decide whose
    // she is. The host went to adopt her itself (Adopt() 9+ tries) while she was never handed out. Through the sister
    // scan (which applies the turns); when she is another player's, the host explores instead.
    if (IsHost() && goal.valid && goal.actor && IsA(goal.actor, "Gatherer") && !IsA(goal.actor, "GathererController") &&
        goal.actor != GetObjectProp(p.pawn, "AdoptedGatherer")) {
        Goal sg;
        if (SisterHuntGoal(p, sg)) goal = sg;
        else {
            static void* said = nullptr;
            if (said != goal.actor) said = goal.actor, Log("ap: the GPS points at %s, not my turn: exploring", ObjectPath(goal.actor).c_str());
            goal = Goal{};
            ExploreGoal(p, goal);
        }
    }
    // A quest with listed targets (kQuestTargets): those first, before its GPS arrow.
    bool listed = false;
    if (LeadsGoals()) {
        void* lq = ActiveQuestHere(GetObjectProp(p.pawn, "QuestManager"));
        if (lq && HasListTargets(ObjectName(lq)) && !IsSisterQuest(ObjectName(lq))) {
            Goal lg;
            // Only a listed target wins over the GPS (WelcomeBack 17:09: with the gear jam skipped until Telekinesis,
            // BigDoorLock's pick was Script26's place behind the shut door, not the GPS at the pneumo tube).
            if (QuestScriptGoal(p, lg) && lg.name.find(" script -> ") != std::string::npos && (g_goalFromList || !goal.valid))
                goal = lg, listed = true;
        }
    }
    if (listed) {
    } else if (!goal.valid && LeadsGoals()) QuestScriptGoal(p, goal);
    // A GPS Marker reached with the quest still active for 15 s: the step may end on a trigger next to it (Eden
    // EnterDecontaminationChamber: Marker143 sits outside the airlock, TriggerRadius30 inside it completes the step;
    // 08:53 the bot stood at the marker until the 60 s quest cheat). Go to the quest's script trigger instead.
    else if (goal.actor && ClassName(goal.actor).find("Marker") != std::string::npos) {
        static void* atMarker = nullptr;
        static float atSince = 0.f;
        const bool atGps = Dist2D(goal.loc, p.location) < 300.f && fabsf(goal.loc.Z - p.location.Z) < 300.f;
        if (!atGps && atMarker != goal.actor) atMarker = nullptr;
        else if (atGps && atMarker != goal.actor) atMarker = goal.actor, atSince = g_now;
        if (atMarker == goal.actor && g_now - atSince > 15.f) {
            Goal sg;
            // Or a switch (Gallery/Ghetto exits: Marker5 / Marker191 by the train doors, the exit is TrainSwitch0 used).
            if (QuestScriptGoal(p, sg) && sg.actor && (ClassName(sg.actor).find("Trigger") != std::string::npos ||
                                                       ClassName(sg.actor).find("Switch") != std::string::npos) &&
                Dist(sg.loc, p.location) < 3000.f) {
                static void* said = nullptr;
                if (said != sg.actor) said = sg.actor, Log("ap: at GPS %s for 15 s, quest still active: walking onto %s", goal.name.c_str(), sg.name.c_str());
                goal = sg;
            }
        }
    }
    // The GPS points at her while she gathers too (13:26: the Use on her right after DeployGatherer): guard the corpse.
    if (void* b = SisterGatheringAt(p); b && !g_visited.count(b)) {
        if (!goal.valid || goal.actor == GetObjectProp(p.pawn, "AdoptedGatherer")) {
            goal.valid = true;
            goal.actor = b;
            goal.loc = ActorLocation(b);
            goal.name = "explore " + ObjectPath(b);
        }
    }
    // Horde: a stalled wave (the last enemies marked, or on the host nothing died for 30 s): hunt the nearest of them, so a
    // real-fight test never idles at the spawn (RedlightChurch 12-27 19:37: both bots stood 8 minutes by a sister vent).
    {
        FVector hl{};
        void* ha = nullptr;
        if (ModesHordeHuntTarget(p.location, hl, ha)) {
            static void* said = reinterpret_cast<void*>(1);
            if (said != ha) said = ha, Log("ap: Horde wave stalled: hunting %s at %s", ha ? ObjectPath(ha).c_str() : "(marked place)", V3(hl).c_str());
            goal = Goal{};
            goal.valid = true;
            goal.actor = ha;
            goal.loc = hl;
            goal.name = std::string("horde hunt ") + (ha ? ObjectPath(ha) : V3(hl));
        }
    }
    g_lt[1] += QpcMs() - t;
    t = QpcMs();
    if (goal.valid) g_noGoalSince = -1.f, g_lastGoal = goal.loc, g_lastGoalValid = true;
    else if (g_noGoalSince < 0.f) g_noGoalSince = g_now;
    // No active quest for 120 s (45 s beat RedLight's own start of RL_GoToTheChurch, 65 s in) (a cheat-completed step whose successor only the real action starts): start the next
    // unfinished quest of the level's main line (CHEAT). Order from the quests' arrows (2026-12-23 22:16).
    if (IsHost()) {

        static float noQuestSince = -1.f;
        void* qm = GetObjectProp(p.pawn, "QuestManager");
        void* q = ActiveQuestHere(qm);
        // Not while a story script holds the input, nor 60 s after (Eden 08:41: the gas cinematic took 3 min, and the
        // 120 s rule started EscapeRoom before the game started the Little Sister part itself).
        if (q || !qm || g_now - g_inputHeldAt < 60.f) noQuestSince = -1.f;
        else if (noQuestSince < 0.f) noQuestSince = g_now;
        else if (g_now - noQuestSince > 120.f) {
            noQuestSince = g_now;
            // Only after the furthest completed step (01:02: RL_EnterDionysusPark2 was done, and the never-completed
            // RL_GoToTheChurch was started again, sending the host back to the level start).
            size_t from = 0;
            for (size_t i = 0; i < sizeof(kMainLine) / sizeof(kMainLine[0]); ++i)
                for (void* c : FindObjectsOfClass("Quest", kMainLine[i], 4))  // this map's steps only
                    if (ObjectName(c) == kMainLine[i] && GetBoolProp(c, "Completed") == 1 && QuestNamesHere().count(kMainLine[i])) from = i + 1;
            for (size_t mi = from; mi < sizeof(kMainLine) / sizeof(kMainLine[0]); ++mi) {
                const char* name = kMainLine[mi];
                auto v = FindObjectsOfClass("Quest", name, 4);
                void* found = nullptr;
                for (void* c : v) if (ObjectName(c) == name) found = c;
                if (!found || GetBoolProp(found, "Completed") == 1 || !QuestNamesHere().count(name)) continue;
                FNameValue nv;
                if (!LookupName(name, nv)) break;
                uint8_t ip[16] = {};
                memcpy(ip, &nv, sizeof(nv));
                ip[8] = 1;
                const bool a = CallFunction(qm, L"InitiateQuest", ip, 16);
                uint8_t ap[12] = {};
                memcpy(ap, &nv, sizeof(nv));
                ap[8] = 1;
                Log("ap: no active quest for 120 s: CHEAT start %s (InitiateQuest %d, SetQuestActive %d)", name, a,
                    CallFunction(qm, L"SetQuestActive", ap, 12));
                break;
            }
        }
    }
    // A quest with no GPS target (GTO_ResearchSplicers: film splicers; GTO_GetCamera4: an unmarked pickup) that stays
    // active 150 s while the autopilot only explores: CHEAT complete it so the story goes on (host).
    {
        static void* lastQ = nullptr;
        void* qm0 = GetObjectProp(p.pawn, "QuestManager");
        void* q0 = ActiveQuestHere(qm0);
        if (q0 != lastQ) {
            lastQ = q0;
            if (g_noGoalSince >= 0.f) g_noGoalSince = g_now;  // 150 s per quest, not since the GPS last showed something
        }
    }
    // A research step on a gate-test guest (12-30 Ghetto GTO_ResearchSplicers: the GPS gives a place, no splicer came
    // near for 6 min): after 150 s on the step it is completed (CHEAT, logged).
    if (g_gateTest && !IsHost()) {
        static void* rq = nullptr;
        static float rqSince = 0.f, rqLastAt = -1e9f;
        void* q = ActiveQuestHere(GetObjectProp(p.pawn, "QuestManager"));
        if (q != rq) rq = q, rqSince = g_now;
        // Not RunQuestCompletingScript: for GTO_ResearchSplicers it picked NAR_TriggerBlockageScript (16:15), not the
        // photograph script. The quest is completed as the host's no-GPS cheat does; the host takes the guest's
        // completion (quest sync). The fight clock is not checked: a security camera in sight kept it fresh.
        FNameValue nv;
        if (q && strstr(ObjectName(q).c_str(), "Research") && g_now - rqSince > 240.f && g_now - rqLastAt > 240.f &&
            LookupName(ObjectName(q).c_str(), nv)) {
            rqLastAt = g_now;
            // The level's own "photographed ... complete" script first (Ghetto Script1043 'PhotographedSplicerCompleteScript'
            // completes the step and starts the next one); CompleteQuest alone left no next quest (16:27).
            // Only the script for this step's subject: GTO_ResearchBrutes3 -> "Brute" (12-30 18:27 it ran the splicer
            // step's Script1043 for a brute step). No such script: CompleteQuest and the next step only.
            std::string subj = ObjectName(q);
            subj = subj.substr(subj.find("Research") + 8);
            while (!subj.empty() && (isdigit(static_cast<unsigned char>(subj.back())) || subj.back() == 's')) subj.pop_back();
            void* photo = nullptr;
            for (void* sc : FindObjectsOfClass("Script", "", 20000)) {
                const std::string lb = ScriptLabel(sc);
                if (!subj.empty() && lb.find(subj) != std::string::npos &&
                    (lb.find("Photographed") != std::string::npos || lb.find("Photoed") != std::string::npos) &&
                    lb.find("Complete") != std::string::npos && ObjectPath(sc).compare(0, MapPre().size(), MapPre()) == 0) {
                    photo = sc;
                    break;
                }
            }
            bool ranOwn = false;
            if (photo) {
                // In its own state code (executeFromExec), not action by action: Script1043's If (global_GTO_Blockage
                // Triggered) holds the next steps (GTO_ResearchBrutes, GTO_FindGrace_2, UnlockMarketScript), and the
                // by-hand run skipped it as "holds a wait" (12-30 17:19: the market stayed locked).
                NoteMyStoryScript(photo);
                ranOwn = ScriptChainSafe(photo) && GetBoolProp(photo, "bIsExecuting") != 1 &&
                         FunctionParmsSize(photo, L"executeFromExec") == 0 && CallFunction(photo, L"executeFromExec", nullptr, 0);
                Log("ap: research step %s with nothing filmed for %.0f s: CHEAT ran %s '%s' in its own state code -> %d",
                    ObjectName(q).c_str(), g_now - rqSince, ObjectPath(photo).c_str(), ScriptLabel(photo).c_str(), ranOwn);
                // Ghetto's skips its CompleteQuestObjective (disabled): the step stays active, so on to CompleteQuest.
            }
            uint8_t parms[12] = {};
            memcpy(parms, &nv, sizeof(nv));
            parms[8] = 1;
            void* qm = GetObjectProp(p.pawn, "QuestManager");
            const std::string qn = ObjectName(q);
            Log("ap: research step %s with nothing filmed for %.0f s: CHEAT CompleteQuest -> %d", qn.c_str(), g_now - rqSince,
                CallFunction(qm, L"CompleteQuest", parms, sizeof(parms)));
            if (!ranOwn) PurchaseFollowUp(p, qm, qn);  // the next main-line step (CompleteQuest alone started none, 16:27)
        }
    }
    if (!goal.valid && IsHost() && g_noGoalSince >= 0.f && g_now - g_noGoalSince > 150.f) {
        static float lastAt = -1e9f;
        void* qm = GetObjectProp(p.pawn, "QuestManager");
        void* q = ActiveQuestHere(qm);
        FNameValue nv;
        if (q && g_now - lastAt > 150.f && !SisterGatheringAt(p) && RunQuestCompletingScript(q, "no GPS target")) lastAt = g_now, q = nullptr;
        if (q && g_now - lastAt > 150.f && !SisterGatheringAt(p) && LookupName(ObjectName(q).c_str(), nv)) {
            lastAt = g_now;
            uint8_t parms[12] = {};
            memcpy(parms, &nv, sizeof(nv));
            parms[8] = 1;
            const std::string qn = ObjectName(q);
            Log("ap: quest %s has no GPS target after %.0f s: CHEAT CompleteQuest -> %d", qn.c_str(), g_now - g_noGoalSince,
                CallFunction(qm, L"CompleteQuest", parms, sizeof(parms)));
            PurchaseFollowUp(p, qm, qn);
            g_noGoalSince = g_now;
        }
    }
    // An unmarked story pickup (GTO_GetCamera4: the research camera) is the goal when the GPS shows nothing.
    if (!goal.valid) {
        for (void* a : FindObjectsOfClass("Pickup", "Research", 8)) {
            if (!ActorLive(a) || GetBoolProp(a, "bHidden") == 1) continue;
            goal.valid = true;
            goal.actor = a;
            goal.loc = ActorLocation(a);
            goal.name = ObjectPath(a);
            break;
        }
    }
    if (!goal.valid && g_now - g_noGoalSince > 20.f) ExploreGoal(p, goal);
    g_lt[2] += QpcMs() - t;
    if (!goal.valid) {
        g_wantAccel = false;
        if (g_now - g_statusAt > 10.f) {
            g_statusAt = g_now;
            Log("ap: no objective (GPS not set) at %s", V3(p.location).c_str());
        }
        return;
    }
    if (goal.name != g_goalName) {
        g_goalName = goal.name;
        g_goalSince = g_now;
        g_planAt = -1e9f;
        Log("ap: objective -> %s at %s (%.0f uu away)", goal.name.c_str(), V3(goal.loc).c_str(), Dist(goal.loc, p.location));
        // A save per new objective (restarts of the watched copies resume from the newest one, not the level start).
        if (goal.name.compare(0, 8, "explore ") != 0 && g_now - g_savedAt > 60.f) g_saveWanted = true;
    }
    // Saved only 20 s after the last fight: both SAVEGAME crashes (11:38 15 s after the Bouncer died, 12:48) came right
    // after fights, with bodies still settling.
    // Nor when the game would not let the player save (GameSaveAllowed: SaveGameOptionDisabled, a busy Little Sister).
    // (The Little Sister save holds of 12-24 are gone: the "Unknown cleanupdestroyed token" save deaths were the pre-save
    // sanitizer writing past the end of AI_CharacterResource objects; see SanitizeDanglingRefs.)
    // Only the host saves: a guest leads only for its Little Sister turn, and its QuickSave then crashed the copy
    // (2026-12-24 15:11:44: QuickSave exception at exe+0x3199d1 right after a trigger snap, the copy died 1 s later).
    if (g_saveWanted && !IsHost()) g_saveWanted = false;
    if (g_saveWanted && g_now - g_lastFightAt > 20.f &&
        GameSaveAllowed()) {
        g_saveWanted = false;
        g_savedAt = g_now;
        Log("ap: progress save (QuickSave) -> %d", SaveWithoutPuppets(p.controller));
    }
    const float dGoal = Dist(goal.loc, p.location);
    // The goal is on the other layer of a stacked level, about above or below us (Eden's Little Sister part: walking
    // into TriggerRadius6 and others drops the player from the view copy to the real level ~7700 uu down, the
    // "reality flash"; the GPS stays up there). The 25 s route cheat lifted the host back every time (05:03, 05:29).
    // For up to 90 s the bot waits for the game instead: it walks to the goal's spot on this layer and looks at the
    // enabled view triggers near it (each for 2 s, once in 20 s). After that the cheats below go on as before.
    if (IsHost() && fabsf(goal.loc.Z - p.location.Z) > 6000.f && Dist2D(goal.loc, p.location) < 4000.f) {
        static float since = -1e9f, lookUntil = 0.f, scanAt = -1e9f;
        static std::string forGoal;
        static void* looking = nullptr;
        static std::map<void*, float> looked;
        static unsigned lookedGen = 0;
        ForgetOnLoad(looked, lookedGen);
        if (forGoal != goal.name || g_now - since > 300.f) {
            forGoal = goal.name, since = g_now;
            Log("ap: %s is %.0f uu %s, on the other layer: waiting up to 90 s for the game to bring me back", goal.name.c_str(),
                fabsf(goal.loc.Z - p.location.Z), goal.loc.Z > p.location.Z ? "up" : "down");
        }
        if (g_now - since < 90.f) {
            if (looking && g_now < lookUntil && ActorLive(looking)) {
                Face(p, ActorLocation(looking), true);
                return;
            }
            looking = nullptr;
            if (g_now - scanAt > 2.f) {
                scanAt = g_now;
                float best = 2500.f;
                const std::string pre = MapPre();
                for (void* t : FindObjectsOfClass("InPlayerViewTrigger", "", 400)) {
                    if (!ActorLive(t) || ObjectPath(t).compare(0, pre.size(), pre) != 0 || GetBoolProp(t, "enabled") != 1) continue;
                    auto it = looked.find(t);
                    if (it != looked.end() && g_now - it->second < 20.f) continue;
                    const float d = Dist(ActorLocation(t), p.location);
                    if (d < best) best = d, looking = t;
                }
                if (looking) {
                    looked[looking] = g_now;
                    lookUntil = g_now + 2.f;
                    Log("ap: other layer: looking at view trigger %s (%.0f uu)", ObjectPath(looking).c_str(), best);
                    return;
                }
            }
            const FVector here{goal.loc.X, goal.loc.Y, p.location.Z};
            if (Dist2D(here, p.location) > 150.f) Steer(p, here, true);
            return;
        }
    }
    // A goal only a plasmid ends (Education's door ice: Incinerate), and a Gatherer's Garden purchase step.
    if (CastAtGoal(p, goal.actor, dGoal)) return;
    if (ResearchAtGoal(p, goal.actor, dGoal)) return;
    if (DashAtGoal(p, goal.actor, dGoal)) return;
    // A keypad that is the step's own goal (Ghetto GTO_GetCamera3: ClinicKeypad) was used and dart-hacked for minutes
    // (10:44-10:46: the combination screen opened and was closed each time; the use counter path never ran). With the
    // level's code found, it is entered without the screen once in 20 s.
    if (goal.actor && dGoal < 300.f && ClassName(goal.actor).find("Keypad") != std::string::npos && KeypadCodeKnown(p)) {
        static float at = -1e9f;
        if (g_now - at > 20.f) {
            at = g_now;
            EnterKeypadCode(goal.actor, "goal");
        }
    }
    {
        void* qm = GetObjectProp(p.pawn, "QuestManager");
        void* q = qm ? GetObjectProp(qm, "ActiveQuest") : nullptr;
        if (q && GardenBuy(p, ObjectName(q))) return;
    }
    // A goal to destroy (Gulag DestroyPipes: DockTube1/2, NonPhysicalReactiveActor, 200 health, DiedReactions ->
    // MessageRAReacted; the bot "used" them for minutes): within 1500 uu and in sight it is shot (face, fire), with the
    // assist hits once 4 s of fire took no health. Not SecurityHackUnits (Abyss's speakers end on a use).
    if (goal.actor && IsA(goal.actor, "ReactiveActor") && !IsA(goal.actor, "Pawn") && !IsA(goal.actor, "SecurityHackUnit") &&
        dGoal < 1500.f) {
        float h = 0.f;
        struct { void* data; int32_t num, max; } died{}, destroyed{};
        ReadProp(goal.actor, "DiedReactions", died);
        ReadProp(goal.actor, "DestroyedReactions", destroyed);
        const bool hasH = ReadProp(goal.actor, "Health", h);
        {
            static void* said = nullptr;
            if (said != goal.actor)
                said = goal.actor, Log("ap: goal %s: reactive, health %d/%.0f, died %d destroyed %d reactions, sight %d", ObjectPath(goal.actor).c_str(),
                                       hasH, h, died.num, destroyed.num, HasLineOfSight(p, ActorLocation(goal.actor)));
        }
        // No sight check: DockTube1/2 sit in the wall (FastTrace to their centre is blocked).
        if (hasH && h > 0.f && (died.num > 0 || destroyed.num > 0)) {
            static void* of = nullptr;
            static float hpWas = 0.f, since = 0.f, hitAt = 0.f;
            if (of != goal.actor) {
                of = goal.actor, hpWas = h, since = g_now;
                Log("ap: shooting the goal %s (health %.0f, %.0f uu)", ObjectPath(goal.actor).c_str(), h, dGoal);
            }
            if (h < hpWas - 0.5f) hpWas = h, since = g_now;
            Face(p, ActorLocation(goal.actor), true);
            if (!g_firing) {
                uint8_t alt[4] = {};
                CallFunction(p.pawn, L"BeginFiring", alt, FunctionParmsSize(p.pawn, L"BeginFiring") == 4 ? 4 : 0);
                g_firing = true;
            }
            g_fireUntil = g_now + 0.6f;
            if (g_now - since > 4.f && g_now - hitAt > 1.f) {
                hitAt = g_now;
                const bool ok = AutopilotHit(goal.actor, false);
                static int n = 0;
                if (n++ < 6) Log("ap: goal %s: assist hit -> %d (health %.0f)", ObjectPath(goal.actor).c_str(), ok, h);
            }
            return;
        }
    }
    // (Abyss's speakers, SecurityHackUnit "Speaker*_DamagerHull", are used, not shot: the Use at 02:53 ended
    // FindSecSolution at once; minutes of fire at them did nothing.)
    // Hard-stuck escalation (host): no objective progress for 60 s (same goal, not 300 uu closer) -> teleport
    // onto the goal; still the same goal 60 s after that -> complete the active quest. Both logged as CHEAT.
    // Not near a Little Sister vent or while she gathers (those take their time).
    if (LeadsGoals()) {
        static std::string pg;
        static float pgBest = 1e9f, pgSince = 0.f;
        static int pgStage = 0;
        if (pg != goal.name) pg = goal.name, pgBest = dGoal, pgSince = g_now, pgStage = 0;
        if (dGoal < pgBest - 300.f) pgBest = dGoal, pgSince = g_now, pgStage = 0;
        if (g_now - g_inputHeldAt < 2.f) pgSince = g_now;  // a scripted scene is not "no progress"
        static float pgCheck = -1e9f;  // a gap in these checks (no objective, popups, the bot off) is not either
        if (g_now - pgCheck > 1.f) pgSince = g_now;
        pgCheck = g_now;
        const bool sisterBusy = SisterGatheringAt(p) != nullptr;
        // Combat holds it off for at most 60 s more: at the Ghetto clinic (22:01-22:10) an out-of-reach security camera
        // and turret kept InCombat() true and the watchdog never fired.
        // A level-script target (a fight's spawn place, a door script) gets 150 s before the quest is cheated (00:51: the
        // preacher fight was skipped 77 s after arriving at his spawn marker); the teleport stays at 60 s.
        const float limit = (pgStage == 1 || dGoal <= 160.f) && goal.name.find(" script -> ") != std::string::npos ? 150.f : 60.f;
        // A fight the step waits on (pass 2, 2026-12-25: Abyss DefeatGuards ends when the foyer's Big Sisters die, and the
        // quest was cheated 85 s in while they were still being fought): an enemy fought in the last 20 s holds the quest
        // cheat for up to 4 min more; the teleport keeps its time.
        const bool fightOn = g_now - g_lastFightAt < 20.f || EnemyNear(goal.loc, p.location, 3000.f);
        // Also when the bot already stands at the goal (stage 0 goes straight to the quest cheat then: Gulag DealWithBros2
        // was cheated 63 s in at Marker50 while the Big Daddy's reinforcements were being fought, 07:17).
        const bool hold = (InCombat() && g_now - pgSince <= limit + 60.f) || (g_now - g_castAt < 5.f && g_now - pgSince <= limit + 120.f) ||
                          ((pgStage >= 1 || dGoal <= 160.f) && fightOn && g_now - pgSince <= limit + 240.f);
        if (!sisterBusy && g_now - pgSince > limit && !hold) {
            pgSince = g_now;
            const bool sisterGoal = goal.name.compare(0, 7, "sister ") == 0;  // teleports only, never the quest cheat
            const bool onCorpse = goal.name.compare(0, 13, "sister gather") == 0;  // standing on it blocks her
            if (onCorpse) {
            } else if (pgStage == 0 && dGoal > 4000.f && g_path.size() <= 1 && goal.actor &&
                       goal.name.find(" script -> ") != std::string::npos) {
                // A script target the nav graph does not reach (WelcomeBack 16:20-16:23, new campaign: GoTicketWindow's
                // completing switch 12500 uu up at the station; the bot stood 3 min at the dead end of the partial
                // route, every 25 s "no route: no teleport, re-plan", until a manual goto): the next target, the
                // GPS arrow or explore instead. The quest cheat keeps its own clock.
                g_questTried.insert(goal.actor);
                Log("ap: no progress on %s for 60 s (%.0f uu away) and no route: given up as unreachable from here, next target",
                    goal.name.c_str(), dGoal);
            } else if (pgStage == 0 && dGoal > 4000.f && g_path.size() <= 1) {
                Log("ap: no progress on %s for 60 s (%.0f uu away) and no route: no teleport (it would skip the level)",
                    goal.name.c_str(), dGoal);
                pgStage = 1;
            } else if (pgStage == 0 && dGoal > 4000.f && g_wp < g_path.size()) {
                // A far goal: 1500 uu along the route, not onto it (RedLight pass 2, 12:39: a teleport 11641 uu onto
                // the pump control skipped the church, the code and the Spaniard, and used the pump out of order).
                size_t i = g_wp;
                float run = Dist(p.location, g_path[i]);
                while (i + 1 < g_path.size() && run < 1500.f) run += Dist(g_path[i], g_path[i + 1]), ++i;
                FVector to = g_path[i];
                to.Z += 50.f;
                const bool ok = MoveActorTo(p.pawn, to, false) || MoveActorTo(p.pawn, to, true);
                Log("ap: no progress on %s for 60 s (%.0f uu away): CHEAT teleported %.0f uu along the route to %s -> %d",
                    goal.name.c_str(), dGoal, run, V3(to).c_str(), ok);
                g_wp = i;
            } else if ((pgStage == 0 || sisterGoal) && dGoal > 160.f) {
                const bool ok = MoveActorTo(p.pawn, FVector{goal.loc.X, goal.loc.Y, goal.loc.Z + 60.f}, true);
                Log("ap: no progress on %s for 60 s (%.0f uu away): CHEAT teleport onto it -> %d", goal.name.c_str(), dGoal, ok);
                pgStage = 1;
            } else if (goal.name.find("Vent") == std::string::npos && !sisterGoal && IsHost()) {  // never a guest's gate test
                void* qm = GetObjectProp(p.pawn, "QuestManager");
                void* q = qm ? GetObjectProp(qm, "ActiveQuest") : nullptr;
                FNameValue nv;
                bool vent = false;
                for (void* v : FindObjectsOfClass("PlacedGathererVent", "", 16))
                    if (ActorLive(v) && Dist(ActorLocation(v), goal.loc) < 400.f) vent = true;
                // The script the target would have triggered first: CompleteQuest alone skipped what it does besides
                // (Prelude-2 PRE2_UseElectro 15:14: LightsOnScript opens the way and starts PRE2_FindTenenbaum; the bot
                // stood in the dark with no quest until the script was run by hand).
                // A GPS goal: the quest's own completing script (depth 0), e.g. WelcomeBack WEL_BigDoorLock ends in
                // Script26 'Script_BigDoor_AfterDinner', which also opens the big door (16:08: CompleteQuest alone).
                if (goal.name.find(" script -> ") == std::string::npos) g_goalScript = nullptr;  // not this goal's
                if (q && goal.name.find(" script -> ") == std::string::npos && !vent) {
                    FNameValue pn{};
                    const std::string parent = ReadProp(q, "ParentName", pn) ? NameEntryText(pn) : "";
                    for (const QuestTarget& t : ResolveQuestTargets(ObjectName(q), parent))
                        if (t.depth == 0 && t.script && t.why.find("complete(") != std::string::npos) { g_goalScript = t.script; break; }
                }
                if (q && g_goalScript && ObjectInGObjects(g_goalScript)) {
                    const int ran = RunScriptActions(g_goalScript);
                    Log("ap: still no progress on %s: CHEAT ran its script %s '%s' (%d actions)", goal.name.c_str(),
                        ObjectName(g_goalScript).c_str(), ScriptLabel(g_goalScript).c_str(), ran);
                    g_goalScript = nullptr;
                    if (GetBoolProp(q, "Completed") == 1 || GetBoolProp(q, "Active") != 1) q = nullptr;
                }
                if (q && !vent && LookupName(ObjectName(q).c_str(), nv)) {
                    uint8_t parms[12] = {};
                    memcpy(parms, &nv, sizeof(nv));
                    parms[8] = 1;
                    Log("ap: still no progress on %s: CHEAT CompleteQuest(%s) -> %d", goal.name.c_str(), ObjectName(q).c_str(),
                        CallFunction(qm, L"CompleteQuest", parms, sizeof(parms)));
                    PurchaseFollowUp(p, qm, ObjectName(q));
                }
                pgStage = 2;
            }
        }
    }
    // An ADAM corpse: get near, send the adopted Little Sister to it (ShockPlayer.DeployGatherer; Use on the body only
    // searched it, 12:16-12:20), then guard her there until she is done (fights are picked up before this).
    if (goal.actor && IsBooty(goal.actor) && dGoal < 900.f) {
        // Once per corpse: a gather cut short by a splicer wave never finished when she was sent again every 8-30 s
        // (02:26, 02:34; AdoptionGathers counted, no ADAM, bDoneDeployedGathering 0).
        void* sis = GetObjectProp(p.pawn, "AdoptedGatherer");
        const bool sent = sis && GetObjectProp(sis, "AdoptionDeployedBooty") == goal.actor && GetBoolProp(sis, "bIsBeingCarried") != 1;
        const bool gathering = SisterGatheringAt(p) == goal.actor;
        const float d2 = Dist2D(goal.loc, p.location);
        // She only takes the corpse with the player close (ShockPlayer.GathererProximityRadius 200): the finished gathers
        // at 02:52, 03:03 and 03:06 all began once the host had walked within 46-100 uu; from 230-260 uu she never did.
        // Not right on it either (that is where she stands to gather).
        if (d2 < 50.f) {
            const FVector away{goal.loc.X + (p.location.X - goal.loc.X) / (d2 + 1.f) * 110.f,
                               goal.loc.Y + (p.location.Y - goal.loc.Y) / (d2 + 1.f) * 110.f, p.location.Z};
            Steer(p, d2 < 5.f ? FVector{goal.loc.X + 110.f, goal.loc.Y, p.location.Z} : away, false);
            return;
        }
        if (d2 > (gathering ? 400.f : 150.f)) {
            Steer(p, goal.loc, true);
            Unstuck(p);
            return;
        }
        g_wantAccel = false;
        Face(p, goal.loc, false);
        static float at = -1e9f;
        // The first DeployGatherer only sets her down; every finished gather so far (02:52, 03:03, 03:06) came from a second
        // one about a minute later. So: again after 30 s while she has not taken the corpse (CurrentResource None),
        // at most 3 times per corpse; never while she gathers (that cut gathers short at 02:26 and 02:34).
        static std::map<void*, int> sends;
        static unsigned sendsGen = 0;
        ForgetOnLoad(sends, sendsGen);
        const bool idle = sent && GetBoolProp(sis, "bIsGathering") != 1 && !GetObjectProp(sis, "CurrentResource");
        if (!sent && SisterGatheringAt(p) != goal.actor && g_now - at > 8.f) at = g_now, ++sends[goal.actor], DeployOn(p, goal.actor);
        else if (idle && g_now - at > 30.f && sends[goal.actor] < 3) {
            at = g_now;
            Log("ap: the Little Sister has not taken %s: DeployGatherer again (%d)", ObjectPath(goal.actor).c_str(), ++sends[goal.actor]);
            DeployOn(p, goal.actor);
        }
        if (gathering && g_now - g_statusAt > 30.f) g_statusAt = g_now, Log("ap: guarding the Little Sister at %s", ObjectPath(goal.actor).c_str());
        return;
    }
    // At the objective area: a usable thing there (key, switch, door) is walked right up to and used.
    // The goal itself is a view trigger (Gulag BoilerStart2: BSBoilVT, InPlayerViewTrigger8): it is looked at, not used
    // (06:46-06:48 the bot "used" it 10+ times and the step was cheated). Walked to within its MinimumDistance first.
    if (goal.actor && IsA(goal.actor, "InPlayerViewTrigger")) {
        const float minD = FloatProp(goal.actor, "MinimumDistance", 0.f);
        if (minD <= 0.f || dGoal < minD * 0.8f) {
            static void* said = nullptr;
            if (said != goal.actor) said = goal.actor, Log("ap: looking at the goal view trigger %s (enabled %d, %.0f uu)",
                                                           ObjectPath(goal.actor).c_str(), GetBoolProp(goal.actor, "enabled"), dGoal);
            Face(p, ActorLocation(goal.actor), true);
            // A background test copy's look does not fire the trigger (its native check needs the rendered view; 12-30
            // Prelude-2 LightsOnVT: the guest bot faced it 8 min). After 6 s facing it, the look is given as the
            // `!ap viewtrigger` test does (logged CHEAT), every 10 s. On a guest the forwarded look is what is tested.
            static void* faced = nullptr;
            static float facedSince = 0.f, gaveAt = -1e9f;
            if (faced != goal.actor) faced = goal.actor, facedSince = g_now;
            if (g_now - facedSince > 6.f && g_now - gaveAt > 10.f && GetBoolProp(goal.actor, "enabled") != 0) {
                gaveAt = g_now;
                uint8_t parms[16] = {};
                memcpy(parms, &p.pawn, 4);
                const int size = FunctionParmsSize(goal.actor, L"TriggerMessage");
                const bool ok = size >= 0 && size <= 16 && CallFunction(goal.actor, L"TriggerMessage", parms, static_cast<size_t>(size));
                Log("ap: CHEAT view trigger %s looked at by the bot (faced %.0f s) -> %d", ObjectPath(goal.actor).c_str(),
                    g_now - facedSince, ok);
            }
            return;
        }
    }
    if (dGoal < 450.f && LookAtViewTriggerNear(p, goal.loc, 1200.f, "at the objective")) return;
    if (dGoal < 450.f) {
        static float lastLook = -1e9f;
        static void* u = nullptr;
        // Given up (3 failed hops, or used 6 times with no change): left to the cheats below (22:01-22:06 the
        // Ghetto clinic keypad was hopped to every 4 s for 5 minutes and the at-goal cheats never ran).
        static std::map<void*, int> tries;
        static unsigned triesGen = 0;
        ForgetOnLoad(tries, triesGen);
        if (g_now - lastLook > 1.f) lastLook = g_now, u = NearestUsable(goal.loc, 350.f);
        if (u && tries[u] >= 6) {
            if (tries[u] == 6) {
                ++tries[u];
                Log("ap: giving up on %s at the objective", ObjectPath(u).c_str());
                // The goal actor itself, not reached by Use() (Abyss's AdamPlant0 below a rail, 03:12): the use itself,
                // what the F key ends in.
                if (u == goal.actor && !IsA(u, "ShockDoor") && !IsA(u, "Pawn") && !IsA(u, "Volume") && !IsA(u, "Trigger") &&
                    FunctionParmsSize(p.controller, L"DispatchOnUsedEvents") == 4) {
                    void* t = u;
                    Log("ap: %s: DispatchOnUsedEvents -> %d", ObjectPath(u).c_str(), CallFunction(p.controller, L"DispatchOnUsedEvents", &t, 4));
                }
                if (ClassName(u).find("Keypad") != std::string::npos && !g_goalIsLater) {
                    if (KeypadCodeKnown(p))
                        EnterKeypadCode(u, "giving up on the screen");
                    else
                        Log("ap: keypad %s: the code is not found yet (step %s): left shut", ObjectPath(u).c_str(), ActiveQuestName(p).c_str());
                }
            }
            u = nullptr;
        }
        if (u && ActorLive(u)) {
            const FVector ul = ActorLocation(u);
            const float du = Dist2D(ul, p.location);
            static void* nearU = nullptr;
            static float since = 0.f;
            if (nearU != u) nearU = u, since = g_now;
            if (du > 80.f) {
                Steer(p, ul, true);
                if (g_now - since > 4.f) {  // not getting there: hop next to it
                    const FVector to{ul.X + (p.location.X - ul.X) / du * 60.f, ul.Y + (p.location.Y - ul.Y) / du * 60.f, ul.Z + 40.f};
                    Log("ap: not reaching %s at the objective: hop next to it -> %d", ObjectPath(u).c_str(), MoveActorTo(p.pawn, to, false));
                    since = g_now;
                    tries[u] += 2;
                }
                return;
            }
            g_wantAccel = false;
            static float usedAt = -1e9f;
            if (g_now - usedAt > 6.f) usedAt = g_now, ++tries[u];
            TryUseNear(p, ul, 50.f, "objective");
            return;
        }
    }
    // ShockPlayer.AdoptGatherer() is not used: it put her on the back without finishing the quest (13:01) and crashed the
    // copy when called during a fight (13:38). Picking up is look-and-Use from right next to her.
    // A Little Sister is picked up from right next to her (13:35: 136 uu away, no prompt).
    if (goal.actor && IsA(goal.actor, "Gatherer") && dGoal < 400.f && Dist2D(goal.loc, p.location) > 80.f) {
        Steer(p, goal.loc, true);
        Unstuck(p);
        return;
    }
    if (dGoal < 160.f) {
        g_wantAccel = false;
        // At the objective for 40 s with nothing happening (Education Marker4: a GPS waypoint whose next step
        // is a trigger nearby): fire the nearest one-shot TriggerVolume around it that has not fired, every 15 s.
        static std::string atGoal;
        static float atSince = 0.f, firedAt = -1e9f;
        static std::set<void*> forced;
        static unsigned forcedGen = 0;
        ForgetOnLoad(forced, forcedGen);
        if (atGoal != goal.name) atGoal = goal.name, atSince = g_now;
        const bool sisterGoal = goal.name.compare(0, 7, "sister ") == 0;  // the sisters take their time; never cheated
        if (!sisterGoal && g_now - atSince > 40.f && g_now - firedAt > 15.f) {
            firedAt = g_now;
            void* best = nullptr;
            float bd = 1500.f;
            for (void* a : FindObjectsOfClass("TriggerVolume", "", 2000)) {
                if (!ActorLive(a) || forced.count(a) || GetBoolProp(a, "Disabled") == 1) continue;
                if (GetBoolProp(a, "TriggerOnlyOnce") == 1 && GetBoolProp(a, "AlreadyTriggeredEntered") == 1) continue;
                const float d = Dist(ActorLocation(a), goal.loc);
                if (d < bd) bd = d, best = a;
            }
            if (best) {
                forced.insert(best);
                void* pawn = p.pawn;
                uint8_t parms[16] = {};
                memcpy(parms, &pawn, 4);
                const int size = FunctionParmsSize(best, L"PawnEnteredVolume");
                const bool ok = size >= 4 && size <= 16 && CallFunction(best, L"PawnEnteredVolume", parms, static_cast<size_t>(size));
                Log("ap: at %s for %.0f s with no change: fired %s (%.0f uu away) -> %d", goal.name.c_str(), g_now - atSince,
                    ObjectPath(best).c_str(), bd, ok);
            }
        }
        // Still there after 90 s (a purchase quest: Gatherer's Garden menus cannot be driven): the host's
        // active quest is completed (test cheat; the guest gets it through the quest sync).
        // A Little Sister vent at the objective (harvest/rescue): use the vent itself, never the cheat
        // (19:37: the cheat completed EDU_HarvestOrSave with her still on the back).
        void* vent = nullptr;
        for (void* v : FindObjectsOfClass("PlacedGathererVent", "", 16))
            if (ActorLive(v) && Dist(ActorLocation(v), goal.loc) < 400.f) vent = v;
        static float ventUseAt = -1e9f;
        if (vent && g_now - ventUseAt > 6.f) {
            ventUseAt = g_now;
            Face(p, ActorLocation(vent), true);
            const bool ok = CallFunction(p.controller, L"Use");
            ExecConsole(L"UseStopped");
            Log("ap: use the Little Sister vent %s -> %d", ObjectPath(vent).c_str(), ok);
        }
        static float cheatAt = -1e9f;
        // A fight goal (the step ends when it dies: Abyss's foyer Big Daddy, cheated at 90 s in pass 2) or a fight going
        // on: up to 5 min.
        const bool fightGoal = (goal.actor && IsLiveEnemy(goal.actor)) || g_now - g_lastFightAt < 20.f || EnemyNear(goal.loc, p.location, 3000.f) ||
                               g_now - g_castAt < 5.f;  // a story cast going on (Education's door ice)
        if (!vent && !sisterGoal && IsHost() && g_now - atSince > (fightGoal ? 300.f : 90.f) && g_now - cheatAt > 30.f) {
            cheatAt = g_now;
            void* qm = GetObjectProp(p.pawn, "QuestManager");
            void* q = qm ? GetObjectProp(qm, "ActiveQuest") : nullptr;
            FNameValue nv;
            if (q && RunUnstickScript(q, "stuck at the goal")) q = nullptr;
            if (q && RunQuestCompletingScript(q, "stuck at the goal")) q = nullptr;
            if (q && LookupName(ObjectName(q).c_str(), nv)) {
                uint8_t parms[12] = {};
                memcpy(parms, &nv, sizeof(nv));
                parms[8] = 1;
                const std::string qn = ObjectName(q);
                Log("ap: stuck at %s for %.0f s: CHEAT CompleteQuest(%s) -> %d", goal.name.c_str(), g_now - atSince,
                    qn.c_str(), CallFunction(qm, L"CompleteQuest", parms, sizeof(parms)));
                PurchaseFollowUp(p, qm, qn);
            }
        }
        TryUseNear(p, goal.loc, 300.f, "objective");
        // A GPS Marker is a place, not a thing to use (BS2's Marker is not a NavigationPoint: Eden 06:28)
        // Nor a volume / trigger (walked into, not used: Abyss TriggerVolume95 'TV_EnteredBackdoorAirlock' was used and
        // the engine failed to find OnUsed on it, a fatal error caught at 03:06:36).
        if (goal.actor && !IsA(goal.actor, "NavigationPoint") && !IsA(goal.actor, "Marker") && !IsA(goal.actor, "Volume") &&
            !IsA(goal.actor, "Trigger")) {
            static float usedGoal = 0.f;
            if (g_now - usedGoal > 6.f && !g_useTarget) {
                // Look at it first, then Use (UseStep): Face + Use in one frame left a picked-up-after-gathering Little
                // Sister unused for minutes while the view pointed elsewhere (12:45).
                usedGoal = g_now;
                g_useTarget = goal.actor;
                // A quest target that is this copy's own hidden twin of a host enemy (Gulag GUL_GetKey2: the hidden
                // Sinclair1; the body to search is the replica of the host's Sinclair0): the nearest replica of its class.
                if (RepIsHiddenLocal(goal.actor)) {
                    void* best = nullptr;
                    float bd = 2000.f;
                    const std::string gc = ClassName(goal.actor);
                    for (void* o : FindObjectsOfClass(gc.c_str(), "", 64))
                        if (RepIsReplica(o) && ClassName(o) == gc && Dist(ActorLocation(o), goal.loc) < bd)
                            best = o, bd = Dist(ActorLocation(o), goal.loc);
                    if (best) {
                        static void* said = nullptr;
                        if (said != goal.actor) said = goal.actor, Log("ap: objective %s is my hidden twin of a host enemy: using its replica %s",
                                                                   ObjectPath(goal.actor).c_str(), ObjectPath(best).c_str());
                        g_useTarget = best;
                    }
                }
                g_useSince = g_now;
                g_useWhy = "objective";
            }
        }
        return;
    }
    if (g_now - g_planAt > 8.f || Dist(goal.loc, g_planGoal) > 200.f || g_wp >= g_path.size()) {
        g_planAt = g_now;
        g_planGoal = goal.loc;
        g_path.clear();
        g_lastIds.clear();
        for (void* n : ObjArray(p.pawn, "GPSPathList"))
            if (ActorLive(n)) g_path.push_back(ActorLocation(n));
        // The GPS path leads to the GPS destination, which need not be this goal (WelcomeBack 17:10: the path to the
        // pneumo tube, then a 2700 uu jump to BigDoorLock's script place, which the 25 s cheat took): only when it ends
        // near the goal.
        if (!g_path.empty() && Dist(g_path.back(), goal.loc) > 800.f) g_path.clear();
        if (!g_path.empty()) {
            g_path.push_back(goal.loc);
            static int said = 0;
            if (said++ < 20) Log("ap: route from the game's GPS path: %u points", static_cast<unsigned>(g_path.size()));
        } else if (!AStar(p.location, goal.loc, g_path)) {
            g_path = {goal.loc};
        }
        g_wp = 0;
        // Skip waypoints behind us (the nearest one first).
        for (size_t i = 1; i < g_path.size(); ++i)
            if (Dist(g_path[i], p.location) < Dist(g_path[g_wp], p.location)) g_wp = i;
    }
    while (g_wp < g_path.size() && Dist2D(g_path[g_wp], p.location) < 90.f && fabsf(g_path[g_wp].Z - p.location.Z) < 120.f) ++g_wp;
    if (g_wp >= g_path.size()) return;
    // No progress toward the goal for 25 s (the 2.5 s jump tier kept firing while the pawn shuffled 80+ uu back and forth,
    // 11:14-11:15, so the later tiers never came): teleport onto the route two waypoints on.
    {
        static float bestD = 1e30f, bestAt = 0.f;
        static std::string forGoal;
        if (forGoal != goal.name) forGoal = goal.name, bestD = 1e30f, bestAt = g_now;
        static float fightHold = 0.f, lastCheck = -1e9f;
        // Only time spent trying counts (WelcomeBack 15:47: 25 s elapsed during the held start, then a teleport).
        if (g_now - lastCheck > 1.f) bestAt = g_now;
        lastCheck = g_now;
        if (dGoal < bestD - 150.f) bestD = dGoal, bestAt = g_now, fightHold = 0.f;
        // Fighting is not being stuck, for 60 s: RedLight pass 2 (12:57-13:01) shot the fled Spaniard (hp 1, upstairs,
        // 1190 uu) from below for 4 min and this never fired.
        if (g_now - g_lastFightAt < 3.f) {
            if (fightHold == 0.f) fightHold = g_now;
            if (g_now - fightHold < 60.f) bestAt = g_now;
        }
        if (g_now - bestAt > 25.f) {
            bestAt = g_now;
            bestD = dGoal;
            const size_t i = (std::min)(g_wp + 1, g_path.size() - 1);
            FVector to = g_path[i];
            to.Z += 50.f;
            // Never across the layers of a stacked level for an explore goal: it is given up instead (the game moves the
            // player between Eden's layers itself; a cheat across them skipped or repeated story parts).
            if (goal.name.compare(0, 8, "explore ") == 0 && fabsf(to.Z - p.location.Z) > kOtherLayerZ) {
                Log("ap: no progress toward %s for 25 s, the route goes %.0f uu %s: given up, no teleport", goal.name.c_str(),
                    fabsf(to.Z - p.location.Z), to.Z > p.location.Z ? "up" : "down");
                if (g_exploreTo) g_visited.insert(g_exploreTo), g_exploreTo = nullptr;
                return;
            }
            // No route (the path is the goal itself): never a far jump onto it (WelcomeBack 15:47: 23000 uu from the start
            // airlock onto the ticket-window switch, the whole level skipped). Re-plan and walk on.
            if (g_path.size() <= 1 && Dist(to, p.location) > 2500.f) {
                static float saidAt = -1e9f;
                if (g_now - saidAt > 60.f) saidAt = g_now, Log("ap: no progress toward %s for 25 s and no route (%.0f uu): no teleport, re-plan",
                                                              goal.name.c_str(), Dist(to, p.location));
                g_planAt = -1e9f;
                return;
            }
            // Never a far jump onto the goal itself, the route's last point (17:10: 2700 uu onto a script place behind
            // the shut big door, the pneumo tube and the gear jam skipped): re-plan and walk on.
            if (i + 1 == g_path.size() && Dist(to, p.location) > 1500.f) {
                Log("ap: no progress toward %s for 25 s; the next point is the goal %.0f uu away: no teleport, re-plan", goal.name.c_str(),
                    Dist(to, p.location));
                g_planAt = -1e9f;
                return;
            }
            const bool ok = MoveActorTo(p.pawn, to, false) || MoveActorTo(p.pawn, to, true);
            Log("ap: no progress toward %s for 25 s at %s: CHEAT teleported along the route to %s (%d)", goal.name.c_str(), V3(p.location).c_str(),
                V3(to).c_str(), ok);
            g_wp = i + 1;
            g_stuckFrom = to;
            g_stuckAt = g_now;
            g_stuckTier = 0;
            return;
        }
    }
    Steer(p, g_path[g_wp], !InCombat());
    Unstuck(p);
    // Doors in the way: use whatever usable thing is right ahead.
    static float useAt = 0.f;
    if (g_now - useAt > 1.f) {
        useAt = g_now;
        const float yaw = p.rotation.Yaw * kU2R;
        TryUseNear(p, FVector{p.location.X + cosf(yaw) * 120.f, p.location.Y + sinf(yaw) * 120.f, p.location.Z}, 200.f, "in the way");
    }
}

// Line of sight from the local pawn's eyes to a point (Actor.FastTrace(TraceEnd, TraceStart)); -1 unknown.
int HasLineOfSight(const LocalPlayer& p, const FVector& to) {
    static int size = -2, offEnd = -1, offStart = -1, offRet = -1;
    if (size == -2) {
        size = FunctionParmsSize(p.pawn, L"FastTrace");
        offEnd = FunctionParamOffset(p.pawn, L"FastTrace", "TraceEnd");
        offStart = FunctionParamOffset(p.pawn, L"FastTrace", "TraceStart");
        offRet = FunctionParamOffset(p.pawn, L"FastTrace", "ReturnValue");
        Log("ap: FastTrace parms %d (end %d start %d ret %d)", size, offEnd, offStart, offRet);
    }
    if (size <= 0 || size > 64 || offEnd < 0 || offStart < 0 || offRet < 0) return -1;
    uint8_t parms[64] = {};
    const FVector from{p.location.X, p.location.Y, p.location.Z + 50.f};
    const FVector end{to.X, to.Y, to.Z + 50.f};
    memcpy(parms + offEnd, &end, sizeof(end));
    memcpy(parms + offStart, &from, sizeof(from));
    if (!CallFunction(p.pawn, L"FastTrace", parms, static_cast<size_t>(size))) return -1;
    const int fast = (*reinterpret_cast<uint32_t*>(parms + offRet) & 1) ? 1 : 0;
    if (fast) return 1;
    // FastTrace never once said "clear" on BS2 (12-26 00:05: 0 of every trace in all logs, even across an open floor), so a
    // "blocked" is checked again with Actor.Trace (world geometry only): no hit actor = clear.
    static int tSize = -2, tEnd = -1, tStart = -1, tActors = -1, tRet = -1;
    if (tSize == -2) {
        tSize = FunctionParmsSize(p.pawn, L"Trace");
        tEnd = FunctionParamOffset(p.pawn, L"Trace", "TraceEnd");
        tStart = FunctionParamOffset(p.pawn, L"Trace", "TraceStart");
        tActors = FunctionParamOffset(p.pawn, L"Trace", "bTraceActors");
        tRet = FunctionParamOffset(p.pawn, L"Trace", "ReturnValue");
        Log("ap: Trace parms %d (end %d start %d actors %d ret %d)", tSize, tEnd, tStart, tActors, tRet);
    }
    if (tSize <= 0 || tSize > 128 || tEnd < 0 || tStart < 0 || tRet < 0) return 0;
    uint8_t tp[128] = {};
    memcpy(tp + tEnd, &end, sizeof(end));
    memcpy(tp + tStart, &from, sizeof(from));
    if (!CallFunction(p.pawn, L"Trace", tp, static_cast<size_t>(tSize))) return 0;
    void* hit = *reinterpret_cast<void**>(tp + tRet);
    static int logged = 0;
    if (logged < 6) ++logged, Log("ap: los: FastTrace 0, Trace hit %s", hit ? ObjectPath(hit).c_str() : "nothing");
    return hit ? 0 : 1;
}
}  // namespace
void* MakeKeypadMessage(void* proto, void* context, const std::string& code, const std::string& label) {
    return KeypadMsgMake(proto, context, code, label);
}
std::string KeypadMessageCode(const void* msg) { return KeypadMsgCode(msg); }
std::vector<std::string> ScriptTriggeredBy(void* sc) { return sc ? NameArray(sc, "TriggeredBy") : std::vector<std::string>{}; }
std::string KeypadScriptCode(void* sc) {  // the code a keypad script tests for (its BooleanStatement's digits)
    if (!sc) return "";
    const std::string sub = ObjectPath(sc) + ".";
    for (void* b : FindObjectsOfClass("BooleanStatement", "", 20000))
        if (ObjectPath(b).compare(0, sub.size(), sub) == 0) {
            const std::string c = FirstStrProp(b);
            if (!c.empty()) return c;
        }
    return "";
}

// The guest is put right next to the host (beside and a little behind it), looking where the host looks,
// so it sees what the host sees (scripted scenes, cinematics). False if the host is not on this map.
bool g_guestSisterTurn = false;  // this guest bot is on its own Little Sister turn (GuestSisterTurn)
bool StressNoTeleport() { return g_stress; }
static bool g_snapExact = false;  // onto the host's own spot (a ride: beside it is off the elevator car)
bool SnapNextToHost(const char* why) {
    const bool exact = g_snapExact;
    g_snapExact = false;
    if (g_stress) {
        static DWORD said = 0;
        if (GetTickCount() - said > 30000) said = GetTickCount(), Log("ap: no snap to the host (%s): stress test, snaps off", why ? why : "");
        return false;
    }
    LocalPlayer p = ReadLocalPlayer();
    // Not pulled away from its own Little Sister by the host's trigger walk-ins (15:11:43: snapped 5000 uu off her).
    if (g_guestSisterTurn && why && strstr(why, "Trigger")) {
        static DWORD said = 0;
        if (GetTickCount() - said > 10000) said = GetTickCount(), Log("ap: no snap to the host (%s): on my Little Sister turn", why);
        return false;
    }
    // Never a dead pawn (00:57-01:01: the guest's corpse was snapped after the host for 4 min, waiting on the death box).
    if (!p.pawn || IsHost() || p.health <= 0.f) return false;
    const std::string map = CurrentMapName();
    for (const PlayerState& r : RemotePlayers()) {
        if (r.id != 0 || r.map != map) continue;
        const float yaw = r.rotation.Yaw * kU2R;
        // 110 uu back and 90 uu to the side: the host's own body does not block the view.
        FVector to{r.location.X - cosf(yaw) * 110.f - sinf(yaw) * 90.f, r.location.Y - sinf(yaw) * 110.f + cosf(yaw) * 90.f,
                   r.location.Z + 20.f};
        if (exact) to = FVector{r.location.X - cosf(yaw) * 30.f, r.location.Y - sinf(yaw) * 30.f, r.location.Z + 40.f};
        bool ok = MoveActorTo(p.pawn, to, false);
        if (!ok) ok = MoveActorTo(p.pawn, FVector{r.location.X, r.location.Y, r.location.Z + 90.f}, true);
        SetActorRotation(p.controller, FRotator{r.rotation.Pitch, r.rotation.Yaw, 0});
        SetActorRotation(p.pawn, FRotator{0, r.rotation.Yaw, 0});
        Log("ap: guest snapped next to the host (%s) -> %d", why, ok);
        return ok;
    }
    return false;
}
namespace {

// 2026-12-25 (pass 2, like BS1 63a0728): the leash snaps were the biggest cheat source. The follower now walks the
// host's trail (its positions every 120 uu) instead of a straight line, walks 1.2x as fast when more than 350 uu
// behind (CHEAT, logged rate-limited) until within 250 uu, and is only snapped when the gap does not close by 100 uu
// for 3 s, is over 2000 uu, or is a fall (over 400 uu of height and 600 uu away).
std::deque<FVector> g_trail;
std::string g_trailMap;
void* g_catchPawn = nullptr;
float g_catchBaseGs = 0.f;
void SetCatchup(const LocalPlayer& p, bool on, float d) {
    const bool isOn = g_catchPawn != nullptr;
    if (on == isOn && (!on || g_catchPawn == p.pawn)) return;
    if (isOn) {  // off (or another pawn now): the walking speed back as it was
        if (g_catchPawn == p.pawn && g_catchBaseGs > 0.f) WriteProp(p.pawn, "GroundSpeed", g_catchBaseGs);
        g_catchPawn = nullptr;
    }
    if (!on || !p.pawn) return;
    float gs = 0.f;
    // BS2's GroundSpeed is a scale (0.4 on the Abyss guest, with GroundWalkingSpeed 180 / GroundOriginSpeed 400), not uu/s:
    // any positive value is scaled (the >50 check kept catch-up from ever running in pass 2).
    if (!ReadProp(p.pawn, "GroundSpeed", gs) || !(gs > 0.05f && gs < 3000.f)) return;
    g_catchBaseGs = gs;
    g_catchPawn = p.pawn;
    WriteProp(p.pawn, "GroundSpeed", gs * 1.2f);
    static int n = 0, quiet = 0;
    static float logAt = -1e9f;
    ++n;
    if (g_now - logAt > 30.f) {
        logAt = g_now;
        Log("ap: CHEAT follow catch-up #%d: %.0f uu behind the host: walking 1.2x until within 250 uu (+%d not logged)", n, d, quiet);
        quiet = 0;
    } else {
        ++quiet;
    }
}
void FollowTick(const LocalPlayer& p) {
    const std::string map = CurrentMapName();
    for (const PlayerState& r : RemotePlayers()) {
        if (r.id != 0) continue;
        if (r.map != map) {
            g_wantAccel = false;
            SetCatchup(p, false, 0.f);
            return;
        }
        if (g_trailMap != map) g_trail.clear(), g_trailMap = map;
        if (!g_trail.empty() && Dist(g_trail.back(), r.location) > 1500.f) g_trail.clear();  // the host was moved
        if (g_trail.empty() || Dist(g_trail.back(), r.location) > 120.f) {
            g_trail.push_back(r.location);
            if (g_trail.size() > 80) g_trail.pop_front();
        }
        const float d = Dist(r.location, p.location);
        static float losLostAt = -1.f, losCheckAt = -1e9f;
        static int los = 1;
        if (g_now - losCheckAt > 0.5f) {
            losCheckAt = g_now;
            los = d < 2500.f ? HasLineOfSight(p, r.location) : 0;
            if (los == 0) {
                if (losLostAt < 0.f) losLostAt = g_now;
            } else {
                losLostAt = -1.f;
            }
        }
        const bool noSight = d > 500.f && losLostAt >= 0.f && g_now - losLostAt > 4.f;  // 350 -> 500 uu (pass 2: snaps at 360 uu round a corner)
        const bool tooFar = d > 600.f || noSight;
        static float farSince = -1.f, farD = 0.f;
        // Walking the trail at speed on about the same floor (BS1 400360a): the trail works, no teleport. Within 1500 uu
        // here: 28 of 38 "out of sight" snaps on Abyss pass 2 were at 1000-1500 uu with the guest on the trail.
        const float ownSpeed = sqrtf(p.velocity.X * p.velocity.X + p.velocity.Y * p.velocity.Y);
        const bool walkingTrail = ownSpeed > 120.f && d < 1500.f && fabsf(r.location.Z - p.location.Z) < 400.f;
        if (!tooFar || walkingTrail) {
            farSince = -1.f;
        } else if (farSince < 0.f || d < farD - 100.f) {
            farSince = g_now;  // closing in along the trail: the clock starts again
            farD = d;
        }
        const bool fall = d > 600.f && fabsf(r.location.Z - p.location.Z) > 400.f;
        // Stuck (not moved 80 uu for 6 s) 300+ uu away: first a path-node route to the host for 10 s (the straight /
        // trail steer runs into a rail or a doorframe: 5 of 16 Abyss snaps at 02:18 were "300-370 uu, stuck"), then the
        // snap.
        static std::vector<FVector> fpath;
        static size_t fwp = 0;
        static float fpathAt = -1e9f;
        const bool stuckNow = d > 300.f && g_now - g_stuckAt > 6.f && Dist2D(p.location, g_stuckFrom) < 80.f;
        if (stuckNow && g_now - fpathAt > 16.f) {
            fpathAt = g_now;
            fpath.clear();
            fwp = 0;
            if (!AStar(p.location, r.location, fpath)) fpath.clear();
            Log("ap: follow stuck %.0f uu from the host: path-node route (%u points)", d, static_cast<unsigned>(fpath.size()));
        }
        const bool routing = g_now - fpathAt < 10.f && fwp < fpath.size();
        const bool stuck = stuckNow && g_now - fpathAt > 10.f && g_now - g_stuckAt > 14.f;
        // In a fight (fired in the last 6 s) the guest stands and shoots, and pillars cut the sight line: 12 of 16 snaps
        // in Abyss's foyer ambush (pass 2, 02:00) were 300-700 uu "out of sight" / "stuck" mid-fight. Then only past
        // 1200 uu.
        const bool fighting = g_now - g_lastFightAt < 6.f;
        const bool farLong = tooFar && farSince >= 0.f && g_now - farSince > 3.f;  // -1 = reset, not "far for ages"
        // The host on the other layer of a stacked level (|dz| > 6000: Eden's Little Sister part, view copy and real
        // level). The game flips the player there and back, often every 1-2 s (05:30: 6 snaps in 11 s, each one undone
        // by the next flip), and the guest's own copy of the shared trigger flips the guest too. Snapped only when the
        // gap has lasted 8 s.
        static float layerSince = -1.f;
        const bool otherLayer = fabsf(r.location.Z - p.location.Z) > 6000.f;
        if (!otherLayer) layerSince = -1.f;
        else if (layerSince < 0.f) layerSince = g_now;
        if (otherLayer && g_now - layerSince < 8.f) {
            SetCatchup(p, false, d);
            return;
        }
        if (d > 2000.f || fall || (fighting ? d > 1200.f && farLong : farLong || stuck)) {
            static float lastSnap = -1e9f;
            if (g_now - lastSnap > 1.5f) {
                lastSnap = g_now;
                static int snaps = 0;
                char why[128];
                snprintf(why, sizeof(why), "%.0f uu away%s%s%s, own speed %.0f, dz %.0f, leash #%d", d, noSight ? ", out of sight" : "",
                         fall ? ", a fall" : "", stuck ? ", stuck" : "", ownSpeed, r.location.Z - p.location.Z, ++snaps);
                // A fall (WelcomeBack's elevator, 17:18-17:19: 16 snaps in 24 s, each 110 uu behind the riding host, off
                // the guest's own copy of the car, and down the shaft again): onto the host's spot.
                g_snapExact = fall;
                SnapNextToHost(why);
                losLostAt = -1.f;
                farSince = -1.f;
            }
            g_stuckFrom = p.location;
            g_stuckAt = g_now;
            SetCatchup(p, false, d);
            return;
        }
        if (Dist2D(p.location, g_stuckFrom) > 80.f) g_stuckFrom = p.location, g_stuckAt = g_now;
        SetCatchup(p, (g_catchPawn ? d > 250.f : d > 350.f), d);
        if (routing && d > 200.f) {
            while (fwp < fpath.size() && Dist2D(fpath[fwp], p.location) < 90.f && fabsf(fpath[fwp].Z - p.location.Z) < 120.f) ++fwp;
            if (fwp < fpath.size()) {
                Steer(p, fpath[fwp], !InCombat());
                return;
            }
        }
        if (d > 200.f) {
            // In sight and near: straight at the host. Else the trail point after the one nearest to me.
            FVector to = r.location;
            if (los == 0 || d > 600.f) {
                int best = -1;
                float bd = 400.f;
                for (int i = 0; i < static_cast<int>(g_trail.size()); ++i) {
                    const float td = Dist(g_trail[i], p.location);
                    if (td < bd) bd = td, best = i;
                }
                if (best >= 0) {
                    int i = best;
                    while (i + 1 < static_cast<int>(g_trail.size()) && Dist2D(g_trail[i], p.location) < 100.f) ++i;
                    to = g_trail[i];
                }
            }
            Steer(p, to, !InCombat());
        } else {
            g_wantAccel = false;
        }
        return;
    }
    g_wantAccel = false;
}

// Stress test patrol: A* to the current patrol point, steer, doors in the way; at the point, turn round.
void PatrolTick(const LocalPlayer& p) {
    if (!g_patrolSet) {
        g_wantAccel = false;
        return;
    }
    const FVector goal = g_patrol[g_patrolIdx];
    if (Dist2D(goal, p.location) < 150.f && fabsf(goal.Z - p.location.Z) < 200.f) {
        Log("ap: patrol point %d %s reached", g_patrolIdx, V3(goal).c_str());
        g_patrolIdx ^= 1;
        g_stressStalls = 0;
        g_planAt = -1e9f;
        g_wantAccel = false;
        return;
    }
    if (g_now - g_planAt > 8.f || Dist(goal, g_planGoal) > 50.f || g_wp >= g_path.size()) {
        g_planAt = g_now;
        g_planGoal = goal;
        if (!AStar(p.location, goal, g_path)) g_path = {goal};
        g_wp = 0;
        for (size_t i = 1; i < g_path.size(); ++i)
            if (Dist(g_path[i], p.location) < Dist(g_path[g_wp], p.location)) g_wp = i;
    }
    while (g_wp < g_path.size() && Dist2D(g_path[g_wp], p.location) < 90.f && fabsf(g_path[g_wp].Z - p.location.Z) < 120.f) ++g_wp;
    if (g_wp >= g_path.size()) return;
    Steer(p, g_path[g_wp], !InCombat());
    Unstuck(p);
    static float useAt = 0.f;
    if (g_now - useAt > 1.f) {
        useAt = g_now;
        const float yaw = p.rotation.Yaw * kU2R;
        TryUseNear(p, FVector{p.location.X + cosf(yaw) * 120.f, p.location.Y + sinf(yaw) * 120.f, p.location.Z}, 200.f, "in the way");
    }
}

// Area k of n for the stress test: n nav nodes spread over the level's biggest connected part by farthest-point
// sampling (the same on every copy: same level, same node order), and a partner node 700-1400 uu from area k's node.
bool PickStressArea(const LocalPlayer& /*p*/, int k, int n, FVector& a, FVector& b) {
    if (g_nodes.empty() || n < 1 || k < 0 || k >= n) return false;
    // Biggest component (edges both ways).
    const size_t N = g_nodes.size();
    std::vector<std::vector<int>> adj(N);
    for (size_t i = 0; i < N; ++i)
        for (auto& e : g_nodes[i].e) adj[i].push_back(e.first), adj[e.first].push_back(static_cast<int>(i));
    std::vector<int> comp(N, -1), size;
    for (size_t s = 0; s < N; ++s) {
        if (comp[s] >= 0) continue;
        const int c = static_cast<int>(size.size());
        size.push_back(0);
        std::vector<int> st{static_cast<int>(s)};
        comp[s] = c;
        while (!st.empty()) {
            const int x = st.back();
            st.pop_back();
            ++size[c];
            for (int y : adj[x]) if (comp[y] < 0) comp[y] = c, st.push_back(y);
        }
    }
    const int big = static_cast<int>(std::max_element(size.begin(), size.end()) - size.begin());
    std::vector<int> ids;
    for (size_t i = 0; i < N; ++i)
        if (comp[i] == big && ClassName(g_nodes[i].a) == "PathNode") ids.push_back(static_cast<int>(i));
    if (ids.size() < static_cast<size_t>(n)) return false;
    // Start from the node farthest from the component's centre, then farthest-point sampling (2D).
    FVector c{};
    for (int i : ids) c.X += g_nodes[i].p.X, c.Y += g_nodes[i].p.Y;
    c.X /= ids.size(), c.Y /= ids.size();
    std::vector<int> picked;
    int first = ids[0];
    for (int i : ids) if (Dist2D(g_nodes[i].p, c) > Dist2D(g_nodes[first].p, c)) first = i;
    picked.push_back(first);
    std::vector<float> dmin(ids.size(), 1e30f);
    while (static_cast<int>(picked.size()) < n) {
        int best = -1;
        float bd = -1.f;
        for (size_t j = 0; j < ids.size(); ++j) {
            dmin[j] = (std::min)(dmin[j], Dist(g_nodes[ids[j]].p, g_nodes[picked.back()].p));
            if (dmin[j] > bd) bd = dmin[j], best = ids[j];
        }
        picked.push_back(best);
    }
    const int me = picked[k];
    a = g_nodes[me].p;
    b = a;
    std::vector<FVector> path;
    for (int i : ids) {
        const float d = Dist(g_nodes[i].p, a);
        if (d < 700.f || d > 1400.f || fabsf(g_nodes[i].p.Z - a.Z) > 250.f) continue;
        if (AStar(a, g_nodes[i].p, path) && path.size() >= 2) {
            b = g_nodes[i].p;
            break;
        }
    }
    std::string all;
    for (int i : picked) all += " " + V3(g_nodes[i].p);
    Log("ap: stress areas (%d of %u PathNodes in the main part):%s", n, static_cast<unsigned>(ids.size()), all.c_str());
    return true;
}

// The adopted Little Sister gathers from an ADAM corpse (Booty with the AdamAlert overlay) via ShockPlayer.DeployGatherer(theBooty).
// Returns 1 if called, 0 if nothing to do, -1 if the call failed.
static int DeployOn(const LocalPlayer& p, void* best) {
    if (!p.pawn || !best || !GetObjectProp(p.pawn, "AdoptedGatherer")) return 0;
    const float bd = Dist(ActorLocation(best), p.location);
    const int size = FunctionParmsSize(p.pawn, L"DeployGatherer");
    const int off = FunctionParamOffset(p.pawn, L"DeployGatherer", "theBooty");
    if (size <= 0 || off < 0 || size > 64) {
        Log("ap: DeployGatherer parms %d off %d", size, off);
        return -1;
    }
    // Host gathers never finished on Gallery (AdoptionGathers 0, bIsGathering 0, needle out next to the corpse), the
    // guest's did. The stuck host sister still had PanicInducer = the host's own ShockPlayer, from the fight with her
    // Big Daddy; a guest's sister (its Big Daddy killed on the host) has none. Logged for both, and cleared before the
    // deploy (2026-12-25 test: does a panicking sister ever gather?).
    void* sis = GetObjectProp(p.pawn, "AdoptedGatherer");
    if (void* panic = GetObjectProp(sis, "PanicInducer")) {
        const int po = CheckedPropOffset(sis, "PanicInducer", "ObjectProperty", 4);
        if (po >= 0) *reinterpret_cast<void**>(static_cast<uint8_t*>(sis) + po) = nullptr;
        Log("ap: gather: %s had PanicInducer %s (escort %s): cleared %d", ObjectPath(sis).c_str(), ObjectPath(panic).c_str(),
            GetObjectProp(sis, "ProtectorEscort") ? ObjectPath(GetObjectProp(sis, "ProtectorEscort")).c_str() : "none", po >= 0);
    } else {
        Log("ap: gather: %s has no PanicInducer", ObjectPath(sis).c_str());
    }
    uint8_t parms[64] = {};
    *reinterpret_cast<void**>(parms + off) = best;
    const bool ok = CallFunction(p.pawn, L"DeployGatherer", parms, size);
    g_deployAt = g_now;
    uint8_t ph = 255;
    ReadProp(sis, "Physics", ph);
    Log("ap: DeployGatherer(%s) %.0f uu away -> %d (her Physics %u)", ObjectPath(best).c_str(), bd, ok, ph);
    return ok ? 1 : -1;
}
static int DeployToNearestBooty(const LocalPlayer& p, float maxDist) {
    void* best = nullptr;
    float bd = maxDist;
    for (void* b : FindObjectsOfClass("Booty", nullptr, 64)) {
        if (!ActorLive(b) || g_visited.count(b) || !IsAdamBooty(b)) continue;
        const float d = Dist(ActorLocation(b), p.location);
        if (d < bd) bd = d, best = b;
    }
    return DeployOn(p, best);
}
}  // namespace

// A guest bot's Little Sister turn: one the host gave it (live, her Big Daddy down) or one it carries.
bool GuestSisterTurn(const LocalPlayer& p) {
    if (IsHost() || !IsNetActive()) return false;
    static bool was = false;
    // Asked every frame: the sister scan behind it was 60 Gatherer scans a second (21:26: 1.2 s of scans in 30 s).
    static DWORD lastAt = 0;
    if (GetTickCount() - lastAt < 250) return was;
    lastAt = GetTickCount();
    bool now = false;
    if (void* a = GetObjectProp(p.pawn, "AdoptedGatherer"); a && ActorLive(a)) now = true;
    else {
        Goal g;
        now = SisterHuntGoalScan(p, g);
    }
    if (now != was) was = now, Log("ap: my Little Sister turn %s", now ? "starts: leading for her" : "is over: following again");
    g_guestSisterTurn = now;
    return now;
}

bool AutopilotOn() { return g_on; }

void StartAutopilot() {
    g_on = GetPrivateProfileIntW(L"Coop", L"Autopilot", 0, ConfigPath().c_str()) != 0 || wcsstr(GetCommandLineW(), L"-coopap") != nullptr;
    if (g_on) Log("ap: on from coop.ini");
}

void UpdateAutopilot(float dt) {
    g_now += dt;
    {
        static DWORD t0 = GetTickCount();
        static unsigned frames = 0;
        ++frames;
        const DWORD now = GetTickCount();
        if (now - t0 >= 30000) {
            Log("ap: %.1f frames/s over the last %.0f s (game dt %.3f)", frames * 1000.0 / (now - t0), (now - t0) / 1000.0, dt);
            t0 = now;
            frames = 0;
        }
    }
    KeyTick();
    CovTick();
    if (!g_on) {
        // Test copies with the bot switched off (`!ap off`): a training box still pauses the game, and closing it by
        // hand (CloseWarning + DismissTraining) left Level.Pauser set. Nothing could fire then: the Hack Tool dart, the
        // Research Camera and the shotgun all "never finished equipping" in background copies (12-24 10:00-13:11).
        // The cause was the pause, not the missing focus: the same commands did nothing in the foreground either, and
        // the bot's own pause watchdog (ForceUnPause) fixed it at once. So test copies keep that watchdog.
        static const bool testCopy = wcsstr(GetCommandLineW(), L"-coopap") != nullptr || wcsstr(GetCommandLineW(), L"-coopnofocus") != nullptr;
        if (testCopy) {
            LocalPlayer p = ReadLocalPlayer();
            if (p.pawn && p.controller) PauseTick(p);
            // The new-slot screen ("Select a Plasmid to place in your new unlocked slot ... PRESS SPACE", PlasmidEquipUIActive)
            // that `!ap fullkit` brings up does not set Level.Pauser, so PauseTick never saw it. Under it the copy fires
            // nothing (round 20: a guest stood in it for all of round 19's Abyss Big Daddy tries; its Rivet Gun "missed"
            // every time; after Space, 5 of 5 hits reached the host and the guest killed it). Space, as a player would.
            // Space on the gene bank part brings up its WarningUIActive box ("Select a Plasmid ... PRESS SPACE"), which stayed
            // up too (PauseTick's one accept came in the same tick): each is accepted in turn, 6 s apart.
            static float eqSince = -1.f, eqAcceptAt = -1e9f;
            struct { wchar_t* data; int32_t num, max; } cs{};
            bool eq = false;
            if (p.controller && ReadProp(p.controller, "LastPlayerInputContext", cs) && cs.data && cs.num > 0 && cs.num < 64)
                eq = wcsstr(cs.data, L"PlasmidEquipUI") != nullptr || wcsstr(cs.data, L"WarningUI") != nullptr;
            {
                static std::wstring lastCs;
                const std::wstring now = cs.data && cs.num > 0 && cs.num < 64 ? std::wstring(cs.data) : std::wstring();
                if (now != lastCs) Log("ap: input context %S -> %S (bot off)", lastCs.c_str(), now.c_str()), lastCs = now;
            }
            if (!eq) eqSince = -1.f;
            else if (eqSince < 0.f) eqSince = g_now;
            else if (g_now - eqSince > 3.f && g_now - eqAcceptAt > 6.f) eqAcceptAt = g_now, AcceptPopup("new-slot screen up 3 s (bot off)");
            // Dead with the bot off (coverage tests, 18:54): the first death's "PRESS SPACE" box holds the revive. Test
            // copies only (-coopap / -coopnofocus): a real player's client keeps the game's own box.
            static float deadAt = -1.f, closedAt = -1e9f;
            if (p.pawn && p.controller && p.health <= 0.f) {
                if (deadAt < 0.f) deadAt = g_now;
                if (g_now - deadAt > 4.f && g_now - closedAt > 5.f) closedAt = g_now, ClosePopups(p, "dead 4 s (bot off)");
            } else {
                deadAt = -1.f;
            }
        }
        return;
    }
    LocalPlayer p = ReadLocalPlayer();
    {
        static unsigned gen = 0;
        if (gen != EngineCacheGen()) {
            gen = EngineCacheGen();
            g_usedAt.clear(), g_keypadDone.clear(), g_questTried.clear(), g_questTriedLoc.clear(), g_visited.clear(), g_goalScript = nullptr;
        }
    }
    if (NoChamberWaiting()) {  // down on a map with no Vita-Chamber: a spectator until the level ends
        static float said = -1e9f;
        if (g_now - said > 30.f) said = g_now, Log("ap: down (no Vita-Chamber): spectating, holding still");
        g_wantAccel = false;
        if (g_firing && p.pawn) CallFunction(p.pawn, L"CeaseFiring"), g_firing = false;
        return;
    }
    if (!p.pawn || !p.controller || p.health <= 0.f) {
        g_wantAccel = false;
        // Dead: still close popups. The first death shows a WarningMessageBox ("You have DIED ... PRESS SPACE") and the
        // Vita-Chamber respawn waits for it (00:57:42 a real-fight guest death stayed dead 4 min; CloseWarning +
        // DismissTraining by hand -> respawned at 100 hp 5 s later).
        if (p.pawn && p.controller) {
            static float closedAt = -1e9f;
            if (g_deadSince < 0.f) g_deadSince = g_now, Log("ap: dead: waiting for the Vita-Chamber");
            PopupTick(p);
            if (g_now - g_deadSince > 4.f && g_now - closedAt > 5.f) {
                closedAt = g_now;
                ClosePopups(p, "dead 4 s");
            }
        }
        return;
    }
    if (g_deadSince >= 0.f) Log("ap: alive again after %.0f s (hp %.0f)", g_now - g_deadSince, p.health), g_deadSince = -1.f;
    if (CurrentMapName() != g_map) ResetForMap(p);
    // A story script that takes the player's input (ActionSetOrUnsetInputContext: ShockPlayerController.
    // LastPlayerInputContext "NullInput") is moving the player itself: Gulag's final elevator rode up without the host,
    // which had walked out (07:53), so the ending never started. The bot holds still then (popups still closed), for at
    // most 120 s per hold.
    {
        static std::string lastCtx;
        static float holdSince = -1.f;
        struct { wchar_t* data; int32_t num, max; } str{};
        std::string ctx;
        if (ReadProp(p.controller, "LastPlayerInputContext", str) && str.data && str.num > 0 && str.num < 64)
            for (int i = 0; i + 1 < str.num; ++i) ctx += static_cast<char>(str.data[i]);
        if (ctx != lastCtx) Log("ap: player input context %s -> %s", lastCtx.empty() ? "-" : lastCtx.c_str(), ctx.c_str()), lastCtx = ctx;
        // A loot screen (a corpse or a container the bot used): everything is taken, as a player's "take all" would
        // (Gulag pass 2: GUL_GetKey2 ends on MessageReceivedInventory, KeyHolderLooted; the key is on the Big Daddy
        // Sinclair0's body. The bot used the body, the screen closed with nothing taken, and the step was cheated after
        // 133 s). Then CloseContainer.
        // The take waits for the open container (GetCurrentContainer): just after the use it is still None, the take did
        // nothing and CloseContainer faulted (12-31 01:47, host and g1 on Sinclair0's body); at most 4 s.
        static float uiSince = -1.f;
        if (ctx.find("ContainerUI") == std::string::npos) uiSince = -1.f;
        else if (uiSince < 0.f) uiSince = g_now;
        void* openCont = nullptr;
        if (uiSince >= 0.f && p.pawn && FunctionParmsSize(p.pawn, L"GetCurrentContainer") == 4)
            CallFunction(p.pawn, L"GetCurrentContainer", &openCont, 4);
        static bool saidNone = false;
        if (uiSince < 0.f) saidNone = false;
        if (uiSince >= 0.f && !openCont && g_now - uiSince > 4.f && !saidNone)
            saidNone = true, Log("ap: loot screen: no open container after 4 s (nothing taken)");
        if (uiSince >= 0.f && openCont) {
            static float tookAt = -1e9f;
            if (g_now - tookAt > 1.f) {
                tookAt = g_now;
                const bool all = CallFunction(p.controller, L"CollectAllContainerItems", nullptr, 0);
                const bool closed = CallFunction(p.controller, L"CloseContainer", nullptr, 0);
                Log("ap: loot screen: CollectAllContainerItems -> %d, CloseContainer -> %d", all, closed);
            }
        }
        // Not only NullInput: BathysphereUIActive is a cinematic/UI context too (Eden 08:30: during the gas cinematic
        // the host's route teleport dropped it out of the world, and the guest kept snapping after it). Playable
        // contexts: Default and LittleSisterMode (Eden's Little Sister part).
        // A gene bank context left behind (2026-12-25 Abyss guest: PlasmidEquipUIActive after parity added plasmids on
        // arrival; CloseTonicNow every 3 s for minutes and the guest held still, 10+ "stuck" leash snaps): after 3
        // closes it is taken as stale and the bot plays on.
        static int geneCloses = 0;
        if (ctx.find("PlasmidEquipUI") == std::string::npos) geneCloses = 0;
        const bool staleGene = geneCloses >= 3;
        // Any other menu context the closes below never clear (2026-12-25 Education guest gate run: CraftingUIActive at
        // load, with no crafting screen up; StopMovie(Crafting) every 3 s for 14 min, and the guest held still the whole
        // run): after 5 closes it is taken as stale too, and the bot plays on.
        static int menuCloses = 0;
        static std::string menuCtx;
        if (ctx != menuCtx) menuCtx = ctx, menuCloses = 0;
        const bool staleMenu = menuCloses >= 5;
        // A warning box (WarningUIActive) is accepted with Space, as a player does, first and then every 6 s, also once
        // it is taken as stale. Round 21 Education: the first-tonic box's WarningUIActive got 5 StopMovie(Warning) and
        // was taken as stale at 09:25:17, but it stayed up until 09:38:17, when the bot-off accept closed it. Under it
        // Script54's FirstDaddyModal training message waited, so Script91 never spawned the first Big Daddy and sister:
        // EDU_KillBigDaddy was cheated, no sister was carried, the vent opened no choice and ADAM stayed 0.
        {
            static float warnSince = -1.f, warnAcceptAt = -1e9f;
            if (ctx.find("WarningUI") == std::string::npos) warnSince = -1.f;
            else if (warnSince < 0.f) warnSince = g_now;
            else if (g_now - warnSince > 1.5f && g_now - warnAcceptAt > 6.f) {
                warnAcceptAt = g_now;
                // Live 12-30 Prelude-2 g1: after the first plasmid, the gene bank's "No Tonics to use in new slot" box
                // took Space for 3 min and stayed; the gene bank's own close (CloseTonicNow) shut it. After 20 s the
                // closes take turns with Space.
                static int warnTurn = 0;
                if (g_now - warnSince > 20.f && (++warnTurn & 1)) {
                    const bool t = CallFunction(p.controller, L"CloseTonicNow");
                    const bool q = CallFunction(p.controller, L"ClosePlasmiNow");
                    Log("ap: warning box up %.0f s: CloseTonicNow %d ClosePlasmiNow %d", g_now - warnSince, t, q);
                } else {
                    AcceptPopup("warning box up (bot on)");
                }
            }
        }
        // "No..." contexts other than NullInput only take one action away and leave the player walking (WelcomeBack's
        // flooded hall: NoJump; 17:04-17:06 the host held still 2 min in it, twice in two runs).
        const bool restricted = ctx.compare(0, 2, "No") == 0 && ctx.find("NullInput") == std::string::npos;
        const bool nullInput = !ctx.empty() && ctx.find("Default") == std::string::npos && ctx.find("LittleSister") == std::string::npos &&
                               !staleGene && !staleMenu && !restricted;
        if (!nullInput) holdSince = -1.f;
        else {
            if (holdSince < 0.f) holdSince = g_now, Log("ap: a script has the player's input (%s): holding still", ctx.c_str());
            g_inputHeldAt = g_now;
            // Held still, the player can still look: Gulag's ending (pass 2, 08:46) waits in the final elevator for a look
            // at EscapeExplosionVT (InPlayerViewTrigger10, 2900 uu off, MaxTraceDistance 5000). Pass 1 cheated it, but its
            // chain ends in ActionEndGame (never cheated). The bot turns to the nearest enabled view trigger within its
            // trace distance, one at a time, 3 s each.
            if (ctx.find("NullInput") != std::string::npos && g_now - holdSince > 2.f) {
                static void* look = nullptr;
                static float lookSince = 0.f;
                static std::map<void*, float> lookedAt;
                static unsigned lookedAtGen = 0;
                ForgetOnLoad(lookedAt, lookedAtGen);
                if (!look || g_now - lookSince > 3.f) {
                    if (look) lookedAt[look] = g_now;
                    look = nullptr;
                    float best = 1e9f;
                    for (void* v : FindObjectsOfClass("InPlayerViewTrigger", "", 400)) {
                        if (!ActorLive(v) || GetBoolProp(v, "enabled") == 0) continue;
                        auto la = lookedAt.find(v);
                        if (la != lookedAt.end() && g_now - la->second < 20.f) continue;
                        const float d = Dist(ActorLocation(v), p.location);
                        if (d < FloatProp(v, "MaxTraceDistance", 5000.f) && d < best) best = d, look = v;
                    }
                    lookSince = g_now;
                    if (look) Log("ap: held still: looking at view trigger %s (%.0f uu)", ObjectPath(look).c_str(), best);
                }
                if (look) Face(p, ActorLocation(look), true);
            }
            // The Vita-Chamber after a respawn waits for Use ("F - OPEN DOORS"): holding still there kept the host in
            // it for good (12-24 13:54, InResurrectionStation). Use every 3 s, as the player would.
            // A Little Sister's ADOPT / HARVEST prompt (GathererChoice, after her Big Daddy dies): the bot answers it
            // as a player would, Adopt (F) every 3 s (16:01: the guest's own sister turn held still at the prompt).
            static float choiceAt = -1e9f;
            // Both paths get played: every second new sister is harvested (B) on a guest, the others adopted; the
            // choice is kept per sister (her prompt comes back when she is picked up again after a gather).
            if (ctx.find("GathererChoice") != std::string::npos && g_now - holdSince > 1.f && g_now - choiceAt > 3.f) {
                choiceAt = g_now;
                static std::map<void*, bool> harvestHer;
                static unsigned harvestHerGen = 0;
                ForgetOnLoad(harvestHer, harvestHerGen);
                static int seen = 0;
                void* her = GetObjectProp(p.controller, "CurrentUseFocus");
                // No sister in focus: the choice is made and its animation is playing (16:16: Adopt pressed 5 times into
                // a running harvest). Nothing pressed.
                if (!her) goto choiceDone;
                // A guest adopts its first sister (adopt, gathers, vent are the longer path to cover), harvests the next.
                // !ap ventharvest on (TEST): every sister is harvested at this prompt too.
                if (!harvestHer.count(her)) harvestHer[her] = g_ventHarvest || (!IsHost() && (seen++ % 2 == 1));
                const bool harvest = her && harvestHer[her];
                Log("ap: Little Sister choice prompt for %s: %s -> %d", ObjectPath(her).c_str(), harvest ? "Harvest" : "Adopt",
                    CallFunction(p.controller, harvest ? L"Harvest" : L"Adopt"));
            }
        choiceDone:;
            // The vent's RESCUE / HARVEST prompt (RescueVentChoice): Adopt() closed it without a rescue on a guest and the
            // bot's next vent use opened it again (2026-12-24 23:15-23:18, Bouncer1 at PlacedGathererVentBouncer18). The
            // rescue is ShockPlayer.RescueGatherer(vent), as the F button does; every 4 s while the prompt is up.
            static float ventChoiceAt = -1e9f;
            if (ctx.find("RescueVentChoice") != std::string::npos && g_now - holdSince > 1.f && g_now - ventChoiceAt > 4.f) {
                ventChoiceAt = g_now;
                void* vent = GetObjectProp(p.controller, "CurrentUseFocus");
                if (!vent || !IsA(vent, "GathererVent")) {
                    float bd = 1e12f;
                    for (void* v : FindObjectsOfClass("GathererVent", "", 64)) {
                        if (!ActorLive(v)) continue;
                        const FVector l = ActorLocation(v);
                        const float d = (l.X - p.location.X) * (l.X - p.location.X) + (l.Y - p.location.Y) * (l.Y - p.location.Y) +
                                        (l.Z - p.location.Z) * (l.Z - p.location.Z);
                        if (d < bd) bd = d, vent = v;
                    }
                }
                // !ap ventharvest on: the prompt's HARVEST. The controller's Harvest did nothing at a vent (12-31 03:27);
                // the vent's harvest is ShockPlayer.LastChanceHarvestGatherer(vent), as RescueGatherer(vent) is its rescue.
                if (g_ventHarvest)
                    Log("ap: Little Sister vent prompt at %s: LastChanceHarvestGatherer (TEST choice) -> %d", vent ? ObjectPath(vent).c_str() : "(no vent)",
                        vent && CallFunction(p.pawn, L"LastChanceHarvestGatherer", &vent, 4));
                else
                    Log("ap: Little Sister vent prompt at %s: RescueGatherer -> %d", vent ? ObjectPath(vent).c_str() : "(no vent)",
                        vent && CallFunction(p.pawn, L"RescueGatherer", &vent, 4));
            }
            // The gene bank screen (PlasmidEquipUIActive: Use on a Gene Bank, or AddAvailablePlasmid): nothing in the bot
            // drives it. pc.CloseTonicNow closes it (stress test 17:47-17:50: the host stood in it 3 min; ClosePlasmiNow and
            // CloseAbilityMenu did not close it).
            static float geneCloseAt = -1e9f;
            if (ctx.find("PlasmidEquipUI") != std::string::npos && g_now - holdSince > 2.f && g_now - geneCloseAt > 3.f) {
                geneCloseAt = g_now;
                // A new plasmid's equip screen (WelcomeBack's pneumo-tube Telekinesis, 16:07, 16:29, 17:15: the host never
                // walked again after CloseTonicNow x3) may want ClosePlasmiNow: the three closes take turns.
                static const wchar_t* kGeneClose[] = {L"ClosePlasmiNow", L"CloseTonicNow", L"CloseAbilityMenu"};
                const wchar_t* fn = kGeneClose[geneCloses % 3];
                Log("ap: gene bank screen open: %S -> %d", fn, CallFunction(p.controller, fn));
                if (++geneCloses == 3) {
                    // WelcomeBack new campaign (16:07 and 16:29, both hosts): the pneumo tube's Telekinesis put this context
                    // up and the host never walked again (every later place was a teleport). The movies that are up are
                    // named, and each with Plasmid / Gene / Equip in its name is stopped the way ComboLock's was.
                    auto gui = FindObjectsOfClass("FlashGUIController", "", 2);
                    void* g = nullptr;
                    for (void* o : gui)
                        if (ObjectPath(o).find("Default__") == std::string::npos) g = o;
                    std::string seen;
                    for (void* m : FindObjectsOfClass("FlashMovie", "", 64)) {
                        const std::string mn = ObjectName(m);
                        if (mn.find("Default__") != std::string::npos) continue;
                        seen += " " + mn;
                        if (!g || (mn.find("Plasmid") == std::string::npos && mn.find("Gene") == std::string::npos &&
                                   mn.find("Equip") == std::string::npos))
                            continue;
                        uint8_t parms[16] = {};
                        FNameValue n{};
                        const bool named = LookupName(mn.c_str(), n);
                        memcpy(parms, &n, 8);
                        seen += "(StopMovie " + std::to_string(named && CallFunction(g, L"StopMovie", parms, 8)) + ")";
                    }
                    Log("ap: gene bank context still set after 3 closes: taken as stale, playing on; movies:%s", seen.c_str());
                }
            }
            // Any other menu screen the bot opened by accident (2026-12-24 23:31: its stuck "jump + use" opened the door
            // keypad's combination screen, ComboLockUIActive, and it stood there 10 min). Its Escape / Back binding
            // (CancelOrExit, as console command or FlashGUIController.CancelOrExit), pc close calls and an in-process
            // Escape did not close it (25-12 00:01-00:04, Abyss DoorKeypadControl0). The screen's own movie stop does:
            // FlashGUIController.StopMovie(<context without "UIActive">) closed ComboLock and gave back the Default
            // context. Every 3 s, then the top movie if that movie is not there. Not the hacking minigame (driven by
            // !hackauto), the gene bank (CloseTonicNow above), the Bathysphere screen or the Prelude intro (both end by
            // themselves: the intro's PreludeUIActive runs about 3.5 min).
            static float menuCancelAt = -1e9f;
            const size_t uiAt = ctx.find("UIActive");
            if (uiAt != std::string::npos && uiAt > 0 && ctx.find("Hacking") == std::string::npos &&
                ctx.find("PlasmidEquip") == std::string::npos && ctx.find("Bathysphere") == std::string::npos &&
                ctx.find("Prelude") == std::string::npos &&  // the intro (12-30 g1: 5 StopMovie(Prelude) left it at the equip screen for good)
                g_now - holdSince > 3.f && g_now - menuCancelAt > 3.f) {
                menuCancelAt = g_now;
                if (++menuCloses == 5) Log("ap: menu context %s still set after 5 closes: taken as stale, playing on", ctx.c_str());
                const std::string movie = ctx.substr(0, uiAt);
                auto gui = FindObjectsOfClass("FlashGUIController", "", 1);
                if (gui.empty()) {
                    Log("ap: menu screen %s open: no Flash GUI controller", ctx.c_str());
                } else if (!FindObjectsOfClass("FlashMovie", movie.c_str(), 1).empty()) {
                    uint8_t parms[16] = {};
                    FNameValue n{};
                    const bool named = LookupName(movie.c_str(), n);
                    memcpy(parms, &n, 8);
                    Log("ap: menu screen %s open: StopMovie(%s) -> %d", ctx.c_str(), movie.c_str(),
                        named && CallFunction(gui[0], L"StopMovie", parms, 8));
                } else {
                    Log("ap: menu screen %s open (no movie %s): StopTopPlayingMovie -> %d", ctx.c_str(), movie.c_str(),
                        CallFunction(gui[0], L"StopTopPlayingMovie"));
                }
            }
            static float stationUseAt = -1e9f;
            if (ctx.find("Resurrection") != std::string::npos && g_now - holdSince > 2.f && g_now - stationUseAt > 3.f) {
                stationUseAt = g_now;
                Log("ap: in the Vita-Chamber: Use to open its doors -> %d", CallFunction(p.controller, L"Use"));
                ExecConsole(L"UseStopped");
            }
            if (g_now - holdSince < 120.f) {
                g_wantAccel = false;
                PopupTick(p);
                return;
            }
        }
    }
    // Riding a moving mover (WelcomeBack's elevator, 17:18-17:19): the bot pressed ElevatorButton0 again every few
    // seconds on the way up (each press can send it back) and its "stuck" jumps on the rising car dropped it 4000 uu
    // down the shaft. While the pawn's Base is a Mover that moved in the last 4 s: hold still, no use, no jump. When
    // the ride ends, an elevator button that was the goal is done (pressing it again sends the car back).
    {
        static void* rideBase = nullptr;
        static FVector rideLast{};
        static float movedAt = -1e9f;
        static bool riding = false;
        void* base = GetObjectProp(p.pawn, "Base");
        if (base && IsA(base, "Mover") && base != rideBase) rideBase = base, rideLast = ActorLocation(base);
        // The pawn's Base flickers on a moving car: the last car is watched while the pawn stays on top of it.
        if (rideBase && !(ObjectInGObjects(rideBase) && ActorLive(rideBase))) rideBase = nullptr;
        if (rideBase) {
            const FVector bl = ActorLocation(rideBase);
            static float onAt = -1e9f;  // the last time the pawn had this car as its Base
            if (base == rideBase) onAt = g_now;
            if (Dist(bl, rideLast) > 2.f && g_now - onAt < 4.f) movedAt = g_now;
            rideLast = bl;
            if (g_now - onAt > 60.f) rideBase = nullptr;
        }
        // The Base is not the car for long stretches of a ride (17:41:49-17:42:09: walking physics, rising 100+ uu/s, Base
        // something else): rising or sinking steadily on walking physics (BS2: 2) near a car that moved counts too.
        {
            static FVector zAt{};
            static float zT = -1e9f;
            if (g_now - zT > 0.5f) {
                const float v = (p.location.Z - zAt.Z) / (g_now - zT);
                if (g_now - zT < 2.f && fabsf(v) > 60.f && p.physics == 2 && Dist2D(zAt, p.location) < 40.f && rideBase) movedAt = g_now;
                zAt = p.location, zT = g_now;
            }
        }
        // Also the first 90 s after pressing an elevator button: the car waits for an ambush first (WelcomeBack 17:31: the
        // game shut the gate with the player inside, the bot opened it, walked out to melee the thugs and the car left
        // without it). The bot shoots from the car meanwhile.
        if (movedAt > g_elevatorUsedAt && g_now - movedAt > 4.f) g_elevatorUsedAt = -1e9f;  // the car came and stopped
        // 4 s: the car's place does not change on every tick (17:36:10-17:36:18 the ride flickered on and off every 1.5 s
        // and the stuck tiers jumped and hopped off the rising car).
        const bool now = (rideBase && g_now - movedAt < 4.f) || g_now - g_elevatorUsedAt < 90.f;
        if (now != riding) {
            riding = now;
            Log("ap: %s %s at %s", now ? "riding" : "ride over on", rideBase ? ObjectPath(rideBase).c_str() : "(left it)", V3(p.location).c_str());
            if (!now && g_useTarget && IsA(g_useTarget, "ElevatorButton")) {
                g_questTried.insert(g_useTarget);
                Log("ap: %s took me here: not pressed again", ObjectPath(g_useTarget).c_str());
                g_useTarget = nullptr;
            }
            for (void* b : FindObjectsOfClass("ElevatorButton", "", 16))
                if (!now && ActorLive(b) && Dist(ActorLocation(b), p.location) < 400.f) g_questTried.insert(b);
        }
        if (riding) {
            g_inputHeldAt = g_now;
            g_wantAccel = false;
            g_useTarget = nullptr;
            Fight(p);
            g_stuckAt = g_now, g_stuckFrom = p.location, g_stuckTier = 0;
            PopupTick(p);
            return;
        }
    }
    static double apc[6] = {};
    static DWORD apT0 = GetTickCount();
    LARGE_INTEGER qf, qa, qb;
    QueryPerformanceFrequency(&qf);
    auto tm = [&](int i, auto&& fn) {
        QueryPerformanceCounter(&qa);
        fn();
        QueryPerformanceCounter(&qb);
        apc[i] += (qb.QuadPart - qa.QuadPart) * 1000.0 / qf.QuadPart;
    };
    if (GetTickCount() - apT0 >= 30000) {
        if (apc[0] + apc[1] + apc[2] + apc[3] + apc[4] + apc[5] > 3000.0)
            Log("ap perf (ms/30 s): move %.0f popup %.0f god %.0f use %.0f fight %.0f lead %.0f (goal %.0f sister %.0f explore %.0f)", apc[0],
            apc[1], apc[2], apc[3], apc[4], apc[5], g_lt[0], g_lt[1], g_lt[2]);
        for (double& c : g_lt) c = 0;
        for (double& c : apc) c = 0;
        apT0 = GetTickCount();
    }
    tm(0, [&] { HookProcessMove(p); });
    tm(1, [&] { PopupTick(p); });
    tm(2, [&] { EnsureGod(p); });
    g_wantAccel = false;
    bool using_ = false;
    if (DartHackTick(p)) return;  // a hack by dart in progress
    tm(3, [&] { using_ = UseStep(p); });
    if (using_) return;  // looking at a usable for a moment before using it
    tm(4, [&] { Fight(p); });
    static float progAt = 0.f;
    if (g_now - progAt > 30.f) {
        progAt = g_now;
        Log("ap: progress map %s at %s hp %.0f goal %s", g_map.c_str(), V3(p.location).c_str(), p.health, g_goalName.c_str());
    }
    // Close in on the enemy being fought (11:15: the guest stood still while a pistol splicer shot it; out of rivets the
    // only damage is melee, within 170 uu). Not for turrets/cameras (they do not come down to us).
    if (g_fightTarget) {
        const std::string c = ClassName(g_fightTarget);
        const bool fixed = c.find("Turret") != std::string::npos || c.find("Camera") != std::string::npos || c.find("SecurityBot") != std::string::npos;
        const FVector t = ActorLocation(g_fightTarget);
        const float d = Dist(t, p.location);
        if (!fixed && d > 140.f && d < 1000.f && fabsf(t.Z - p.location.Z) < 250.f) {
            Steer(p, t, false);
            Unstuck(p);
            return;
        }
    }
    if (OutOfWorldRescue(p)) return;
    tm(5, [&] {
        if (g_stress) PatrolTick(p);
        else if (g_gateTest || (g_leader && IsHost())) LeadTick(p);
        else if (GuestSisterTurn(p)) LeadTick(p);
        else FollowTick(p);
    });
}


// ---- sync coverage test actions (2026-12-25, the user: exercise every mechanic on every client) ------------------
// !ap fullkit: every weapon, ammo, every plasmid available, EVE, money and ADAM (TEST cheat, logged).
// !ap wield <class substring>: hold that weapon. !ap shoot <class substring> <target> [s]: hold it, face the target
// and keep the trigger down for s seconds (default 1.5). !ap castp <Plasmid base, e.g. Incineration> <target|none> [s]:
// equip and select that plasmid and cast it at the target every 1.5 s for s seconds (default 2).
// Runs with the bot on or off. Each action logs "cov: ..." lines that the coverage script greps.
static struct {
    std::string weapon, plasmid, target;
    float until = -1.f;
    bool shooting = false, casting = false;
    bool tk = false;        // !ap tkthrow: grab g_cov.tkObj with Telekinesis, then throw it at the target
    int tkRegrabs = 0;      // an enemy came instead of the prop: let go and pulled again
    std::string tkObj;
    int tkPhase = 0;        // 0 pulling, 1 aiming the held object, 2 thrown
    float tkAt = 0.f;
    float castAt = -1e9f;
    float aimZ = 0.f;       // !ap shoot <w> <t> <s> [aimZ]: aim this far above the target (projectile drop, tests)
    bool held = false;
    float heldAt = 0.f;
} g_cov;
// The cached index (1 s old at most) first: a fresh scan walks all GObjects (158k objects, ~6 ms) and the shooting tick
// asked every frame (Ghetto guest 12-27: Holdable 410 calls, 2.6 s in 30 s). Fresh only when the pawn changed weapons
// since (a GiveWeapon invalidates the index anyway) or nothing was found; the result is kept 250 ms per pawn.
static std::vector<void*> OwnWeapons(void* pawn) {
    static void* lastPawn = nullptr;
    static DWORD lastAt = 0;
    static std::vector<void*> last;
    const DWORD now = GetTickCount();
    if (pawn == lastPawn && now - lastAt < 250) {
        bool ok = true;
        for (void* w : last) ok = ok && ActorLive(w);
        if (ok) return last;
    }
    std::vector<void*> out;
    auto pick = [&](const std::vector<void*>& all) {
        for (void* w : all)
            if (ActorLive(w) && (GetObjectProp(w, "Holder") == pawn || GetObjectProp(w, "Owner") == pawn)) out.push_back(w);
    };
    pick(FindObjectsOfClass("Holdable", "", 400));
    void* crt = GetObjectProp(pawn, "CrtWeapon");
    if (out.empty() || (crt && std::find(out.begin(), out.end(), crt) == out.end())) out.clear(), pick(FindObjectsOfClassFresh("Holdable", "", 400));
    lastPawn = pawn, lastAt = now, last = out;
    return out;
}
static void* OwnWeapon(void* pawn, const char* part) {
    std::string want = part;
    for (auto& c : want) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    for (void* w : OwnWeapons(pawn)) {
        std::string cn = ClassName(w);
        for (auto& c : cn) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        if (cn.find(want) != std::string::npos) return w;
    }
    return nullptr;
}
// The cached Actor index can miss an actor spawned since it was built (12-25 22:38: a test enemy spawned for a cast was
// "found" by the command, then never by the per-frame tick: 0 effect samples). A miss is looked up fresh, at most twice
// a second per name, and the pointer is kept while it stays that live actor.
static void* CovTarget(const std::string& nm) {
    if (nm.empty() || nm == "none") return nullptr;
    static std::map<std::string, std::pair<void*, float>> cache;
    auto& c = cache[nm];
    if (c.first && ObjectInGObjects(c.first) && ObjectName(c.first) == nm) return c.first;
    c.first = nullptr;
    for (void* o : FindObjectsOfClass("Actor", nm.c_str(), 8)) if (ObjectName(o) == nm) return c.first = o;
    if (g_now - c.second < 0.5f && c.second != 0.f) return nullptr;
    c.second = g_now;
    for (void* o : FindObjectsOfClassFresh("Actor", nm.c_str(), 8)) if (ObjectName(o) == nm) return c.first = o;
    return nullptr;
}
// !ap fxwatch <actor> [s]: sample that actor's plasmid effect state on this copy for s seconds (default 8) and log what
// was seen once: shocked, frozen, burning, hypnotized (bProtectingPlayer), Security Command beacon, lifted (Cyclone,
// Telekinesis: 60+ uu above its start or falling) and its lowest health. The coverage script runs it on every copy
// around one player's cast, so an effect-only plasmid is checked by its effect on the host, not by health.
static struct {
    std::string name;
    float until = -1.f, z0 = 0.f, minHp = 1e9f;
    int shock = 0, freeze = 0, burn = 0, hypno = 0, beacon = 0, lifted = 0, samples = 0;
    bool haveZ = false;
} g_fx;
static void FxTick() {
    if (g_fx.until < 0.f) return;
    void* t = CovTarget(g_fx.name);
    if (t && ActorLive(t)) {
        float now = 0.f, v = 0.f;
        if (void* lvl = GetObjectProp(t, "Level")) ReadProp(lvl, "TimeSeconds", now);
        if (ReadProp(t, "ShockedUntil", v) && v > now) g_fx.shock = 1;
        if (ReadProp(t, "FrozenUntil", v) && v > now) g_fx.freeze = 1;
        if ((ReadProp(t, "BurningUntil", v) && v > now) || GetBoolProp(t, "bBurning") == 1) g_fx.burn = 1;
        // Hypnotize: level 1 turns it berserk (BerserkUntil, BerserkRageStimuliSet), higher levels make it protect the player.
        if (GetBoolProp(t, "bProtectingPlayer") == 1 || (ReadProp(t, "BerserkUntil", v) && v > now)) g_fx.hypno = 1;
        if (ReadProp(t, "SecurityBeaconEndTime", v) && v > now) g_fx.beacon = 1;
        if (ReadProp(t, "Health", v) && v < g_fx.minHp) g_fx.minHp = v;
        const float z = ActorLocation(t).Z;
        if (!g_fx.haveZ) g_fx.z0 = z, g_fx.haveZ = true;
        if (z - g_fx.z0 > 60.f) g_fx.lifted = 1;
        ++g_fx.samples;
    }
    if (g_now > g_fx.until) {
        Log("cov: fx %s: shocked %d frozen %d burning %d hypnotized %d beacon %d lifted %d minhp %.1f (%d samples)", g_fx.name.c_str(),
            g_fx.shock, g_fx.freeze, g_fx.burn, g_fx.hypno, g_fx.beacon, g_fx.lifted, g_fx.minHp < 1e8f ? g_fx.minHp : -1.f, g_fx.samples);
        g_fx = {};
    }
}
// Test aid (!ap aimbone 1): aim the cov shots at the target's skeleton (high bone 4) instead of its actor location.
static bool g_aimAtBone = false;
static bool HighBoneLocation(void* actor, int idx, FVector& out) {
    const int nSz = FunctionParmsSize(actor, L"GetHighBoneNameFromIndex"), lSz = FunctionParmsSize(actor, L"GetBoneLocation");
    const int nIdx = FunctionParamOffset(actor, L"GetHighBoneNameFromIndex", "BoneIndex"), nRet = FunctionParamOffset(actor, L"GetHighBoneNameFromIndex", "ReturnValue");
    const int lName = FunctionParamOffset(actor, L"GetBoneLocation", "BoneName"), lRet = FunctionParamOffset(actor, L"GetBoneLocation", "ReturnValue");
    if (nSz <= 0 || nSz > 32 || lSz <= 0 || lSz > 32 || nIdx < 0 || nRet < 0 || lName < 0 || lRet < 0) return false;
    uint8_t np[32] = {}, lp[32] = {};
    *reinterpret_cast<int*>(np + nIdx) = idx;
    if (!CallFunction(actor, L"GetHighBoneNameFromIndex", np, static_cast<size_t>(nSz))) return false;
    memcpy(lp + lName, np + nRet, 8);
    if (!CallFunction(actor, L"GetBoneLocation", lp, static_cast<size_t>(lSz))) return false;
    memcpy(&out, lp + lRet, sizeof(out));
    return true;
}
static void CovTick() {
    FxTick();
    if (!g_on && g_dartTarget) {  // !ap dart with the bot off
        LocalPlayer q = ReadLocalPlayer();
        if (q.pawn && q.controller) DartHackTick(q);
    }
    if (g_cov.until < 0.f) return;
    LocalPlayer p = ReadLocalPlayer();
    if (!p.pawn || !p.controller) return;
    void* t = CovTarget(g_cov.target);
    if (t) {
        // Projectile weapons (spear, rocket spear, grenades): the shot drops and flies for a while, so aim ahead of a
        // moving target and above it by the drop over the flight time (round 9: every Speargun shot missed at 300-600 uu).
        FVector at = ActorLocation(t);
        if (g_aimAtBone) { FVector b{}; if (HighBoneLocation(t, 4, b)) at = b; }
        const bool proj = g_cov.shooting && (g_cov.weapon == "Speargun" || g_cov.weapon == "GrenadeLauncher");
        if (proj) {
            const float d = Dist(at, p.location);
            const float speed = g_cov.weapon == "Speargun" ? 2500.f : 1500.f;
            const float tt = d / speed;
            FVector v{};
            ReadProp(t, "Velocity", v);
            at.X += v.X * tt, at.Y += v.Y * tt;
            at.Z += 0.5f * 950.f * tt * tt;
        }
        at.Z += g_cov.aimZ;
        Face(p, at, true);
    }
    if (g_now > g_cov.until) {
        if (g_cov.shooting) CallFunction(p.pawn, L"CeaseFiring"), g_firing = false;
        if (g_cov.held) CallFunction(p.controller, L"UseActiveAbilityRelease");
        float h = -1.f;
        if (t) ReadProp(t, "Health", h);
        Log("cov: done %s %s at %s (target health %.1f, live %d)", g_cov.shooting ? "shoot" : "cast",
            g_cov.shooting ? g_cov.weapon.c_str() : g_cov.plasmid.c_str(), g_cov.target.c_str(), h, t ? ActorLive(t) : 0);
        g_cov = {};
        return;
    }
    if (g_cov.shooting) {
        void* w = OwnWeapon(p.pawn, g_cov.weapon.c_str());
        if (!w) return;
        static float heldSince = -1.f;
        if (GetObjectProp(p.pawn, "CrtWeapon") != w) { SelectWeapon(p, w); heldSince = -1.f; return; }
        if (heldSince < 0.f) heldSince = g_now;
        if (g_now - heldSince < 1.2f) return;  // the raise: a BeginFiring now is dropped (Ghetto 20:07, MachineGun kept 40)
        if (t && (g_cov.weapon == "Speargun" || g_cov.weapon == "GrenadeLauncher")) {
            // projectiles: within 450 uu (TEST teleport; staged targets came 1400 uu off, where a spear drops and misses)
            const FVector tl = ActorLocation(t);
            const float d = Dist(tl, p.location);
            static float saidAt = -1e9f;
            static std::string placedFor;
            // also when a wall is in the way (12-27 03:20: the spears stuck 100-200 uu out, in the wall the move put
            // between): spots on the line and to its sides, the first with a clear line to the target
            const bool blocked = HasLineOfSight(p, tl) == 0;
            if ((d > 700.f || blocked) && placedFor != g_cov.target + std::to_string(static_cast<int>(g_cov.until))) {
                placedFor = g_cov.target + std::to_string(static_cast<int>(g_cov.until));
                const float ux = (p.location.X - tl.X) / d, uy = (p.location.Y - tl.Y) / d;
                bool ok = false;
                FVector to{};
                for (float r : {450.f, 320.f, 220.f})
                    for (float side : {0.f, 0.6f, -0.6f, 1.2f, -1.2f}) {
                        if (ok) break;
                        const float c = std::cos(side), sn = std::sin(side);
                        const float dx = ux * c - uy * sn, dy = ux * sn + uy * c;
                        to = {tl.X + dx * r, tl.Y + dy * r, tl.Z + 20.f};
                        LocalPlayer q = p;
                        q.location = to;
                        if (HasLineOfSight(q, tl) == 1) ok = true;
                    }
                const bool moved = ok && MoveActorTo(p.pawn, to);
                if (g_now - saidAt > 3.f || moved)
                    saidAt = g_now, Log("cov: CHEAT %s: %.0f uu away%s, moved to %s -> %d (clear line %d)", g_cov.weapon.c_str(), d,
                                        blocked ? ", blocked" : "", V3(to).c_str(), moved, ok);
            }
        }
        if (t && g_cov.weapon == "Drill") {  // melee: stand 90 uu from it (TEST teleport, logged once a shoot)
            const FVector tl = ActorLocation(t);
            const float d = Dist(tl, p.location);
            static float saidAt = -1e9f;
            if (d > 140.f) {
                FVector to{tl.X + (p.location.X - tl.X) * 90.f / d, tl.Y + (p.location.Y - tl.Y) * 90.f / d, tl.Z + 10.f};
                const bool ok = MoveActorTo(p.pawn, to);
                if (g_now - saidAt > 3.f) saidAt = g_now, Log("cov: CHEAT drill: %.0f uu away, moved to %s -> %d", d, V3(to).c_str(), ok);
            }
        }
        {  // a weapon given by GiveWeapon starts with an empty magazine (Ghetto 20:02: MachineGun 0-160): filled (TEST)
            const int ro = CheckedPropOffset(w, "RoundsRemaining", "IntProperty", 4);
            if (ro >= 0 && *reinterpret_cast<int32_t*>(static_cast<uint8_t*>(w) + ro) < 4) {
                *reinterpret_cast<int32_t*>(static_cast<uint8_t*>(w) + ro) = 20;
                Log("cov: CHEAT magazine of %s -> 20", ObjectName(w).c_str());
            }
            // BS2 keeps the loaded rounds per ammo type in AmmoRoundsRemaining (12-26 00:15: MachineGun 0[0/0/0], fired 3 s,
            // no hit): the first type's too.
            const int ao = CheckedPropOffset(w, "AmmoRoundsRemaining", "ArrayProperty", 12);
            if (ao >= 0) {
                struct { int32_t* data; int32_t num, max; } arr{};
                memcpy(&arr, static_cast<uint8_t*>(w) + ao, sizeof(arr));
                // every ammo type: the special ones (rocket spear, AP) are loaded from their own entry
                for (int32_t i = 0; arr.data && i < arr.num && i < 8; ++i)
                    if (arr.data[i] < 4) {
                        arr.data[i] = 20;
                        Log("cov: CHEAT loaded rounds of %s (ammo type %d) -> 20", ObjectName(w).c_str(), i);
                    }
            }
        }
        static float firedAt = -1e9f;
        if (!g_firing || g_now - firedAt > 0.8f) {  // pressed again every 0.8 s (single-shot weapons, a dropped press)
            if (g_firing) CallFunction(p.pawn, L"CeaseFiring");
            uint8_t parms[4] = {};
            const bool first = !g_firing;
            g_firing = CallFunction(p.pawn, L"BeginFiring", parms, 4);
            firedAt = g_now;
            g_fireUntil = g_cov.until + 1.f;
            if (first) Log("cov: firing %s (%s) -> %d", ObjectName(w).c_str(), g_cov.target.c_str(), g_firing);
        }
        return;
    }
    if (g_cov.tk && g_cov.tkPhase < 2) {
        if (!ReadyPlasmid(p, "TelekinesisBasicPlasmid", "TelekinesisBasicAbility")) {
            static float eqAt = -1e9f;
            FNameValue nv;
            if (g_now - eqAt > 1.f && LookupName("TelekinesisBasicAbility", nv) && FunctionParmsSize(p.pawn, L"EquipAbilityByClassName") == 8) {
                eqAt = g_now;
                uint8_t q[8] = {};
                memcpy(q, &nv, sizeof(nv));
                CallFunction(p.pawn, L"EquipAbilityByClassName", q, sizeof(q));
            }
            return;
        }
        void* ab = nullptr;
        for (void* x : FindObjectsOfClass("TelekinesisAbility", "", 8))
            if (GetObjectProp(x, "Player") == p.pawn) ab = x;
        void* held = ab ? GetObjectProp(ab, "Target") : nullptr;
        void* o = CovTarget(g_cov.tkObj);
        if (g_cov.tkPhase == 0) {
            if (o) Face(p, ActorLocation(o), true);
            // Not an enemy instead of the staged prop (Gulag 12-26 15:38: g2 lifted a splicer and threw it; the target's
            // health stayed 150 on every copy, a missed test): let go and pull again, twice at most.
            if (held && o && held != o && IsA(held, "Pawn") && g_cov.tkRegrabs < 2) {
                ++g_cov.tkRegrabs;
                Log("cov: tk grabbed %s, not the prop %s: let go, pulling again (%d)", ObjectName(held).c_str(), g_cov.tkObj.c_str(),
                    g_cov.tkRegrabs);
                CallFunction(p.controller, L"UseActiveAbilityRelease");
                g_cov.held = false;
                if (o) MoveActorTo(o, FVector{p.location.X + (ActorLocation(o).X - p.location.X) * 0.5f,
                                              p.location.Y + (ActorLocation(o).Y - p.location.Y) * 0.5f, ActorLocation(o).Z}, true);
                return;
            }
            if (held) {
                g_cov.tkPhase = 1, g_cov.tkAt = g_now;
                Log("cov: tk grabbed %s (%s)", ObjectName(held).c_str(), ClassName(held).c_str());
            } else if (!g_cov.held) {
                float mx = 100.f, eve = 0.f;
                CallFunction(p.pawn, L"GetMaxBioAmmo", &mx, 4);
                CallFunction(p.pawn, L"GetBioAmmo", &eve, 4);
                if (eve < mx) { float d = mx - eve; CallFunction(p.pawn, L"AddBioAmmo", &d, sizeof(d)); }
                CallFunction(p.controller, L"UseActiveAbility");
                g_cov.held = true, g_cov.heldAt = g_now;
            } else if (g_now - g_cov.heldAt > 3.f) {  // nothing came: let go and pull again
                CallFunction(p.controller, L"UseActiveAbilityRelease");
                g_cov.held = false;
            }
            return;
        }
        if (g_now - g_cov.tkAt > 1.2f || !held) {  // held long enough while facing the target: let go (the throw)
            CallFunction(p.controller, L"UseActiveAbilityRelease");
            g_cov.held = false, g_cov.tkPhase = 2;
            Log("cov: tk threw %s at %s", held ? ObjectName(held).c_str() : "(dropped)", g_cov.target.c_str());
        }
        return;
    }
    if (g_cov.casting) {
        const std::string pl = g_cov.plasmid + "BasicPlasmid", ab = g_cov.plasmid + "BasicAbility";
        if (!ReadyPlasmid(p, pl.c_str(), ab.c_str())) {
            // UISelectAbilityClass did not take on WelcomeBack (18:47); EquipAbilityByClassName is what modes.cpp uses.
            static float eqAt = -1e9f;
            FNameValue nv;
            if (g_now - eqAt > 1.f && LookupName(ab.c_str(), nv) && FunctionParmsSize(p.pawn, L"EquipAbilityByClassName") == 8) {
                eqAt = g_now;
                uint8_t q[8] = {};
                memcpy(q, &nv, sizeof(nv));
                CallFunction(p.pawn, L"EquipAbilityByClassName", q, sizeof(q));
                void* cur = GetObjectProp(p.pawn, "ActiveAbility");
                Log("cov: EquipAbilityByClassName(%s): active %s", ab.c_str(), cur ? ObjectName(cur).c_str() : "None");
            }
            return;
        }
        if (g_cov.held && g_now - g_cov.heldAt > 0.4f) CallFunction(p.controller, L"UseActiveAbilityRelease"), g_cov.held = false;
        if (!g_cov.held && g_now - g_cov.castAt > 1.5f) {
            float mx = 100.f, eve = 0.f;
            CallFunction(p.pawn, L"GetMaxBioAmmo", &mx, 4);
            CallFunction(p.pawn, L"GetBioAmmo", &eve, 4);
            if (eve < mx) { float d = mx - eve; CallFunction(p.pawn, L"AddBioAmmo", &d, sizeof(d)); }
            CallFunction(p.controller, L"UseActiveAbility");
            g_cov.held = true, g_cov.heldAt = g_now, g_cov.castAt = g_now;
            Log("cov: cast %s at %s", pl.c_str(), g_cov.target.c_str());
        }
    }
}
static bool NameHas(const std::string& s, const char* part) {
    std::string a = s, b = part;
    for (auto& c : a) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    for (auto& c : b) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return a.find(b) != std::string::npos;
}
static bool CovCommand(const char* a) {
    if (strncmp(a, "tkthrow ", 8) == 0) {  // !ap tkthrow <object|prop> <target> [s]: Telekinesis grab, then a throw at it
        char o[96] = {}, t[96] = {};
        float sec = 0.f;
        sscanf_s(a + 8, "%95s %95s %f", o, 96u, t, 96u, &sec);
        LocalPlayer p = ReadLocalPlayer();
        std::string obj = o;
        if (obj == "prop" && p.pawn) {  // the nearest small loose physics prop (a chair, crate, radio...)
            float best = 1e9f;
            void* pick = nullptr;
            obj.clear();
            for (void* x : FindObjectsOfClassFresh("PhysicalReactiveActor", "", 4000)) {
                const std::string cn = ClassName(x);
                if (!ActorLive(x) || GetBoolProp(x, "bTelekinesisDisabled") == 1 || GetBoolProp(x, "bIsMountedTKObject") == 1 ||
                    GetBoolProp(x, "bIsLargeTKObject") == 1 || cn.compare(0, 4, "dyn_") != 0 || NameHas(cn, "rope") || NameHas(cn, "candle") ||
                    NameHas(cn, "light") || NameHas(cn, "Lamb") || NameHas(cn, "barrel") || NameHas(cn, "cylinder") || NameHas(cn, "bicycle"))
                    continue;
                const float d = Dist(ActorLocation(x), p.location);
                if (d < best) best = d, pick = x;
            }
            if (pick && best > 500.f) {  // brought 150 uu in front of the player, toward the target (TEST, logged)
                void* tg = CovTarget(t);
                FVector dir{1.f, 0.f, 0.f};
                if (tg) {
                    const FVector tl = ActorLocation(tg);
                    const float d = Dist(tl, p.location);
                    if (d > 1.f) dir = FVector{(tl.X - p.location.X) / d, (tl.Y - p.location.Y) / d, 0.f};
                }
                const FVector to{p.location.X + dir.X * 150.f, p.location.Y + dir.Y * 150.f, p.location.Z + 20.f};
                Log("cov: CHEAT tk prop %s (%.0f uu away) moved in front of me %s -> %d", ObjectName(pick).c_str(), best, V3(to).c_str(),
                    MoveActorTo(pick, to, true));
            }
            if (pick) obj = ObjectName(pick);
        }
        g_cov = {};
        g_cov.tk = true;
        g_cov.tkObj = obj;
        g_cov.target = t;
        g_cov.until = g_now + (sec > 0.f ? sec : 8.f);
        Log("cov: tkthrow %s at %s", obj.empty() ? "(no prop near)" : obj.c_str(), t);
        if (obj.empty()) g_cov = {};
        return true;
    }
    if (strncmp(a, "despawn ", 8) == 0) {  // !ap despawn <actor>: a test enemy's corpse out of the way (TEST): destroyed, else moved
        // far below. Corpses left at the staging spot took the next test's Electro Bolt (12-25 22:58: the guest's bolts
        // hit a corpse in front of the new enemy, "shocked 0" everywhere).
        void* t = CovTarget(a + 8);
        if (!t) return Log("cov: despawn %s: not found", a + 8), true;
        // Not destroyed any more: DestroyActor on a splicer with a CommanderGoal crashed in ShockAI.DestroyCommander (12-26
        // 02:09 a guest on Abyss, 03:50 the host on Gallery). It stays, hidden and out of every trace and collision.
        int n = 0;
        for (const char* f : {"bCollideActors", "bBlockActors", "bBlockPlayers", "bProjTarget", "bBlockZeroExtentTraces",
                              "bBlockNonZeroExtentTraces"})
            n += SetBoolProp(t, f, false) ? 1 : 0;
        SetBoolProp(t, "bHidden", true);
        Log("cov: CHEAT despawn %s: hidden, %d collision flags off", a + 8, n);
        return true;
    }
    if (strncmp(a, "covres ", 7) == 0) {  // !ap covres <shared|personal|gate> <LEVEL | item | who | result>: a test row in the log
        Log("cov: result %s", a + 7);
        return true;
    }
    if (strncmp(a, "fxwatch ", 8) == 0) {
        char t[96] = {};
        float sec = 8.f;
        sscanf_s(a + 8, "%95s %f", t, 96u, &sec);
        g_fx = {};
        g_fx.name = t;
        g_fx.until = g_now + sec;
        Log("cov: fxwatch %s for %.0f s (%s)", t, sec, CovTarget(t) ? "found" : "not found");
        return true;
    }
    if (strcmp(a, "fullkit") == 0) {
        LocalPlayer p = ReadLocalPlayer();
        if (!p.pawn) return true;
        NoteTestKitGrant();  // its plasmids are this player's own, not story grants
        // Only the classes not held yet: GiveWeapon does not check, and a guest that had the host's weapons through
        // parity ended up with 2 of each (12-25 18:44).
        static const wchar_t* const kTools[] = {L"Weapons.PlayerRivetGun", L"Weapons.PlayerDrill", L"Weapons.PlayerMachineGun",
                                                L"Weapons.PlayerShotgun", L"Weapons.PlayerSpeargun", L"Weapons.PlayerGrenadeLauncher",
                                                L"Weapons.PlayerDistanceHackingTool", L"Weapons.PlayerResearchVideoCamera"};
        const int size = FunctionParmsSize(p.pawn, L"GiveWeapon");
        for (const wchar_t* t : kTools) {
            char cn[64] = {};
            WideCharToMultiByte(CP_ACP, 0, t + 8, -1, cn, sizeof(cn), nullptr, nullptr);
            if (OwnWeapon(p.pawn, cn)) continue;
            static wchar_t buf[64];
            wcsncpy_s(buf, t, _TRUNCATE);
            struct { wchar_t* data; int32_t num, max; } str{buf, static_cast<int32_t>(wcslen(buf) + 1), static_cast<int32_t>(wcslen(buf) + 1)};
            uint8_t parms[24] = {};
            memcpy(parms, &str, sizeof(str));
            if (size > 0 && size <= 24) CallFunction(p.pawn, L"GiveWeapon", parms, static_cast<size_t>(size));
        }
        InvalidateScanIndex();
        mi::TopUpAmmo();
        for (const auto& am : {std::make_pair("Hacking_Ammo", 10), std::make_pair("Hacking_AutoHackAmmo", 3), std::make_pair("Rivet_TrapAmmo", 6),
                              // the special ammo (round 8: the AP / solid slug / rocket spear / RPG rows had no guest shots)
                              std::make_pair("MachineGun_ArmorPiercingBullet", 40), std::make_pair("Shotgun_SolidSlug", 12),
                              std::make_pair("Speargun_RocketSpearAmmo", 6), std::make_pair("GrenadeLauncher_RPG", 6)}) {
            void* cls = FindLoadedClass(am.first);
            uint8_t parms[12] = {};
            memcpy(parms, &am.second, 4);
            memcpy(parms + 4, &cls, 4);
            if (cls && FunctionParmsSize(p.pawn, L"GiveItemClass") == 8) CallFunction(p.pawn, L"GiveItemClass", parms, 8);
        }
        float eve = 200.f;
        CallFunction(p.pawn, L"AddBioAmmo", &eve, sizeof(eve));
        int n = 0;
        for (const char* pl : {"ElectroBoltBasicPlasmid", "IncinerationBasicPlasmid", "TelekinesisBasicPlasmid", "WinterBlastBasicPlasmid",
                               "CycloneTrapBasicPlasmid", "SwarmBasicPlasmid", "HypnotizeBasicPlasmid", "DecoyBasicPlasmid",
                               "SecurityCommandBasicPlasmid"}) {
            FNameValue nv;
            uint8_t parms[12] = {};
            if (!LookupName(pl, nv)) continue;
            memcpy(parms, &nv, sizeof(nv));
            CallFunction(p.pawn, L"TestAddAvailablePlasmid", parms, static_cast<size_t>(FunctionParmsSize(p.pawn, L"TestAddAvailablePlasmid")));
            n += PlasmidNameCall(p.pawn, L"IsPlasmidAvailable", pl);
        }
        for (const char* pr : {"Credits", "ADAM"}) {
            const int off = CheckedPropOffset(p.pawn, pr, "IntProperty", 4);
            if (off >= 0) *reinterpret_cast<int32_t*>(static_cast<uint8_t*>(p.pawn) + off) = 900;
        }
        std::string ws;
        for (void* w : OwnWeapons(p.pawn)) ws += " " + ClassName(w);
        Log("cov: CHEAT fullkit: %d plasmids available, weapons:%s", n, ws.c_str());
        return true;
    }
    // !ap credits <n>: set the player's money (TEST cheat, logged). fullkit's 900 is past the wallet's cap, and a full wallet
    // refuses a Cash_Pickup (round 22, Ghetto: "using pickup" then "did not happen", in use reach).
    if (strncmp(a, "credits ", 8) == 0) {
        LocalPlayer p = ReadLocalPlayer();
        const int off = p.pawn ? CheckedPropOffset(p.pawn, "Credits", "IntProperty", 4) : -1;
        const int v = atoi(a + 8);
        int was = -1;
        if (off >= 0) was = *reinterpret_cast<int32_t*>(static_cast<uint8_t*>(p.pawn) + off), *reinterpret_cast<int32_t*>(static_cast<uint8_t*>(p.pawn) + off) = v;
        Log("cov: CHEAT credits %d -> %d (was %d)", v, off >= 0, was);
        return true;
    }
    if (strncmp(a, "neardoor ", 9) == 0) {  // !ap neardoor <door>: onto the door's own touch zone, beside its leaf
        // The path node nearest a door can be out of its touch zone or behind a wall (12-26 door misses on RedLight, Gallery,
        // Abyss, Eden, Prelude-2). The body is put inside the door's collision cylinder, off the leaf along its facing
        // (front, back, then the sides), the first side with a clear line from the door's centre.
        char t[96] = {};
        sscanf_s(a + 9, "%95s", t, 96u);
        LocalPlayer p = ReadLocalPlayer();
        void* tg = CovTarget(t);
        if (!tg || !p.pawn) return Log("cov: neardoor %s: not found", t), true;
        const FVector dl = ActorLocation(tg);
        const float dr = FloatProp(tg, "CollisionRadius", 0.f), dh = FloatProp(tg, "CollisionHeight", 0.f);
        const float pr = FloatProp(p.pawn, "CollisionRadius", 34.f), ph = FloatProp(p.pawn, "CollisionHeight", 72.f);
        FRotator r{};
        if (const int ro = CheckedPropOffset(tg, "Rotation", "StructProperty", sizeof(FRotator)); ro >= 0)
            memcpy(&r, static_cast<const uint8_t*>(tg) + ro, sizeof(r));
        const float yaw = static_cast<float>(r.Yaw % 65536) * 3.14159265f / 32768.f;
        const float off = dr > 0.f ? std::max(pr + 24.f, std::min(dr + pr - 12.f, 110.f)) : 90.f;
        const float dirs[4][2] = {{cosf(yaw), sinf(yaw)}, {-cosf(yaw), -sinf(yaw)}, {-sinf(yaw), cosf(yaw)}, {sinf(yaw), -cosf(yaw)}};
        for (int k = 0; k < 4; ++k) {
            FVector to{dl.X + dirs[k][0] * off, dl.Y + dirs[k][1] * off, dl.Z - (dh > ph ? dh - ph : 0.f) + 10.f};
            LocalPlayer q = p;
            q.location = to;
            if (k < 3 && HasLineOfSight(q, dl) == 0) continue;
            Log("cov: CHEAT neardoor %s: teleport to %s (side %d, %.0f uu from its centre, zone r %.0f h %.0f) -> %d", t, V3(to).c_str(), k,
                off, dr, dh, MoveActorTo(p.pawn, to));
            return true;
        }
        return Log("cov: neardoor %s: no side clear", t), true;
    }
    // !ap front <actor> <dist> [yawOffset] [dz]: onto the point <dist> uu in front of the actor (its Rotation yaw plus
    // yawOffset, in UE units), dz below/above it, facing it. TEST (a camera spotting a player, round 9).
    if (strncmp(a, "front ", 6) == 0) {
        char nm[96] = {};
        float dist = 400.f, dz = -200.f;
        int yawOff = 0;
        sscanf_s(a + 6, "%95s %f %d %f", nm, 96u, &dist, &yawOff, &dz);
        LocalPlayer p = ReadLocalPlayer();
        void* t = CovTarget(nm);
        if (!p.pawn || !t) return Log("cov: TEST front %s: not found", nm), true;
        const int ro = CheckedPropOffset(t, "Rotation", "StructProperty", 12);
        int32_t rot[3] = {};
        if (ro >= 0) memcpy(rot, static_cast<uint8_t*>(t) + ro, 12);
        const float yaw = static_cast<float>(rot[1] + yawOff) * 3.14159265f / 32768.f;
        const FVector tl = ActorLocation(t);
        FVector to{tl.X + std::cos(yaw) * dist, tl.Y + std::sin(yaw) * dist, tl.Z + dz};
        const bool ok = MoveActorTo(p.pawn, to);
        LocalPlayer q = ReadLocalPlayer();
        Log("cov: TEST front %s (yaw %d + %d): moved to %s -> %d, line of sight %d", nm, rot[1], yawOff, V3(to).c_str(), ok,
            HasLineOfSight(q, tl));
        return true;
    }
    if (strncmp(a, "near ", 5) == 0) {  // !ap near <actor> [min] [max]: onto the closest path node in sight of it
        char t[96] = {};
        float mn = 250.f, mx = 1200.f;
        sscanf_s(a + 5, "%95s %f %f", t, 96u, &mn, &mx);
        LocalPlayer p = ReadLocalPlayer();
        void* tg = CovTarget(t);
        if (!tg || !p.pawn) return Log("cov: near %s: not found", t), true;
        const FVector at = ActorLocation(tg);
        void* best = nullptr;
        float bd = 1e9f;
        const std::string pre = CurrentMapName() + ".";  // g_map is empty with the bot off
        for (void* n : FindObjectsOfClass("PathNode", "", 20000)) {
            if (ObjectPath(n).compare(0, pre.size(), pre) != 0) continue;
            // plain floor nodes only: a Big Sister perch or a flying node put the shooter on a ledge 200 uu up (12-26 00:49)
            if (ClassName(n) != "PathNode") continue;
            const FVector l = ActorLocation(n);
            const float d = Dist(l, at);
            if (d < mn || d > mx || d >= bd || fabsf(l.Z - at.Z) > 150.f) continue;
            LocalPlayer q = p;
            q.location = l;
            if (HasLineOfSight(q, at) != 1) continue;
            best = n, bd = d;
        }
        bool blind = false;
        if (!best) {  // containers sit in walls (FastTrace to their centre is blocked): the nearest node then
            for (void* n : FindObjectsOfClass("PathNode", "", 20000)) {
                if (ObjectPath(n).compare(0, pre.size(), pre) != 0) continue;
                const float d = Dist(ActorLocation(n), at);
                // never the target's own node: RedLight 19:24:45 the host was put on PlayerPathNode3, where the test
                // splicer stood, and it was at 0 hp 2 s later with no hit logged (a telefrag): every RedLight cast missed
                if (d < bd && d <= 1500.f && d >= 150.f) best = n, bd = d, blind = true;
            }
        }
        if (!best) return Log("cov: near %s: no path node in sight within %.0f-%.0f uu", t, mn, mx), true;
        FVector to = ActorLocation(best);
        to.Z += 40.f;
        Log("cov: CHEAT near %s: teleport to %s (%s, %.0f uu, %s) -> %d", t, V3(to).c_str(), ObjectName(best).c_str(), bd,
            blind ? "nearest, not in sight" : "in sight", MoveActorTo(p.pawn, to));
        return true;
    }
    // Floor test for the staging cheats below: Actor.Trace (world geometry) from 50 uu above the point to 250 uu below it hits
    // something. FastTrace is no floor test (round 22: it said "clear" straight down at all 24 WelcomeBack nodes); 1/0/-1.
    auto floorUnder = [](void* pawn, const FVector& l) -> int {
        static int sz = -2, oe = -1, os = -1, orv = -1;
        if (sz == -2) {
            sz = FunctionParmsSize(pawn, L"Trace");
            oe = FunctionParamOffset(pawn, L"Trace", "TraceEnd");
            os = FunctionParamOffset(pawn, L"Trace", "TraceStart");
            orv = FunctionParamOffset(pawn, L"Trace", "ReturnValue");
        }
        if (sz <= 0 || sz > 128 || oe < 0 || os < 0 || orv < 0) return -1;
        uint8_t tp[128] = {};
        const FVector from{l.X, l.Y, l.Z + 50.f}, end{l.X, l.Y, l.Z - 250.f};
        memcpy(tp + oe, &end, sizeof(end));
        memcpy(tp + os, &from, sizeof(from));
        if (!CallFunction(pawn, L"Trace", tp, static_cast<size_t>(sz))) return -1;
        return *reinterpret_cast<void**>(tp + orv) ? 1 : 0;
    };
    // !ap beside <actor> [dist]: dist uu (default 70) from it, toward its nearest plain path node, at its height + 50, when a
    // trace finds a floor there; else onto that node (CHEAT, staging). Loose Cash_Pickups sit 200-250 uu from the nearest
    // node, past the use reach (round 21: `!ap near` stood the player on the node and the use did nothing).
    if (strncmp(a, "beside ", 7) == 0) {
        char t[96] = {};
        float dd = 70.f;
        sscanf_s(a + 7, "%95s %f", t, 96u, &dd);
        LocalPlayer p = ReadLocalPlayer();
        void* tg = CovTarget(t);
        if (!tg || !p.pawn) return Log("cov: beside %s: not found", t), true;
        const FVector at = ActorLocation(tg);
        const std::string pre = CurrentMapName() + ".";
        void* best = nullptr;
        float bd = 1e9f;
        for (void* n : FindObjectsOfClass("PathNode", "", 20000)) {
            if (ObjectPath(n).compare(0, pre.size(), pre) != 0 || ClassName(n) != "PathNode") continue;
            const FVector l = ActorLocation(n);
            const float d = Dist(l, at);
            if (d < bd && fabsf(l.Z - at.Z) < 200.f) best = n, bd = d;
        }
        if (!best) return Log("cov: beside %s: no path node within 200 uu of its height", t), true;
        const FVector nl = ActorLocation(best);
        const float h = Dist2D(nl, at);
        FVector to{at.X + (h > 1.f ? (nl.X - at.X) / h * dd : dd), at.Y + (h > 1.f ? (nl.Y - at.Y) / h * dd : 0.f), at.Z + 50.f};
        // The trace is logged only: Actor.Trace hits no world geometry here either ("Trace hit nothing" across open floors),
        // so no spot is refused on it. Beside the item at its height + 50 the player lands on whatever is under it.
        const int fl = floorUnder(p.pawn, to);
        Log("cov: CHEAT beside %s: teleport to %s (%s; its node %s %.0f uu off) -> %d", t, V3(to).c_str(),
            fl == 1 ? "trace: floor" : "trace: nothing (not trusted)", ObjectName(best).c_str(), bd, MoveActorTo(p.pawn, to));
        if (p.controller) {  // face it
            const float yaw = atan2f(at.Y - to.Y, at.X - to.X) / kU2R;
            SetActorRotation(p.controller, FRotator{-2000, static_cast<int32_t>(yaw), 0});
        }
        return true;
    }
    // !ap nodegoto <x> <y> <z> [min] [max]: onto the nearest plain PathNode to that point, min..max uu off it (CHEAT, staging),
    // that has a floor under it (a trace 250 uu down hits). Round 21: g1 put at a raw point on WelcomeBack fell out of the
    // world, and the FFA rows there were never run.
    if (strncmp(a, "nodegoto ", 9) == 0) {
        FVector at{};
        float mn = 0.f, mx = 1500.f;
        const int got = sscanf_s(a + 9, "%f %f %f %f %f", &at.X, &at.Y, &at.Z, &mn, &mx);
        LocalPlayer p = ReadLocalPlayer();
        if (got < 3 || !p.pawn) return Log("cov: nodegoto: bad point or no pawn"), true;
        const std::string pre = CurrentMapName() + ".";
        void* best = nullptr;
        float bd = 1e9f;
        int noFloor = 0;
        for (void* n : FindObjectsOfClass("PathNode", "", 20000)) {
            if (ObjectPath(n).compare(0, pre.size(), pre) != 0 || ClassName(n) != "PathNode") continue;
            const FVector l = ActorLocation(n);
            const float d = Dist(l, at);
            if (d < mn || d > mx || d >= bd || fabsf(l.Z - at.Z) > 300.f) continue;
            // Plain PathNodes are on walkable floor (the round 21 fall was a raw point, not a node); the trace finds no world
            // geometry (round 22: nothing under all 24 WelcomeBack nodes), so it only counts.
            if (floorUnder(p.pawn, l) == 0) ++noFloor;
            best = n, bd = d;
        }
        if (!best) return Log("cov: nodegoto (%.0f, %.0f, %.0f): no path node with a floor within %.0f-%.0f uu (%d without)", at.X, at.Y,
                              at.Z, mn, mx, noFloor), true;
        FVector to = ActorLocation(best);
        to.Z += 40.f;
        Log("cov: CHEAT nodegoto: teleport to %s (%s, %.0f uu from the point; trace found no floor under %d nodes) -> %d", V3(to).c_str(),
            ObjectName(best).c_str(), bd, noFloor, MoveActorTo(p.pawn, to));
        return true;
    }
    if (strncmp(a, "dart ", 5) == 0) {  // !ap dart <target>: a real hack: Hack Tool dart + timed presses (bot on or off)
        LocalPlayer p = ReadLocalPlayer();
        void* tg = CovTarget(a + 5);
        Log("cov: dart %s -> %d", tg ? ObjectPath(tg).c_str() : a + 5, tg && p.pawn && StartDartHack(p, tg));
        return true;
    }
    if (strncmp(a, "spawnsight ", 11) == 0) {  // !ap spawnsight <Class> <x> <y> <z>: a test enemy on a path node 300-600 uu
        // from that spot, in clear sight of it (12-25 23:20: an enemy staged straight ahead stood behind a wall or a
        // Vita-Chamber's glass, and every cast hit that instead). Host: replicated; TEST.
        char c[64] = {};
        FVector from{};
        if (sscanf_s(a + 11, "%63s %f %f %f", c, 64u, &from.X, &from.Y, &from.Z) != 4) return Log("cov: spawnsight: usage"), true;
        LocalPlayer q = ReadLocalPlayer();
        q.location = FVector{from.X, from.Y, from.Z + 30.f};
        const std::string pre = CurrentMapName() + ".";
        void* best = nullptr;
        void* nearest = nullptr;
        float bs = 1e9f, bn = 1e9f;
        int nodes = 0, inRange = 0, traced = 0, los = -9;
        for (void* n : FindObjectsOfClassFresh("NavigationPoint", "", 40000)) {
            // PlayerPathNodes too: RedLight's start has no PathNode within 1500 uu, and the 300 uu fallback spot had no floor
            // (12-26 15:52: every test splicer there read health 0 before the first shot: RivetGun NO-DAMAGE, Swarm 0 on all).
            if (ObjectPath(n).compare(0, pre.size(), pre) != 0 || (ClassName(n) != "PathNode" && ClassName(n) != "PlayerPathNode")) continue;
            ++nodes;
            const FVector l = ActorLocation(n);
            const float d = Dist(l, from);
            if (d < 250.f || d > 1500.f || fabsf(l.Z - from.Z) > 200.f) continue;  // 1500: RedLight's start had none in 800
            ++inRange;
            const float score = fabsf(d - 420.f);
            if (score < bn) bn = score, nearest = n;
            if (score >= bs) continue;
            ++traced;
            los = HasLineOfSight(q, FVector{l.X, l.Y, l.Z + 30.f});
            if (los != 1) continue;
            best = n, bs = score;
        }
        const bool sight = best != nullptr;
        if (!best) best = nearest;
        FVector at{};
        if (!best) {  // no floor node near: 300 uu off along X, if a trace there is clear (else -X, +Y, -Y)
            const FVector offs[4] = {{300.f, 0.f, 0.f}, {-300.f, 0.f, 0.f}, {0.f, 300.f, 0.f}, {0.f, -300.f, 0.f}};
            at = FVector{from.X + 300.f, from.Y, from.Z + 20.f};
            for (const FVector& o : offs) {
                const FVector t{from.X + o.X, from.Y + o.Y, from.Z + 20.f};
                if (HasLineOfSight(q, t) == 1) { at = t; break; }
            }
            Log("cov: spawnsight %s: no path node 250-1500 uu from %s (%d nodes): 300 uu off at %s", c, V3(from).c_str(), nodes, V3(at).c_str());
        }
        if (best && !sight) Log("cov: spawnsight: none of %d nodes in range in sight (%d traced, last trace %d): the nearest one", inRange, traced, los);
        if (best) at = ActorLocation(best), at.Z += 20.f;
        void* cls = mi::FindClassByName(c);
        void* e = cls ? mi::SpawnAiAt(cls, at, 0) : nullptr;
        Log("cov: spawnat %s %s (in sight of %s%s) -> %s", c, V3(at).c_str(), V3(from).c_str(), sight ? "" : ": NOT checked", e ? ObjectPath(e).c_str() : "failed");
        if (e) WatchEvents(e);  // its last events for "!ap evdump" (RedLight: test splicers dead with no TakeDamage)
        return true;
    }
    if (strncmp(a, "spawnat ", 8) == 0) {  // !ap spawnat <Class> <x> <y> <z>: a test enemy there (host: replicated; TEST)
        char c[64] = {};
        FVector at{};
        if (sscanf_s(a + 8, "%63s %f %f %f", c, 64u, &at.X, &at.Y, &at.Z) != 4) return Log("cov: spawnat: usage"), true;
        void* cls = mi::FindClassByName(c);
        void* e = cls ? mi::SpawnAiAt(cls, at, 0) : nullptr;
        Log("cov: spawnat %s %s -> %s", c, V3(at).c_str(), e ? ObjectPath(e).c_str() : "failed");
        return true;
    }
    if (strncmp(a, "kill ", 5) == 0) {  // !ap kill <enemy>: its own death code here (host: the replicas follow; TEST)
        void* tg = CovTarget(a + 5);
        if (tg && IsA(tg, "Pawn")) KillEnemyLocally(tg);
        Log("cov: CHEAT kill %s -> health %.1f", tg ? ObjectPath(tg).c_str() : a + 5, tg ? EnemyHealth(tg) : -1.f);
        return true;
    }
    if (strncmp(a, "use ", 4) == 0) {  // !ap use <actor>: face it and pc.DispatchOnUsedEvents(it) (what the use key ends in)
        LocalPlayer p = ReadLocalPlayer();
        void* tg = CovTarget(a + 4);
        if (!tg || !p.controller || FunctionParmsSize(p.controller, L"DispatchOnUsedEvents") != 4) return Log("cov: use %s: not found", a + 4), true;
        // Not usable (a door: "Failed to find function OnUsed", an engine fatal caught at Ghetto 21:43)
        if (!FindFunctionObject(tg, L"OnUsed")) return Log("cov: use %s: no OnUsed (not usable)", ObjectPath(tg).c_str()), true;
        Face(p, ActorLocation(tg), true);
        Log("cov: use %s (%s, %.0f uu) -> %d", ObjectPath(tg).c_str(), ClassName(tg).c_str(), Dist(ActorLocation(tg), p.location),
            CallFunction(p.controller, L"DispatchOnUsedEvents", &tg, 4));
        return true;
    }
    // !ap ammo <AmmoClassName>: pick that ammo the game's way (ShockPlayer.EquipAmmoByClassName, what the ammo
    // selection uses), then log the held weapon's selection (TEST: the special ammo rows need a real shot).
    if (strncmp(a, "ammo ", 5) == 0) {
        LocalPlayer p = ReadLocalPlayer();
        if (!p.pawn) return true;
        static wchar_t buf[64];
        MultiByteToWideChar(CP_ACP, 0, a + 5, -1, buf, 64);
        struct { wchar_t* data; int32_t num, max; } str{buf, static_cast<int32_t>(wcslen(buf) + 1), static_cast<int32_t>(wcslen(buf) + 1)};
        const int size = FunctionParmsSize(p.pawn, L"EquipAmmoByClassName");
        uint8_t parms[32] = {};
        memcpy(parms, &str, sizeof(str));
        if (size == 8) {  // (name ClassName): an FName
            FNameValue nv;
            memset(parms, 0, sizeof(parms));
            if (LookupName(a + 5, nv)) memcpy(parms, &nv, sizeof(nv));
        }
        const bool ok = size >= 8 && size <= 32 && CallFunction(p.pawn, L"EquipAmmoByClassName", parms, static_cast<size_t>(size));
        void* w = GetObjectProp(p.pawn, "CrtWeapon");
        void* cur = w ? GetObjectProp(w, "CurrentAmmoSelection") : nullptr;
        void* pend = w ? GetObjectProp(w, "PendingAmmoSelection") : nullptr;
        Log("cov: TEST ammo %s: EquipAmmoByClassName (parms %d) -> %d; %s current %s pending %s", a + 5, size, ok,
            w ? ObjectName(w).c_str() : "(no weapon)", cur ? ObjectName(cur).c_str() : "None", pend ? ObjectName(pend).c_str() : "None");
        return true;
    }
    if (strncmp(a, "wield ", 6) == 0) {
        LocalPlayer p = ReadLocalPlayer();
        void* w = p.pawn ? OwnWeapon(p.pawn, a + 6) : nullptr;
        Log("cov: wield %s -> %d", w ? ObjectName(w).c_str() : a + 6, w && SelectWeapon(p, w));
        return true;
    }
    if (strncmp(a, "shoot ", 6) == 0 || strncmp(a, "castp ", 6) == 0) {
        char x[64] = {}, t[96] = {};
        float s = 0.f;
        float az = 0.f;
        sscanf_s(a + 6, "%63s %95s %f %f", x, 64u, t, 96u, &s, &az);
        LocalPlayer p = ReadLocalPlayer();
        if (g_cov.shooting && p.pawn) CallFunction(p.pawn, L"CeaseFiring"), g_firing = false;
        g_cov = {};
        g_cov.shooting = a[0] == 's';
        g_cov.casting = !g_cov.shooting;
        (g_cov.shooting ? g_cov.weapon : g_cov.plasmid) = x;
        g_cov.target = t;
        g_cov.aimZ = az;
        g_cov.until = g_now + (s > 0.f ? s : (g_cov.shooting ? 1.5f : 2.f)) + 1.5f;  // + time to switch
        void* tg = CovTarget(t);
        float h = -1.f;
        if (tg) ReadProp(tg, "Health", h);
        Log("cov: %s %s at %s (%s, health %.1f)", g_cov.shooting ? "shoot" : "castp", x, t, tg ? ObjectPath(tg).c_str() : "not found", h);
        return true;
    }
    return false;
}
bool AutopilotCommand(const char* line) {
    if (strncmp(line, "ap ", 3) != 0 && strcmp(line, "ap") != 0) return false;
    const char* a = line[2] ? line + 3 : "status";
    if (CovCommand(a)) return true;
    if (strcmp(a, "questscript") == 0) {  // !ap questscript: CHEAT run the script that completes this copy's active quest
        LocalPlayer p = ReadLocalPlayer();
        void* q = p.pawn ? ActiveQuestHere(GetObjectProp(p.pawn, "QuestManager")) : nullptr;
        Log("ap: questscript %s -> %d", q ? ObjectName(q).c_str() : "(no active quest)",
            q ? RunQuestCompletingScript(q, "test command") : 0);
        return true;
    }
    if (strcmp(a, "takeall") == 0) {  // !ap takeall: "take all" on the open loot screen, as a player would (bot off too)
        LocalPlayer p = ReadLocalPlayer();
        void* c = nullptr;
        if (p.pawn && FunctionParmsSize(p.pawn, L"GetCurrentContainer") == 4) CallFunction(p.pawn, L"GetCurrentContainer", &c, 4);
        const bool all = c && p.controller && CallFunction(p.controller, L"CollectAllContainerItems", nullptr, 0);
        const bool closed = c && p.controller && CallFunction(p.controller, L"CloseContainer", nullptr, 0);
        Log("ap: takeall: container %s: CollectAllContainerItems -> %d, CloseContainer -> %d", c ? "open" : "none", all, closed);
        return true;
    }
    if (strncmp(a, "lastgoal ", 9) == 0) {  // !ap lastgoal x y z: where explore starts (after a restart mid-level)
        FVector v{};
        if (sscanf_s(a + 9, "%f %f %f", &v.X, &v.Y, &v.Z) == 3) g_lastGoal = v, g_lastGoalValid = true, g_exploreTo = nullptr;
        Log("ap: last objective set to %s", V3(g_lastGoal).c_str());
        return true;
    }
    if (strcmp(a, "enemies") == 0) {  // !ap enemies: AIs within 2500 uu and why each is (not) a target
        LocalPlayer p = ReadLocalPlayer();
        for (void* e : FindObjectsOfClass("BaseShockAI", "", 2000)) {
            const float d = Dist(ActorLocation(e), p.location);
            if (d > 2500.f) continue;
            float h = -1.f;
            ReadProp(e, "Health", h);
            Log("apenemy: %s %s d %.0f hp %.0f live %d hidden %d target %d", ObjectPath(e).c_str(), ClassName(e).c_str(), d, h, ActorLive(e),
                GetBoolProp(e, "bHidden"), IsLiveEnemy(e));
        }
        return true;
    }
    if (strcmp(a, "god off") == 0 || strcmp(a, "god on") == 0) {
        g_godWanted = a[4] == 'o' && a[5] == 'n';
        Log("ap: god mode wanted %d (TEST)", g_godWanted);
        return true;
    }
    if (strcmp(a, "questacts") == 0) {  // !ap questacts: every quest action on this map with its script and trigger
        const std::string pre = MapPre();
        for (const char* cls : {"ActionInitiateQuest", "ActionCompleteQuest", "ActionCompleteQuestObjective", "ActionReplaceQuest",
                                "ActionChangeQuestArrowActor"}) {
            for (void* x : FindObjectsOfClass(cls, "", 400)) {
                if (ObjectPath(x).compare(0, pre.size(), pre) != 0 || ClassName(x) != cls) continue;
                FNameValue n{}, r{};
                ReadProp(x, "QuestName", n);
                const bool rep = ReadProp(x, "ReplacementQuestName", r);
                void* sc = GetObjectProp(x, "parentScript");
                void* mc = sc ? GetObjectProp(sc, "scriptMessageClass") : nullptr;
                std::string tb;
                for (auto& t : sc ? NameArray(sc, "TriggeredBy") : std::vector<std::string>()) tb += t + " ";
                Log("apact: %s %s%s%s in %s '%s' on %s by [%s] at %s", cls, NameEntryText(n).c_str(), rep ? " -> " : "",
                    rep ? NameEntryText(r).c_str() : "", sc ? ObjectName(sc).c_str() : "-", ScriptLabel(sc).c_str(),
                    mc ? ObjectName(mc).c_str() : "-", tb.c_str(), sc ? V3(ActorLocation(sc)).c_str() : "-");
            }
        }
        return true;
    }
    if (strcmp(a, "questgoals") == 0) {  // !ap questgoals: the script targets of every quest on this map
        for (void* q : FindObjectsOfClass("Quest", "", 200)) {
            if (ObjectPath(q).compare(0, g_map.size() + 1, g_map + ".") != 0) continue;
            FNameValue pn{};
            const std::string parent = ReadProp(q, "ParentName", pn) ? NameEntryText(pn) : "";
            auto v = ResolveQuestTargets(ObjectName(q), parent);
            Log("apquest: %s parent %s completed %d active %d: %u targets", ObjectName(q).c_str(), parent.empty() ? "-" : parent.c_str(),
                GetBoolProp(q, "Completed"), GetBoolProp(q, "Active"), static_cast<unsigned>(v.size()));
            for (size_t i = 0; i < v.size() && i < 12; ++i)
                Log("apquest:   %s at %s: %s", v[i].actor ? ObjectPath(v[i].actor).c_str() : "(place)", V3(v[i].loc).c_str(), v[i].why.c_str());
        }
        return true;
    }
    if (strcmp(a, "stress on") == 0 || strcmp(a, "stress off") == 0) {
        g_stress = a[8] == 'n';
        g_wantAccel = false;
        g_planAt = -1e9f;
        Log("ap: TEST stress mode %s: leash, snaps to the host, route/unstuck teleports, fall rescue and move-aside %s", g_stress ? "ON" : "off",
            g_stress ? "OFF" : "back on");
        return true;
    }
    if (strncmp(a, "patrol ", 7) == 0) {  // !ap patrol x y z x y z
        FVector u{}, v{};
        if (sscanf_s(a + 7, "%f %f %f %f %f %f", &u.X, &u.Y, &u.Z, &v.X, &v.Y, &v.Z) == 6) g_patrol[0] = u, g_patrol[1] = v, g_patrolSet = true, g_patrolIdx = 0;
        Log("ap: patrol %s <-> %s", V3(g_patrol[0]).c_str(), V3(g_patrol[1]).c_str());
        return true;
    }
    if (strncmp(a, "area ", 5) == 0) {  // !ap area <k> <n> [go]: patrol area k of n (stress test); go = one TEST SETUP teleport there
        int k = 0, n = 1;
        char go[8] = {};
        sscanf_s(a + 5, "%d %d %7s", &k, &n, go, 8u);
        LocalPlayer p = ReadLocalPlayer();
        if (p.pawn && CurrentMapName() != g_map) ResetForMap(p);
        FVector u{}, v{};
        if (!p.pawn || !PickStressArea(p, k, n, u, v)) return Log("ap: area %d of %d: none", k, n), true;
        g_patrol[0] = u, g_patrol[1] = v, g_patrolSet = true, g_patrolIdx = 1;
        Log("ap: area %d of %d: patrol %s <-> %s (%.0f uu from me)", k, n, V3(u).c_str(), V3(v).c_str(), Dist(u, p.location));
        if (!strcmp(go, "go"))
            Log("ap: TEST SETUP teleport to my stress area -> %d", MoveActorTo(p.pawn, FVector{u.X, u.Y, u.Z + 60.f}, true));
        return true;
    }
    if (strncmp(a, "spawnnear ", 10) == 0) {  // !ap spawnnear <player id> <Class> [n]: host test spawn at nav nodes 350-1000 uu from that player
        int id = 0, n = 1;
        char cls[64] = {};
        sscanf_s(a + 10, "%d %63s %d", &id, cls, 64u, &n);
        LocalPlayer me = ReadLocalPlayer();
        if (me.pawn && CurrentMapName() != g_map) ResetForMap(me);
        FVector at = me.location;
        bool found = id == LocalPlayerId();
        for (const PlayerState& r : RemotePlayers())
            if (r.id == id && r.map == CurrentMapName()) at = r.location, found = true;
        void* c = FindLoadedClass(cls);
        if (!found || !c) return Log("ap: spawnnear: player %d %s, class %s %s", id, found ? "here" : "not here", cls, c ? "loaded" : "not loaded"), true;
        int made = 0;
        std::vector<int> cand = NearestNodes(at, 60, 1000.f, 250.f);
        static unsigned rot = 0;
        for (size_t i = 0; i < cand.size() && made < n; ++i) {
            const Node& nd = g_nodes[cand[(i + rot) % cand.size()]];
            if (Dist(nd.p, at) < 350.f) continue;
            void* e = SpawnActorOfClass(c, FVector{nd.p.X, nd.p.Y, nd.p.Z + 40.f}, FRotator{0, 0, 0});
            if (!e) continue;
            if (IsA(e, "Pawn") && !GetObjectProp(e, "Mesh"))
                if (void* m = FallbackSplicerMesh()) SetPuppetMesh(e, m);
            ++made;
            Log("ap: TEST spawnnear player %d: %s at %s (%.0f uu from them)", id, ObjectPath(e).c_str(), V3(nd.p).c_str(), Dist(nd.p, at));
        }
        rot += 7;
        Log("ap: spawnnear player %d: %d of %d %s", id, made, n, cls);
        return true;
    }
    if (strcmp(a, "closemenu") == 0) {
        MenuTick(ReadLocalPlayer(), true);
        return true;
    }
    if (strcmp(a, "on") == 0) g_on = true, g_map.clear();
    else if (strcmp(a, "off") == 0) {
        g_on = false;
        g_wantAccel = false;
        if (g_firing) CallFunction(ReadLocalPlayer().pawn, L"CeaseFiring"), g_firing = false;
    } else if (strcmp(a, "gate on") == 0) g_gateTest = true, Log("ap: GATE TEST on: this copy completes the quest gates itself");
    else if (strcmp(a, "gate off") == 0) g_gateTest = false, Log("ap: gate test off");
    else if (strcmp(a, "lead") == 0) g_leader = true;
    else if (strcmp(a, "follow") == 0) g_leader = false;
    else if (strncmp(a, "fire ", 5) == 0) {  // !ap fire <alt 0|1> <object name>: face it (with pitch) and BeginFiring
        int alt = 0;
        char nm[96] = {};
        sscanf_s(a + 5, "%d %95s", &alt, nm, 96u);
        LocalPlayer p = ReadLocalPlayer();
        void* t = nullptr;
        for (void* o : FindObjectsOfClass("Actor", nm, 4)) if (ObjectName(o) == nm) t = o;
        if (t && p.pawn) Face(p, ActorLocation(t), true);
        uint8_t parms[4] = {static_cast<uint8_t>(alt ? 1 : 0)};
        const int size = p.pawn ? FunctionParmsSize(p.pawn, L"BeginFiring") : -1;
        const bool ok = size == 4 && CallFunction(p.pawn, L"BeginFiring", parms, 4);
        if (ok) g_firing = true, g_fireUntil = g_now + 2.f;
        Log("ap: fire alt %d at %s -> %d (parms %d)", alt, t ? ObjectPath(t).c_str() : "(none)", ok, size);
        return true;
    }
    else if (strcmp(a, "kit") == 0) {  // !ap kit: what a player has by Ghetto (after an "open" skip; test cheat)
        LocalPlayer p = ReadLocalPlayer();
        if (!p.pawn) return true;
        for (const char* pl : {"ElectroBoltBasicPlasmid", "IncinerationBasicPlasmid", "TelekinesisBasicPlasmid"}) {
            FNameValue nv;
            uint8_t parms[12] = {};
            if (!LookupName(pl, nv)) continue;
            memcpy(parms, &nv, sizeof(nv));
            parms[8] = 1;
            Log("ap: kit: TestAddAvailablePlasmid(%s) -> %d", pl, CallFunction(p.pawn, L"TestAddAvailablePlasmid", parms, 12));
        }
        int slot = 0;
        for (const char* pl : {"ElectroBoltBasicPlasmid", "IncinerationBasicPlasmid"}) {
            FNameValue nv;
            uint8_t parms[16] = {};
            if (!LookupName(pl, nv)) continue;
            memcpy(parms, &nv, sizeof(nv));
            memcpy(parms + 8, &slot, 4);
            ++slot;
            Log("ap: kit: TestEquipPlasmid(%s) -> %d", pl, CallFunction(p.pawn, L"TestEquipPlasmid", parms, FunctionParmsSize(p.pawn, L"TestEquipPlasmid")));
        }
        // GiveWeapon(string WeaponName): parms are one FString {data, count incl. 0, max}; weaponClass is a local.
        static wchar_t names[2][32] = {L"Weapons.PlayerRivetGun", L"Weapons.PlayerDrill"};
        for (auto& w : names) {
            struct { wchar_t* data; int32_t num, max; } str{w, static_cast<int32_t>(wcslen(w) + 1), static_cast<int32_t>(wcslen(w) + 1)};
            uint8_t parms[24] = {};
            memcpy(parms, &str, sizeof(str));
            const int size = FunctionParmsSize(p.pawn, L"GiveWeapon");
            Log("ap: kit: GiveWeapon(%ls) -> %d (parms %d)", w, size > 0 && size <= 24 && CallFunction(p.pawn, L"GiveWeapon", parms, static_cast<size_t>(size)), size);
        }
        return true;
    }
    else if (strcmp(a, "goal") == 0) {
        LocalPlayer p = ReadLocalPlayer();
        Goal g = ReadGoal(p);
        void* qm = p.pawn ? GetObjectProp(p.pawn, "QuestManager") : nullptr;
        void* q = qm ? GetObjectProp(qm, "ActiveQuest") : nullptr;
        Log("ap: goal %s %s, GPSDestinationSet %d, quest %s", g.valid ? g.name.c_str() : "(none)", V3(g.loc).c_str(),
            p.pawn ? GetBoolProp(p.pawn, "GPSDestinationSet") : -9, q ? ObjectPath(q).c_str() : "(none)");
        return true;
    }
    if (strncmp(a, "setbool ", 8) == 0) {  // !ap setbool <object name> <prop> <0|1> (unstick; log it as a CHEAT)
        char obj[96] = {}, pr[64] = {};
        int v = 0;
        sscanf_s(a + 8, "%95s %63s %d", obj, 96u, pr, 64u, &v);
        auto o = FindObjectsOfClass("Object", obj, 1);
        Log("ap: setbool %s.%s = %d -> %d", o.empty() ? obj : ObjectPath(o[0]).c_str(), pr, v, !o.empty() && SetBoolProp(o[0], pr, v != 0));
        return true;
    }
    if (strncmp(a, "bools ", 6) == 0) {  // !ap bools <object name> <prop> [prop...]: BoolProperty values (masked)
        char obj[96] = {};
        int n = 0;
        sscanf_s(a + 6, "%95s%n", obj, 96u, &n);
        // "=Name": that exact object name (a plain name matches any name containing it: PlayerBlockingVolume1 found 15)
        std::vector<void*> v;
        if (obj[0] == '=') {
            for (void* o : FindObjectsOfClass("Object", obj + 1, 4000))
                if (ObjectName(o) == obj + 1) { v.push_back(o); break; }
        } else {
            v = FindObjectsOfClass("Object", obj, 1);
        }
        if (v.empty()) return Log("ap: bools: no %s", obj), true;
        std::string out;
        char pr[64];
        for (const char* q = a + 6 + n; sscanf_s(q, "%63s%n", pr, 64u, &n) == 1; q += n)
            out += std::string(" ") + pr + "=" + std::to_string(GetBoolProp(v[0], pr));
        Log("ap: bools %s:%s", ObjectPath(v[0]).c_str(), out.c_str());
        return true;
    }
    if (strncmp(a, "call1 ", 6) == 0) {  // !ap call1 <pawn|pc> <Function> <object name>: call with the object as the first parameter
        char who[96] = {}, fn[64] = {}, obj[96] = {};
        sscanf_s(a + 6, "%95s %63s %95s", who, 96u, fn, 64u, obj, 96u);
        LocalPlayer p = ReadLocalPlayer();
        void* self = !strcmp(who, "pc") ? p.controller : p.pawn;
        if (strcmp(who, "pc") != 0 && strcmp(who, "pawn") != 0) {  // any object by exact name (tests)
            self = nullptr;
            for (void* o : FindObjectsOfClass("Object", who, 8)) if (ObjectName(o) == who) self = o;
            if (!self) return Log("ap: call1: no object %s", who), true;
        }
        std::vector<void*> v;
        for (void* o : FindObjectsOfClass("Object", obj, 16)) if (ObjectName(o) == obj) { v.push_back(o); break; }
        std::wstring w(fn, fn + strlen(fn));
        const int size = FunctionParmsSize(self, w.c_str());
        uint8_t parms[128] = {};
        if (!v.empty()) *reinterpret_cast<void**>(parms) = v[0];
        const bool ok = size >= 4 && size <= 128 && CallFunction(self, w.c_str(), parms, size);
        Log("ap: call1 %s.%s(%s) parms %d -> %d, ret dword %08x", who, fn, v.empty() ? "-" : ObjectPath(v[0]).c_str(), size, ok,
            size >= 8 ? *reinterpret_cast<unsigned*>(parms + 4) : 0u);
        return true;
    }
    if (strcmp(a, "save") == 0 || strcmp(a, "save raw") == 0) {  // !ap save [raw]: save now, ignoring the gate (testing)
        LocalPlayer p = ReadLocalPlayer();
        const char* why = "ok";
        const bool allowed = GameSaveAllowed(&why);
        if (strcmp(a, "save") != 0) SanitizeDanglingRefs(CurrentMapName().c_str());
        const bool ok = strcmp(a, "save") == 0 ? SaveWithoutPuppets(p.controller) : CallFunction(p.controller, L"QuickSave");
        Log("ap: test save%s (gate would say: %s) -> %d", strcmp(a, "save") == 0 ? " without puppets" : " with puppets",
            allowed ? "allowed" : why, ok);
        return true;
    }
    if (strncmp(a, "novita", 6) == 0) {  // !ap novita [0|1]: TEST, every Vita-Chamber unusable (no-chamber death path)
        g_vitaOffTest = a[6] ? atoi(a + 7) != 0 : true;
        Log("ap: TEST Vita-Chambers disabled %d", g_vitaOffTest);
        return true;
    }
    if (strcmp(a, "vitatest") == 0) {  // !ap vitatest: GetClosestStation(me) through the native, as the respawn calls it
        LocalPlayer me = ReadLocalPlayer();
        auto v = FindObjectsOfClass("BaseResurrectionStation", "", 64);
        void* st = nullptr;
        for (void* x : v)
            if (ObjectPath(x).compare(0, g_map.size() + 1, g_map + ".") == 0) st = x;
        uint8_t parms[8] = {};
        memcpy(parms, &me.pawn, 4);
        const bool ok = st && me.pawn && CallFunction(st, L"GetClosestStation", parms, sizeof(parms));
        void* r = *reinterpret_cast<void**>(parms + 4);
        Log("ap: vitatest: GetClosestStation(me at %s) -> %d: %s at %s", V3(me.location).c_str(), ok, r ? ObjectPath(r).c_str() : "-",
            r ? V3(ActorLocation(r)).c_str() : "-");
        return true;
    }
    if (strcmp(a, "endwait") == 0) {  // !ap endwait: end this player's no-chamber spectator wait (test)
        DebugEndNoChamberWait();
        return true;
    }
    if (strcmp(a, "die") == 0) {  // !ap die: a lethal enemy hit on the local player (Vita-Chamber tests)
        DebugKillLocalPlayer();
        return true;
    }
    if (strncmp(a, "zonecount ", 10) == 0) {  // !ap zonecount <zone>: SpawningManager.GetNumAIsInSpawnZone(Aggressor, zone, hostile 0/1)
        char zn[96] = {};
        int fac = -1;
        sscanf_s(a + 10, "%95s %d", zn, 96u, &fac);
        if (fac >= 0)  // [faction]: set every player body's ShockPawn.Faction first (test); -2: dump the zone
            for (void* b : FindObjectsOfClass("BaseShockAI", "", 2000)) {
                if (PuppetOwnerOf(b) < 0) continue;
                const int off = CheckedPropOffset(b, "Faction", "ByteProperty", 1);
                if (off >= 0) {
                    uint8_t& f = *(static_cast<uint8_t*>(b) + off);
                    Log("ap: zonecount: body %s Faction %d -> %d", ObjectPath(b).c_str(), f, fac);
                    f = static_cast<uint8_t>(fac);
                } else Log("ap: zonecount: body %s has no byte Faction", ObjectPath(b).c_str());
            }
        void* mgr = nullptr;
        for (void* m : FindObjectsOfClass("SpawningManager", "", 8))
            if (ObjectPath(m).compare(0, g_map.size() + 1, g_map + ".") == 0) mgr = m;
        void* cls = nullptr;
        for (void* c : FindObjectsOfClass("Class", "Aggressor", 64))
            if (ObjectPath(c) == "ShockAI.Aggressor") cls = c;
        FNameValue nv{};
        if (!mgr || !cls || !LookupName(zn, nv)) return Log("ap: zonecount: manager %p class %p name %s", mgr, cls, zn), true;
        {
            uint8_t zp[12] = {};
            memcpy(zp, &nv, sizeof(nv));
            void* zone = CallFunction(mgr, L"GetSpawnZoneByName", zp, sizeof(zp)) ? *reinterpret_cast<void**>(zp + 8) : nullptr;
            Log("ap: zonecount: zone %s = %s (%s)", zn, zone ? ObjectPath(zone).c_str() : "-", zone ? ClassName(zone).c_str() : "-");
            if (zone && fac == -2)
                for (auto& d : DescribeProperties(zone, "")) Log("ap: zonecount: %s", d.c_str());
        }
        for (int hostile = 0; hostile < 2; ++hostile) {
            uint8_t parms[20] = {};
            memcpy(parms, &cls, 4);
            memcpy(parms + 4, &nv, sizeof(nv));
            parms[12] = static_cast<uint8_t>(hostile);
            const bool ok = CallFunction(mgr, L"GetNumAIsInSpawnZone", parms, sizeof(parms));
            Log("ap: zonecount %s hostile-only %d: %d (call %d)", zn, hostile, *reinterpret_cast<int32_t*>(parms + 16), ok);
        }
        return true;
    }
    if (strncmp(a, "killseq ", 8) == 0) {  // !ap killseq <enemy name>: the host's guest-kill sequence (testing)
        auto v = FindObjectsOfClass("BaseShockAI", a + 8, 1);
        if (!v.empty()) DebugKillSequence(v[0]);
        else Log("ap: killseq: no %s", a + 8);
        return true;
    }
    if (strncmp(a, "ventharvest ", 12) == 0) {  // !ap ventharvest on|off: harvest, not rescue, at the vent prompt (TEST)
        g_ventHarvest = strcmp(a + 12, "on") == 0;
        Log("ap: TEST vent choice: %s", g_ventHarvest ? "Harvest" : "Rescue");
        return true;
    }
    if (strncmp(a, "sisterchoice ", 13) == 0) {  // !ap sisterchoice <Adopt|Harvest|Rescue>: the prompt's button (TEST)
        LocalPlayer p = ReadLocalPlayer();
        const char* c = a + 13;
        if (strcmp(c, "Rescue") == 0 || strcmp(c, "VentHarvest") == 0) {
            void* vent = nullptr;
            float bd = 1e12f;
            for (void* v : FindObjectsOfClass("GathererVent", "", 64)) {
                if (!ActorLive(v)) continue;
                const float d = Dist(ActorLocation(v), p.location);
                if (d < bd) bd = d, vent = v;
            }
            const bool harvest = strcmp(c, "VentHarvest") == 0;
            Log("ap: TEST sisterchoice %s at %s (%.0f uu) -> %d", c, vent ? ObjectPath(vent).c_str() : "(no vent)", bd,
                vent && p.pawn && CallFunction(p.pawn, harvest ? L"LastChanceHarvestGatherer" : L"RescueGatherer", &vent, 4));
        } else {
            std::wstring w(c, c + strlen(c));
            Log("ap: TEST sisterchoice %s -> %d", c, p.controller && CallFunction(p.controller, w.c_str()));
        }
        return true;
    }
    if (strncmp(a, "deploy", 6) == 0) {  // !ap deploy: send the adopted Little Sister to the nearest ADAM corpse
        LocalPlayer p = ReadLocalPlayer();
        Log("ap: deploy -> %d", DeployToNearestBooty(p, 100000.f));
        return true;
    }
    if (strncmp(a, "actions ", 8) == 0) {  // !ap actions <ScriptN>: every action object inside that script (nested too)
        char sc[96] = {};
        sscanf_s(a + 8, "%95s", sc, 96u);
        const std::string pre = g_map + "." + sc + ".";
        int n = 0;
        for (void* o : FindObjectsOfClass("Action", "", 200000)) {
            const std::string path = ObjectPath(o);
            void* ps = GetObjectProp(o, "parentScript");  // a level's actions sit outside their script (Eden Script409)
            if (path.compare(0, pre.size(), pre) != 0 && !(ps && ObjectName(ps) == sc)) continue;
            std::string extra;
            FNameValue qn{};
            if (ReadProp(o, "QuestName", qn)) extra += " quest " + NameEntryText(qn);
            if (GetBoolProp(o, "bIsEnabled") == 0) extra += " (off)";
            FNameValue t{};
            if ((IsA(o, "ActionExecuteScript") || IsA(o, "ActionBlockingExecuteScript")) && ReadProp(o, "targetScript", t))
                extra += " -> script '" + NameEntryText(t) + "'";
            Log("apactions: %s (%s)%s", path.c_str(), ClassName(o).c_str(), extra.c_str());
            ++n;
        }
        Log("apactions: %d in %s", n, sc);
        return true;
    }
    if (strncmp(a, "viewtrigger ", 12) == 0) {  // !ap viewtrigger <InPlayerViewTriggerN>: "the player looked at it" (CHEAT;
        // check first with !ap actions / !ap callers that its scripts award no achievement, and that no ActionEndGame
        // follows: the game awards ending achievements natively there, 12-24 08:16)
        char who[96] = {};
        sscanf_s(a + 12, "%95s", who, 96u);
        auto v = FindObjectsOfClass("InPlayerViewTrigger", who, 1);
        LocalPlayer me = ReadLocalPlayer();
        if (v.empty() || !me.pawn) return Log("ap: viewtrigger: no %s", who), true;
        uint8_t parms[16] = {};
        memcpy(parms, &me.pawn, 4);
        const int size = FunctionParmsSize(v[0], L"TriggerMessage");
        const bool ok = size >= 0 && size <= 16 && CallFunction(v[0], L"TriggerMessage", parms, static_cast<size_t>(size));
        Log("ap: CHEAT view trigger %s.TriggerMessage(me) size %d -> %d", ObjectPath(v[0]).c_str(), size, ok);
        return true;
    }
    if (strncmp(a, "msgscripts ", 11) == 0) {  // !ap msgscripts <MessageClass> <label>: run the scripts on it (CHEAT; chain-checked)
        char mc[64] = {}, lb[96] = {};
        sscanf_s(a + 11, "%63s %95s", mc, 64u, lb, 96u);
        Log("ap: CHEAT msgscripts %s %s -> %d", mc, lb, RunScriptsOnMessage(mc, lb));
        return true;
    }
    // !ap gardenbuy <PlasmidClass> <ADAM>: buy at the Gatherer's Garden within 300 uu as the gate bot does (test command:
    // the plasmid without the menu, the ADAM, then MessageReceivedInventory through the game's dispatcher), for a second
    // or third buyer of the same plasmid
    // !ap alarm <camera> [script]: a security camera reports me to the level's SecurityManager (NotifySawTarget(camera,
    // my pawn), what the camera does when it sees a player); "script" starts it the way a level script's alarm action
    // does (StartAlarm(camera, my pawn, the manager's bot class, 2)). TEST: the host alarm rows (round 9).
    // !ap useup <ItemClass> [n]: use up n of a carried item (UseUpItem, what a hypo use does to the count), so a pickup of
    // that item is not refused at the carry cap. TEST (the hypo pickup rows, round 9).
    if (strncmp(a, "useup ", 6) == 0) {
        char cn[64] = {};
        int k = 1;
        sscanf_s(a + 6, "%63s %d", cn, 64u, &k);
        LocalPlayer p = ReadLocalPlayer();
        void* cls = FindLoadedClass(cn);
        int before = -1, after = -1;
        uint8_t q[8] = {};
        memcpy(q, &cls, 4);
        if (p.pawn && cls && CallFunction(p.pawn, L"GetNumberOfItems", q, 8)) before = *reinterpret_cast<int32_t*>(q + 4);
        uint8_t parms[8] = {};
        memcpy(parms, &cls, 4);
        memcpy(parms + 4, &k, 4);
        const bool ok = p.pawn && cls && CallFunction(p.pawn, L"UseUpItem", parms, 8);
        memset(q + 4, 0, 4);
        if (p.pawn && cls && CallFunction(p.pawn, L"GetNumberOfItems", q, 8)) after = *reinterpret_cast<int32_t*>(q + 4);
        Log("cov: TEST useup %s x%d -> %d (%d -> %d)", cn, k, ok, before, after);
        return true;
    }
    if (strncmp(a, "alarm ", 6) == 0) {
        char cam[96] = {}, how[16] = {};
        sscanf_s(a + 6, "%95s %15s", cam, 96u, how, 16u);
        LocalPlayer p = ReadLocalPlayer();
        void* c = nullptr;
        for (void* o : FindObjectsOfClass("Actor", cam, 8)) if (ObjectName(o) == cam) c = o;
        void* mgr = nullptr;
        for (void* o : FindObjectsOfClass("SecurityManager", "", 4))
            if (IsA(o, "SecurityManager") && ObjectPath(o).find("Default__") == std::string::npos) mgr = o;
        if (!c || !mgr || !p.pawn) return Log("cov: alarm %s: %s", cam, !c ? "no such camera" : !mgr ? "no security manager" : "no pawn"), true;
        bool ok = false;
        if (strcmp(how, "script") == 0) {
            uint8_t parms[64] = {};
            void* cls = GetObjectProp(mgr, "AlarmBotClass");
            if (!cls) cls = FindLoadedClass(("SecurityBot_" + CurrentMapName()).c_str());  // what the guests' alarms carried
            if (!cls) cls = FindLoadedClass("SecurityBot");
            const int32_t bots = 2;
            memcpy(parms, &c, 4), memcpy(parms + 4, &p.pawn, 4), memcpy(parms + 8, &cls, 4), memcpy(parms + 12, &bots, 4);
            const int size = FunctionParmsSize(mgr, L"StartAlarm");
            ok = size >= 16 && size <= 64 && CallFunction(mgr, L"StartAlarm", parms, static_cast<size_t>(size));
        } else {
            void* parms[2] = {c, p.pawn};
            ok = FunctionParmsSize(mgr, L"NotifySawTarget") == 8 && CallFunction(mgr, L"NotifySawTarget", parms, 8);
        }
        Log("cov: TEST alarm %s by %s on me -> %d (alarm on %d)", ObjectPath(c).c_str(), how[0] ? how : "NotifySawTarget", ok,
            GetBoolProp(mgr, "bIsAlarmOn"));
        return true;
    }
    if (strncmp(a, "gardenbuy ", 10) == 0) {
        char it[96] = {};
        int cost = 0;
        sscanf_s(a + 10, "%95s %d", it, 96u, &cost);
        const LocalPlayer me = ReadLocalPlayer();
        if (!me.pawn) return true;
        if (PlasmidNameCall(me.pawn, L"IsPlasmidAvailable", it)) {
            Log("ap: gardenbuy %s: owned already", it);
            return true;
        }
        Log("ap: gardenbuy %s (%d ADAM) -> %d purchase scripts ran", it, cost, BuyPlasmidAtGarden(me, it, cost));
        return true;
    }
    // !ap runscript <ScriptN>: the script runs in its own state code, as a message would start it (CHEAT; chain-checked).
    // Script.executeFromExec -> GotoState('ExecuteScript') -> executeActions: waits wait and an If takes a branch.
    // Calling each action's latentExecute by hand (now !ap runscripthand) skipped every wait (RedLight Script1128 left
    // DecoDaddy_1 invulnerable) and ran no branch of an If at all (Ghetto Script240 'SpawnDinerBDLS' spawned nothing in
    // rounds 18 and 20: its two actions are an If, whose spawns are nested, and a SetProperty).
    if (strncmp(a, "runscript ", 10) == 0 || strncmp(a, "runscripthand ", 14) == 0) {
        const bool hand = a[9] == 'h';
        const char* nm = a + (hand ? 14 : 10);
        void* sc = nullptr;
        for (void* o : FindObjectsOfClass("Script", nm, 8)) if (ObjectName(o) == nm) sc = o;
        if (sc) NoteMyStoryScript(sc);  // a personal-message script: mirrored (msg 99) as the game's own run would be
        if (!sc) return Log("ap: CHEAT runscript %s -> -2 (no such script)", nm), true;
        if (hand) return Log("ap: CHEAT runscripthand %s -> %d", nm, RunScriptActions(sc)), true;
        if (!ScriptChainSafe(sc)) return Log("ap: CHEAT runscript %s -> -1 (chain check)", nm), true;
        const int busy = GetBoolProp(sc, "bIsExecuting");
        const bool ok = busy != 1 && FunctionParmsSize(sc, L"executeFromExec") == 0 && CallFunction(sc, L"executeFromExec", nullptr, 0);
        Log("ap: CHEAT runscript %s '%s' -> %d (its own state code; executing before %d, now %d)", nm, ScriptLabel(sc).c_str(), ok,
            busy, GetBoolProp(sc, "bIsExecuting"));
        return true;
    }
    if (strncmp(a, "evwatch ", 8) == 0) {  // !ap evwatch <object name>: start keeping its last events (and its controller's)
        char t[96] = {};
        sscanf_s(a + 8, "%95s", t, 96u);
        void* tg = CovTarget(t);
        void* ctl = tg ? GetObjectProp(tg, "Controller") : nullptr;
        if (tg) WatchEvents(tg);
        if (ctl) WatchEvents(ctl);
        Log("cov: evwatch %s -> %d (controller %s)", t, tg ? 1 : 0, ctl ? ObjectPath(ctl).c_str() : "none");
        return true;
    }
    if (strncmp(a, "evdumpo ", 8) == 0) {  // !ap evdumpo <full object path>: the last events of any watched object
        char t[160] = {};
        sscanf_s(a + 8, "%159s", t, 160u);
        void* tg = nullptr;
        const char* dot = strrchr(t, '.');
        for (void* o : FindObjectsOfClass("Object", dot ? dot + 1 : t, 4)) if (ObjectPath(o) == t || !dot) tg = o;
        const std::string evs = tg ? UnwatchEvents(tg) : std::string();
        Log("cov: evdumpo %s:%s", t, evs.empty() ? " none" : evs.c_str());
        return true;
    }
    if (strncmp(a, "evdump ", 7) == 0) {  // !ap evdump <object name>: the last events of a watched test spawn (watch ends)
        char t[96] = {};
        sscanf_s(a + 7, "%95s", t, 96u);
        void* tg = CovTarget(t);
        const std::string evs = tg ? UnwatchEvents(tg) : std::string();
        void* pv = tg ? GetObjectProp(tg, "PhysicsVolume") : nullptr;
        Log("cov: evdump %s (health %.1f, at %s, in %s %s):%s", t, tg ? FloatProp(tg, "Health", -1.f) : -1.f, tg ? V3(ActorLocation(tg)).c_str() : "-",
            pv ? ObjectName(pv).c_str() : "-", pv ? ClassName(pv).c_str() : "", evs.empty() ? " none" : evs.c_str());
        return true;
    }
    if (strncmp(a, "face ", 5) == 0) {  // !ap face <object name>: face it with pitch (no use, no fire; test aid)
        char who[96] = {};
        sscanf_s(a + 5, "%95s", who, 96u);
        auto v = FindObjectsOfClass("Actor", who, 1);
        const LocalPlayer p = ReadLocalPlayer();
        if (v.empty() || !p.controller || !p.pawn) return Log("apface: no actor %s", who), true;
        FVector l = ActorLocation(v[0]);
        l.Z += 20.f;  // her middle, not her feet
        Face(p, l, true);
        Log("apface: %s at %s (%.0f uu)", ObjectPath(v[0]).c_str(), V3(l).c_str(), Dist(l, p.location));
        return true;
    }
    if (strncmp(a, "where ", 6) == 0) {  // !ap where <object name>: its location and distance from me
        char who[96] = {};
        sscanf_s(a + 6, "%95s", who, 96u);
        auto v = FindObjectsOfClass("Actor", who, 1);
        if (v.empty()) return Log("apwhere: no actor %s", who), true;
        const FVector l = ActorLocation(v[0]);
        Log("apwhere: %s at %s, %.0f uu from me", ObjectPath(v[0]).c_str(), V3(l).c_str(), Dist(l, ReadLocalPlayer().location));
        return true;
    }
    if (strncmp(a, "phys ", 5) == 0 || strncmp(a, "ailod ", 6) == 0) {  // !ap phys|ailod <actor> <n>: SetPhysics / setAILOD (diagnostics)
        const bool ph = a[0] == 'p';
        char who[96] = {};
        int n = 0;
        sscanf_s(a + (ph ? 5 : 6), "%95s %d", who, 96u, &n);
        auto v = FindObjectsOfClass("Actor", who, 1);
        if (v.empty()) return Log("apphys: no actor %s", who), true;
        bool ok = false;
        if (ph) ok = ActorSetPhysics(v[0], static_cast<uint8_t>(n));
        else {
            uint8_t lod[4] = {static_cast<uint8_t>(n), 0, 0, 0};
            ok = CallFunction(v[0], L"setAILOD", lod, sizeof(lod));
        }
        Log("apphys: CHEAT %s %s %d -> %d", ObjectPath(v[0]).c_str(), ph ? "SetPhysics" : "setAILOD", n, ok);
        return true;
    }
    if (strncmp(a, "aimbone ", 8) == 0) {  // !ap aimbone 0|1 (test aid)
        g_aimAtBone = a[8] == '1';
        Log("cov: aim at the target's bones %d", g_aimAtBone);
        return true;
    }
    if (strncmp(a, "anim ", 5) == 0) {  // !ap anim <actor> <part>: play its first valid clip with <part> in the name (diagnostics)
        char who[96] = {}, part[48] = {};
        sscanf_s(a + 5, "%95s %47s", who, 96u, part, 48u);
        auto v = FindObjectsOfClass("Actor", who, 1);
        if (v.empty()) return Log("apanim: no actor %s", who), true;
        Log("apanim: CHEAT %s plays '%s'", ObjectPath(v[0]).c_str(), PlayAnyClip(v[0], part).c_str());
        return true;
    }
    if (strncmp(a, "call0 ", 6) == 0) {  // !ap call0 <actor> <function>: call a script function that takes no parameters (diagnostics)
        char who[96] = {}, fn[64] = {};
        sscanf_s(a + 6, "%95s %63s", who, 96u, fn, 64u);
        auto v = FindObjectsOfClass("Actor", who, 1);
        if (v.empty()) return Log("apcall: no actor %s", who), true;
        wchar_t wfn[64] = {};
        for (int i = 0; fn[i] && i < 63; ++i) wfn[i] = static_cast<wchar_t>(fn[i]);
        const int ps = FunctionParmsSize(v[0], wfn);
        uint8_t parms[64] = {};
        const bool ok = ps >= 0 && ps <= 64 && CallFunction(v[0], wfn, parms, static_cast<size_t>(ps));
        Log("apcall: CHEAT %s.%s() (parms %d) -> %d", ObjectPath(v[0]).c_str(), fn, ps, ok);
        return true;
    }
    if (strncmp(a, "tracehit ", 9) == 0) {  // !ap tracehit <actor>: what an actor trace from my eyes to it hits (3 heights)
        char who[96] = {};
        sscanf_s(a + 9, "%95s", who, 96u);
        auto v = FindObjectsOfClass("Actor", who, 1);
        const LocalPlayer p = ReadLocalPlayer();
        if (v.empty() || !p.pawn) return Log("aptrace: no actor %s", who), true;
        const int sz = FunctionParmsSize(p.pawn, L"Trace"), oEnd = FunctionParamOffset(p.pawn, L"Trace", "TraceEnd"),
                  oStart = FunctionParamOffset(p.pawn, L"Trace", "TraceStart"), oAct = FunctionParamOffset(p.pawn, L"Trace", "bTraceActors"),
                  oRet = FunctionParamOffset(p.pawn, L"Trace", "ReturnValue"), oHit = FunctionParamOffset(p.pawn, L"Trace", "HitLocation");
        if (sz <= 0 || sz > 128 || oEnd < 0 || oStart < 0 || oAct < 0 || oRet < 0) return Log("aptrace: no Trace parms"), true;
        const FVector l = ActorLocation(v[0]);
        const FVector from{p.location.X, p.location.Y, p.location.Z + 50.f};
        for (float dz : {0.f, 40.f, -40.f}) {
            uint8_t tp[128] = {};
            const FVector end{l.X, l.Y, l.Z + dz};
            memcpy(tp + oEnd, &end, sizeof(end));
            memcpy(tp + oStart, &from, sizeof(from));
            *reinterpret_cast<uint32_t*>(tp + oAct) = 1;
            if (!CallFunction(p.pawn, L"Trace", tp, static_cast<size_t>(sz))) { Log("aptrace: Trace failed"); break; }
            void* hit = *reinterpret_cast<void**>(tp + oRet);
            FVector hl{};
            if (oHit >= 0) memcpy(&hl, tp + oHit, sizeof(hl));
            Log("aptrace: to %s %+.0f (at %s, %.0f uu): hit %s at %s%s", ObjectPath(v[0]).c_str(), dz, V3(l).c_str(), Dist(l, from),
                hit ? ObjectPath(hit).c_str() : "nothing", V3(hl).c_str(), hit == v[0] ? " (the target)" : "");
        }
        // Where its skeleton is (hits test against the bones): the first high and low bones, against the actor's place.
        const int nSz = FunctionParmsSize(v[0], L"GetHighBoneNameFromIndex"), lSz = FunctionParmsSize(v[0], L"GetBoneLocation");
        const int nIdx = FunctionParamOffset(v[0], L"GetHighBoneNameFromIndex", "BoneIndex"), nRet = FunctionParamOffset(v[0], L"GetHighBoneNameFromIndex", "ReturnValue");
        const int lName = FunctionParamOffset(v[0], L"GetBoneLocation", "BoneName"), lRet = FunctionParamOffset(v[0], L"GetBoneLocation", "ReturnValue");
        if (nSz > 0 && nSz <= 32 && lSz > 0 && lSz <= 32 && nIdx >= 0 && nRet >= 0 && lName >= 0 && lRet >= 0) {
            std::string bl;
            for (const wchar_t* fnName : {L"GetHighBoneNameFromIndex", L"GetLowBoneNameFromIndex"})
                for (int bi : {0, 1, 4}) {
                    uint8_t np[32] = {};
                    *reinterpret_cast<int*>(np + nIdx) = bi;
                    if (!CallFunction(v[0], fnName, np, static_cast<size_t>(nSz))) continue;
                    uint8_t lp[32] = {};
                    memcpy(lp + lName, np + nRet, 8);
                    if (!CallFunction(v[0], L"GetBoneLocation", lp, static_cast<size_t>(lSz))) continue;
                    FVector b{};
                    memcpy(&b, lp + lRet, sizeof(b));
                    FNameValue nm{};
                    memcpy(&nm, np + nRet, sizeof(nm));
                    bl += std::string(fnName[3] == 'H' ? " H" : " L") + std::to_string(bi) + " " + NameEntryText(nm) + " " + V3(b) + " (" +
                          std::to_string(static_cast<int>(Dist(b, l))) + " uu);";
                }
            Log("aptrace: %s bones:%s", ObjectPath(v[0]).c_str(), bl.c_str());
        }
        return true;
    }
    if (strncmp(a, "callers ", 8) == 0) {  // !ap callers <script label>: the scripts that run it (ActionExecuteScript)
        char lb[96] = {};
        sscanf_s(a + 8, "%95s", lb, 96u);
        int n = 0;
        for (void* o : FindObjectsOfClass("Action", "", 200000)) {
            if (!IsA(o, "ActionExecuteScript") && !IsA(o, "ActionBlockingExecuteScript")) continue;
            FNameValue t{};
            if (!ReadProp(o, "targetScript", t) || _stricmp(NameEntryText(t).c_str(), lb) != 0) continue;
            void* ps = GetObjectProp(o, "parentScript");
            void* mc = ps ? GetObjectProp(ps, "scriptMessageClass") : nullptr;
            std::string tb;
            if (ps)
                for (const std::string& x : NameArray(ps, "TriggeredBy")) tb += x + " ";
            Log("apcallers: %s in %s '%s' on %s by [%s]", ObjectPath(o).c_str(), ps ? ObjectName(ps).c_str() : "-",
                ps ? ScriptLabel(ps).c_str() : "", mc ? ObjectName(mc).c_str() : "-", tb.c_str());
            ++n;
        }
        Log("apcallers: %d for '%s'", n, lb);
        return true;
    }
    if (strncmp(a, "keypad ", 7) == 0) {  // !ap keypad <DoorKeypadControl>: the right code, as the combination screen enters it (test CHEAT)
        char who[96] = {};
        sscanf_s(a + 7, "%95s", who, 96u);
        auto v = FindObjectsOfClass("Actor", who, 1);
        if (v.empty()) return Log("apkeypad: no actor %s", who), true;
        Log("apkeypad: CHEAT code for %s", ObjectPath(v[0]).c_str());
        EnterKeypadCode(v[0], "test command");
        return true;
    }
    if (strcmp(a, "exit") == 0) {  // !ap exit: the level's own ActionChangeLevel (unstick; log it as a CHEAT)
        Log("ap: exit -> %d", RunLevelExit());
        return true;
    }
    if (strncmp(a, "native ", 7) == 0) {  // !ap native <hex rva>: script functions whose native pointer is exe+rva
        unsigned rva = 0;
        sscanf_s(a + 7, "%x", &rva);
        const uintptr_t want = ExeBase() + rva;
        int found = 0;
        for (void* f : FindObjectsOfClass("Function", "", 200000)) {
            for (unsigned off = 0x40; off < 0x100; off += 4) {
                uintptr_t d = 0;
                if (SafeReadPtr(reinterpret_cast<uintptr_t>(f) + off, d) && d == want) {
                    Log("apnative: exe+%#x is %s (+%#x)", rva, ObjectPath(f).c_str(), off);
                    ++found;
                    break;
                }
            }
        }
        if (!found) Log("apnative: exe+%#x: no function", rva);
        return true;
    }
    if (strncmp(a, "raw ", 4) == 0) {  // !ap raw <object name> <hex offset> <dwords>: memory of an object (diagnostics)
        char who[96] = {};
        unsigned off = 0, cnt = 8;
        sscanf_s(a + 4, "%95s %x %u", who, 96u, &off, &cnt);
        auto v = FindObjectsOfClass("Object", who, 1);
        if (v.empty()) return Log("apraw: no object %s", who), true;
        if (cnt > 64) cnt = 64;
        std::string out;
        for (unsigned i = 0; i < cnt; ++i) {
            uintptr_t d = 0;
            char b[48];
            const bool ok = SafeReadPtr(reinterpret_cast<uintptr_t>(v[0]) + off + 4 * i, d);
            snprintf(b, sizeof(b), " +%x=%s", off + 4 * i, ok ? "" : "?");
            out += b;
            if (ok) {
                snprintf(b, sizeof(b), "%08x", static_cast<unsigned>(d));
                out += b;
                const std::string o = ObjectInGObjects(reinterpret_cast<void*>(d)) ? ObjectPath(reinterpret_cast<void*>(d)) : "";
                if (!o.empty()) out += "(" + o + ")";
            }
        }
        Log("apraw: %s%s", ObjectPath(v[0]).c_str(), out.c_str());
        return true;
    }
    if (strncmp(a, "cast ", 5) == 0) {  // !ap cast <label>: face the actor with that Label and cast its kCastGoals plasmid (test)
        g_castCmd = ActorByLabel(g_map, a + 5);
        g_castCmdAt = g_now;
        Log("ap: cast command at %s", g_castCmd ? ObjectPath(g_castCmd).c_str() : "(no actor with that label)");
        return true;
    }
    if (strncmp(a, "labelrefs ", 10) == 0) {  // !ap labelrefs <label>: level actions with a Name property equal to it
        const std::string want = a + 10, pre = g_map + ".";
        int n = 0;
        for (void* o : FindObjectsOfClass("Action", "", 200000)) {
            if (ObjectPath(o).compare(0, pre.size(), pre) != 0) continue;
            for (auto& d : DescribeProperties(o, "")) {
                char nm[128] = {}, ty[48] = {};
                unsigned off = 0;
                if (sscanf_s(d.c_str(), "%127s %47s @0x%x", nm, 128u, ty, 48u, &off) < 3 || strcmp(ty, "NameProperty") != 0) continue;
                FNameValue v{};
                memcpy(&v, static_cast<const uint8_t*>(o) + off, sizeof(v));
                if (_stricmp(NameEntryText(v).c_str(), want.c_str()) != 0) continue;
                void* sc = GetObjectProp(o, "parentScript");
                Log("aplabelrefs: %s (%s) %s; script %s '%s'", ObjectPath(o).c_str(), ClassName(o).c_str(), nm,
                    sc ? ObjectName(sc).c_str() : "?", sc ? ScriptLabel(sc).c_str() : "");
                if (++n >= 30) break;
            }
            if (n >= 30) break;
        }
        Log("aplabelrefs: %d for '%s'", n, want.c_str());
        return true;
    }
    if (strncmp(a, "dump ", 5) == 0) {  // !ap dump <pawn|pc|qm|object name> [filter]: properties with values
        char who[96] = {}, filt[64] = {};
        sscanf_s(a + 5, "%95s %63s", who, 96u, filt, 64u);
        LocalPlayer p = ReadLocalPlayer();
        void* o = nullptr;
        if (!strcmp(who, "pawn")) o = p.pawn;
        else if (!strcmp(who, "pc")) o = p.controller;
        else if (!strcmp(who, "qm")) o = GetObjectProp(p.pawn, "QuestManager");
        else {
            auto v = FindObjectsOfClass("Object", who, 1);
            if (!v.empty()) o = v[0];
        }
        if (!o) {
            Log("apdump: no object %s", who);
            return true;
        }
        Log("apdump: %s (%s)", ObjectPath(o).c_str(), ClassName(o).c_str());
        // "@<hex>": the property at that offset (a native crash's field, round 17)
        unsigned atOff = 0;
        const bool byOff = filt[0] == '@' && sscanf_s(filt + 1, "%x", &atOff) == 1;
        for (auto& d : DescribeProperties(o, byOff ? "" : filt)) {
            char nm[128] = {}, ty[48] = {};
            unsigned off = 0;
            if (sscanf_s(d.c_str(), "%127s %47s @0x%x", nm, 128u, ty, 48u, &off) < 3) continue;
            if (byOff && (atOff < off || atOff >= off + 4)) continue;
            if (byOff) Log("apdump: @0x%x is %s %s", atOff, nm, ty);
            const uint8_t* b = static_cast<const uint8_t*>(o) + off;
            char val[200] = "?";
            if (!strcmp(ty, "IntProperty")) snprintf(val, sizeof(val), "%d", *reinterpret_cast<const int*>(b));
            else if (!strcmp(ty, "FloatProperty")) snprintf(val, sizeof(val), "%g", *reinterpret_cast<const float*>(b));
            else if (!strcmp(ty, "ByteProperty")) snprintf(val, sizeof(val), "%u", *b);
            else if (!strcmp(ty, "ObjectProperty") || !strcmp(ty, "ClassProperty")) {
                void* x = *reinterpret_cast<void* const*>(b);
                snprintf(val, sizeof(val), "%s", x && ObjectInGObjects(x) ? ObjectPath(x).c_str() : "None");
            } else if (!strcmp(ty, "ArrayProperty")) {
                const RawArray* ar = reinterpret_cast<const RawArray*>(b);
                std::string f;
                for (int i = 0; ar->num < 100000 && i < ar->num && i < 6 && ar->data; ++i)
                    f += " " + (ar->data[i] && ObjectInGObjects(ar->data[i]) ? ObjectPath(ar->data[i]) : std::string("?"));
                snprintf(val, sizeof(val), "num %d:%s", ar->num, f.c_str());
            } else if (!strcmp(ty, "StrProperty")) {
                const wchar_t* w = *reinterpret_cast<const wchar_t* const*>(b);
                std::string t;
                for (int i = 0; w && w[i] && i < 120; ++i) t += static_cast<char>(w[i] < 128 ? w[i] : '?');
                snprintf(val, sizeof(val), "\"%s\"", t.c_str());
            } else if (!strcmp(ty, "NameProperty")) {
                snprintf(val, sizeof(val), "'%s'", NameEntryText(*reinterpret_cast<const FNameValue*>(b)).c_str());
            } else if (!strcmp(ty, "BoolProperty")) snprintf(val, sizeof(val), "0x%08x", *reinterpret_cast<const unsigned*>(b));
            Log("apdump: %s = %s", nm, val);
        }
        return true;
    }
    Log("ap: %s, %s, map %s, %u nodes, path %u/%u, injection %s", g_on ? "ON" : "off", g_leader && IsHost() ? "leader" : "follower",
        g_map.c_str(), static_cast<unsigned>(g_nodes.size()), static_cast<unsigned>(g_wp), static_cast<unsigned>(g_path.size()),
        g_now - g_pmSeenAt < 1.f ? "yes" : "no");
    return true;
}
}  // namespace coop
