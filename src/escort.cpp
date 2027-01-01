// Little Sister Escort (Horde base) and Tug of War (TDM base): BS1 0.1.4 escort.cpp, rebuilt for BS2
// (docs/new-modes.md).
//
// THE SISTER (host): a pawn of a splicer class this map cooks (the bots' classes), made inert (puppets.cpp
// MakePawnInert: an inert controller, no AI) and dressed in the Little Sister mesh (GathererGirl, if this map has it) with
// her own GA_ walk / idle clips, so no AI decides anything about her and no adopt / harvest prompt or reward exists. She takes no hit from anyone (combat.cpp ModesProtectedActor); the mode keeps
// her health. The host moves her along the level's path network (the spawn nodes and their links, a breadth-first
// path), animated like a player body; rep.cpp replicates her to the guests like any host pawn. BS1 used a real
// SpawnedPlayerEscortedGatherer with a CharacterMoveToGoal; BS2's real sisters are fragile (rep.cpp: waking one crashed
// a copy three times), so none is used.
// ESCORT: the route is EscortStops stops 1500-3500 uu apart (EscortPickStops), starting by the players. She walks while
// a living player is within EscortLeash uu, gathers EscortGatherSeconds at each stop (every copy then gains
// EscortAdamPerStop ADAM, once per stop), and the round is won at the last stop. Horde enemies within 350 uu hurt her
// (EscortDrain health per second each; BS1 counted their real hits) and are given her as a forced enemy; at 0 she is
// lost and so is the round. The Horde waves and "everyone down" go on as usual.
// TUG: she starts between the team bases and walks toward the base of the team with more living players within
// TugRadius (Red pushes toward Blue's base). At a base the pushing team scores and she starts again in the middle after
// 3 s. TugScoreLimit deliveries win; at the time limit the better score, then the team that pushed her furthest.
// Message 139 (host -> all, every 250 ms): phase, health %, stop, progress, her and the goal's position, her host path.
#include "modes_int.h"
#include "modewire.h"

#include <windows.h>
#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "config.h"
#include "engine.h"
#include "log.h"
#include "net.h"
#include "puppets.h"
#include "rep.h"
#include "wire_str.h"

namespace coop {
namespace mi {
namespace {
struct Settings {
    int stops = 4, gatherSec = 10, adamPerStop = 40, health = 800, drain = 5, drainCap = 3, tugLimit = 3;
    float speed = 150.f, leash = 1500.f, tugRadius = 600.f;
} g_es;

EsWire g_w;            // host: authoritative; client: last received
DWORD g_wAt = 0;       // client: when it came
void* g_sister = nullptr;
DWORD g_lastRespawn = 0;  // host: the last time her pawn was placed again
int g_quickDeaths = 0;
// Host: stretches of the path (distances) where her pawn died at once (live 19:57 / 20:03, Ghetto tug near
// (9379, -5568, 1067): bDeleteMe in the first frame, every time). She is moved past them.
std::vector<std::pair<float, float>> g_bad;
float g_curD = -1.f;               // the path distance she was last placed at
void* g_lastVolume = nullptr;      // her PhysicsVolume when last logged
void* g_anim = nullptr;
float g_hp = 0.f;
int g_yaw = 0;
std::vector<int> g_route;          // escort: node indices of the stops
std::vector<int> g_path;           // node indices she walks now (escort: to the next stop; tug: Red base -> Blue base)
std::vector<float> g_pathLen;      // cumulative length along g_path
float g_along = 0.f;               // escort: distance walked along g_path
DWORD g_gatherEnd = 0, g_resetAt = 0, g_lastSend = 0, g_lastForce = 0;
float g_furthest[2] = {0.f, 0.f};  // tug: how far each team pushed her (0..1)
int g_paidStop = 0;                // every copy: stops already paid
uint16_t g_paidRound = 0;
bool g_on = false;

float Dist(const FVector& a, const FVector& b) {
    const float dx = a.X - b.X, dy = a.Y - b.Y, dz = a.Z - b.Z;
    return sqrtf(dx * dx + dy * dy + dz * dz);
}
bool Tug() { return CurMode() == kTug; }
int NearestNode(const FVector& p) {
    const auto& n = SpawnNodes();
    int best = -1;
    float bd = 1e30f;
    for (size_t i = 0; i < n.size(); ++i)
        if (Dist(n[i], p) < bd) bd = Dist(n[i], p), best = static_cast<int>(i);
    return best;
}
// Fewest-links path over the spawn nodes' links (the nodes are close together; modewire.h LinkPath, unit-tested).
std::vector<int> NodePath(int from, int to) { return LinkPath(SpawnLinks(), from, to); }
void SetPath(std::vector<int> p) {
    g_path = std::move(p);
    g_pathLen.assign(g_path.size(), 0.f);
    const auto& n = SpawnNodes();
    for (size_t i = 1; i < g_path.size(); ++i) g_pathLen[i] = g_pathLen[i - 1] + Dist(n[g_path[i - 1]], n[g_path[i]]);
    g_along = 0.f;
    g_bad.clear();
    g_curD = -1.f;
}
float PathTotal() { return g_pathLen.empty() ? 0.f : g_pathLen.back(); }
FVector PathAt(float d) {
    const auto& n = SpawnNodes();
    if (g_path.empty()) return g_sister ? ActorLocation(g_sister) : FVector{};
    if (d <= 0.f) return n[g_path.front()];
    for (size_t i = 1; i < g_path.size(); ++i)
        if (d <= g_pathLen[i]) {
            const float seg = g_pathLen[i] - g_pathLen[i - 1], t = seg > 0.f ? (d - g_pathLen[i - 1]) / seg : 1.f;
            const FVector& a = n[g_path[i - 1]];
            const FVector& b = n[g_path[i]];
            return FVector{a.X + (b.X - a.X) * t, a.Y + (b.Y - a.Y) * t, a.Z + (b.Z - a.Z) * t};
        }
    return n[g_path.back()];
}

void* SisterClass() {
    for (const char* pre : {"SpawnedHumanAggressor", "SpawnedMeleeThug"})
        for (void* c : LoadedClasses(pre)) {
            const std::string n = ObjectName(c);
            if (n.find('_') == std::string::npos && n.find("Flashlight") == std::string::npos && n.find("HandCart") == std::string::npos)
                return c;
        }
    return nullptr;
}
void RemoveSister() {
    if (g_anim) FreeBodyAnim(g_anim), g_anim = nullptr;
    if (g_sister) UnwatchEvents(g_sister), SetNoFall(g_sister, false);
    if (g_sister && ObjectInGObjects(g_sister)) RemoveActor(g_sister);
    g_sister = nullptr;
}
bool SpawnSister(const FVector& at) {
    RemoveSister();
    void* cls = SisterClass();
    if (!cls) {
        Log("escort: no splicer class on %s for the Little Sister's pawn", CurrentMapName().c_str());
        return false;
    }
    void* a = SpawnAiAt(cls, at, 0);
    if (!a) {
        Log("escort: spawning her at (%.0f, %.0f, %.0f) failed", at.X, at.Y, at.Z);
        return false;
    }
    // Like the player bodies and the riders: her FellOutOfWorld is dropped (a zone whose KillZ is above the spot
    // destroyed each new pawn in its first frame: Ghetto tug at (9379, -5568, 1067), in DefaultPhysicsVolume5 with no
    // water or pain volume), and her events are watched, so a pawn the game still takes away says who did it.
    WatchEvents(a), SetNoFall(a, true);
    MakePawnInert(a, at, FRotator{0, 0, 0});
    if (FindPropertyOffset(a, "bDoNotDieButTakeDamage") >= 0) SetBoolProp(a, "bDoNotDieButTakeDamage", true);
    // Her look: the Little Sister mesh (her own materials come with it). The guests' replica takes the host's mesh
    // (rep.cpp: ReplicaNeedsSisterMesh), and NewBodyAnim plays her GA_ clips on it, so every copy shows the same girl.
    // A map that cooks no sister mesh keeps the splicer body and the marker (logged once per map).
    void* mesh = SisterMesh();
    const bool dressed = mesh && SetPuppetMesh(a, mesh);
    static std::string s_noMeshMap;
    if (!dressed && s_noMeshMap != CurrentMapName()) {
        s_noMeshMap = CurrentMapName();
        Log("escort: no Little Sister mesh on %s: she keeps the splicer body and the marker", s_noMeshMap.c_str());
    }
    SetBoolProp(a, "bDoNotTakeAnyDamage", true);
    SetPawnHealth(a, 1000.f, 1000.f);
    g_sister = a;
    g_anim = NewBodyAnim(a, at);  // GA_ clips in her mesh
    wire::Put(g_w.path, ObjectPath(a));  // a path that does not fit goes empty (guests go by position), never cut
    for (char* c = g_w.path; *c; ++c)  // the wire allows letters, digits . _ - (else the guests go by position)
        if (!((*c >= '0' && *c <= '9') || (*c >= 'A' && *c <= 'Z') || (*c >= 'a' && *c <= 'z') || *c == '.' || *c == '_' || *c == '-')) {
            g_w.path[0] = 0;
            break;
        }
    Log("escort: Little Sister %s spawned at (%.0f, %.0f, %.0f) from %s (%s)", ObjectName(a).c_str(), at.X, at.Y, at.Z,
        ObjectName(cls).c_str(), dressed ? ObjectPath(mesh).c_str() : "no sister mesh on this map: splicer look + marker");
    return true;
}
void Place(const FVector& at, float dt) {
    if (!g_sister || !ActorLive(g_sister)) return;
    const FVector was = ActorLocation(g_sister);
    if (Dist(was, at) > 1.f) g_yaw = static_cast<int>(atan2f(at.Y - was.Y, at.X - was.X) * 32768.f / 3.14159265f);
    MoveActorTo(g_sister, at, true);
    SetActorRotation(g_sister, FRotator{0, g_yaw, 0});
    if (g_anim) StepBodyAnim(g_anim, at, g_yaw, dt);
}

// Place her at path distance d, past any bad stretch in the direction she moves.
void PlaceAlong(float d, float dt) {
    static float raw = -1.f, dir = 1.f;  // the unsnapped distance and the last direction she moved in
    if (raw >= 0.f && fabsf(d - raw) > 0.01f) dir = d > raw ? 1.f : -1.f;
    raw = d;
    for (const auto& b : g_bad)
        if (d > b.first && d < b.second) d = dir > 0.f ? b.second : b.first;
    g_curD = d;
    Place(PathAt(d), dt);
    if (g_sister && ActorLive(g_sister)) {
        void* v = GetObjectProp(g_sister, "PhysicsVolume");
        if (v != g_lastVolume) {
            g_lastVolume = v;
            const FVector at = ActorLocation(g_sister);
            Log("escort: she is in %s (%s) at (%.0f, %.0f, %.0f), path %.0f of %.0f", v ? ObjectName(v).c_str() : "-",
                v ? ClassName(v).c_str() : "-", at.X, at.Y, at.Z, d, PathTotal());
        }
    }
}

void Send() {
    if (!IsNetActive()) return;
    uint8_t b[kEsFixed + kEsMaxPath];
    const size_t n = EscortWrite(g_w, b, sizeof(b));
    if (n) SendMsg(kMsgEscort, b, n, kToAll, false);
}
void OnEscort(uint8_t from, const uint8_t* d, size_t n) {
    if (from != 0 || Host()) return;
    EsWire w;
    if (!EscortParse(d, n, &w)) return;
    g_w = w;
    g_wAt = GetTickCount();
}

// Living players within r of p, per team (tug) or in all (escort).
void Near(const FVector& p, float r, int out[2], int& any) {
    out[0] = out[1] = any = 0;
    for (const PlayerPos& pp : LivePlayers()) {
        if (Dist(pp.at, p) > r) continue;
        ++any;
        const uint8_t t = TeamOfPid(pp.id);
        if (t <= 1) ++out[t];
    }
    for (const PlayerPos& b : LiveBots()) {
        if (Dist(b.at, p) > r) continue;
        const uint8_t t = TeamOfPid(b.id);
        if (t <= 1) ++out[t];
    }
}

void ReadSettings() {
    const std::wstring ini = ConfigPath();
    auto get = [&](const wchar_t* k, int def, int lo, int hi) {
        const int v = static_cast<int>(GetPrivateProfileIntW(L"Match", k, def, ini.c_str()));
        return v < lo ? lo : v > hi ? hi : v;
    };
    g_es.stops = get(L"EscortStops", 4, 2, kEsMaxStops);
    g_es.gatherSec = get(L"EscortGatherSeconds", 10, 0, 120);
    g_es.adamPerStop = get(L"EscortAdamPerStop", 40, 0, 1000);
    g_es.health = get(L"EscortHealth", 800, 50, 100000);
    g_es.drain = get(L"EscortDrain", 5, 0, 1000);
    g_es.drainCap = get(L"EscortDrainCap", 3, 1, 64);
    g_es.speed = static_cast<float>(get(L"EscortSpeed", 150, 20, 600));
    g_es.leash = static_cast<float>(get(L"EscortLeash", 1500, 200, 20000));
    g_es.tugRadius = static_cast<float>(get(L"TugRadius", 600, 100, 5000));
    g_es.tugLimit = get(L"TugScoreLimit", 3, 1, 100);
}

void BeginTug() {
    const int a = NearestNode(TeamBase(0)), b = NearestNode(TeamBase(1));
    SetPath(NodePath(a, b));
    g_w.progress = 0.f;
    g_furthest[0] = g_furthest[1] = 0.f;
    if (PathTotal() <= 0.f) Log("escort: tug: no path between the team bases (%d -> %d)", a, b);
    else Log("escort: tug: %u nodes between the bases, %.0f uu", static_cast<unsigned>(g_path.size()), PathTotal());
    SpawnSister(PathAt(PathTotal() * 0.5f));
}
void BeginEscort() {
    const auto& nodes = SpawnNodes();
    FVector start{};
    const auto players = LivePlayers();
    for (const PlayerPos& p : players) start.X += p.at.X, start.Y += p.at.Y, start.Z += p.at.Z;
    if (!players.empty()) start.X /= players.size(), start.Y /= players.size(), start.Z /= players.size();
    std::vector<float> pts;
    for (const FVector& v : nodes) pts.push_back(v.X), pts.push_back(v.Y), pts.push_back(v.Z);
    int idx[kEsMaxStops] = {};
    const float s[3] = {start.X, start.Y, start.Z};
    const int got = EscortPickStops(pts.data(), static_cast<int>(nodes.size()), s, g_es.stops + 1, 1500.f, 3500.f, idx);
    g_route.assign(idx, idx + got);
    // Every stop must be reachable from the one before (one network, but checked).
    for (size_t i = 1; i < g_route.size(); ++i)
        if (NodePath(g_route[i - 1], g_route[i]).empty()) {
            g_route.resize(i);
            break;
        }
    g_w.stops = static_cast<uint8_t>(g_route.size() > 1 ? g_route.size() - 1 : 0);
    g_w.stop = 0;
    Log("escort: route of %u stops on %s", static_cast<unsigned>(g_w.stops), CurrentMapName().c_str());
    if (g_route.empty()) return;
    SpawnSister(nodes[g_route[0]]);
    if (g_route.size() > 1) SetPath(NodePath(g_route[0], g_route[1]));
}
}  // namespace

void* EscortSister() { return g_sister; }
bool EscortIsSister(const void* a) {
    if (!a || !g_on) return false;
    if (Host()) return a == g_sister;
    return g_w.path[0] && RepFindByHostPath(g_w.path) == a;
}

void EscortStart() {
    ReadSettings();
    RegisterMsgHandler(kMsgEscort, &OnEscort);
}

void EscortBegin(bool newRound) {
    g_on = true;
    g_lastRespawn = 0, g_quickDeaths = 0;
    if (newRound) g_paidStop = 0, g_paidRound = RoundId();
    if (!Host()) return;
    ReadSettings();
    g_w = EsWire{};
    g_w.mode = Tug() ? kEsModeTug : kEsModeHorde;
    g_w.roundId = RoundId();
    g_w.phase = kEsWalking;
    g_hp = static_cast<float>(g_es.health);
    g_gatherEnd = g_resetAt = 0;
    if (Tug()) BeginTug();
    else BeginEscort();
    if (!g_sister) {
        g_w.phase = kEsNone;
        FeedAll("Escort: no Little Sister could be placed on this map");
    }
    Send();
}

void EscortEnd() {
    if (g_on && Host()) Log("escort: round over (phase %u, stop %u/%u)", g_w.phase, g_w.stop, g_w.stops);
    RemoveSister();
    g_on = false;
    g_route.clear();
    g_path.clear();
    g_pathLen.clear();
    g_w = EsWire{};
}

// The path node nearest to a point (a real nav point; a spot between two nodes can be inside geometry).
FVector NearestPathNode(const FVector& at) {
    const auto& n = SpawnNodes();
    FVector best = at;
    float bd = 1e30f;
    for (int i : g_path)
        if (i >= 0 && static_cast<size_t>(i) < n.size() && Dist(n[i], at) < bd) bd = Dist(n[i], at), best = n[i];
    return best;
}
void EscortHostTick(float dt) {
    if (!g_on) return;
    const DWORD now = GetTickCount();
    // Something took her pawn away: a new one where she was. Live 19:57 (Ghetto tug, `!escort push 95`): the spot
    // between two nodes killed each new pawn in its first frame (5 in 70 ms), then the pawn left GObjects and this tick
    // returned for good (no more state to the guests). Now: a gone pawn is replaced too, at most every 2 s, and after a
    // quick death on the nearest path node instead.
    if (!g_sister || !ObjectInGObjects(g_sister) || !ActorLive(g_sister)) {
        if (now - g_lastRespawn < 2000) return;
        g_quickDeaths = g_lastRespawn && now - g_lastRespawn < 5000 ? g_quickDeaths + 1 : 0;
        g_lastRespawn = now;
        FVector at{g_w.sx, g_w.sy, g_w.sz};
        if (g_quickDeaths > 0) at = NearestPathNode(at);
        if (g_quickDeaths > 0 && g_curD >= 0.f && g_bad.size() < 16) {  // a bad stretch: skipped from now on
            g_bad.push_back({g_curD - 300.f, g_curD + 300.f});
            Log("escort: path %.0f-%.0f skipped (her pawn died there at once; volume %s)", g_curD - 300.f, g_curD + 300.f,
                g_lastVolume ? ClassName(g_lastVolume).c_str() : "-");
        }
        Log("escort: her pawn is gone: placed again%s", g_quickDeaths > 0 ? " (on the nearest path node)" : "");
        if (g_sister) {
            const std::string ev = UnwatchEvents(g_sister);
            SetNoFall(g_sister, false);
            Log("escort: her last events: %s", ev.empty() ? "-" : ev.c_str());
        }
        g_sister = nullptr;
        SpawnSister(at);
        if (!g_sister) return;
        g_w.sx = at.X, g_w.sy = at.Y, g_w.sz = at.Z;
    }
    SetPawnHealth(g_sister, 1000.f, 1000.f);  // her pawn never dies; the mode keeps her health
    const FVector here = ActorLocation(g_sister);
    if (Tug()) {
        int n[2], any;
        Near(here, g_es.tugRadius, n, any);
        if (g_resetAt) {
            g_w.pushTeam = 0xFF;
            if (now >= g_resetAt) g_resetAt = 0, g_w.progress = 0.f, g_w.phase = kEsWalking;
        } else {
            g_w.pushTeam = TugPushTeam(n[0], n[1]);
            const float total = PathTotal();
            const float rate = total > 0.f ? g_es.speed / (total * 0.5f) : 0.f;
            g_w.progress = TugStep(g_w.progress, g_w.pushTeam, dt, rate);
            if (g_w.progress > g_furthest[0]) g_furthest[0] = g_w.progress;
            if (-g_w.progress > g_furthest[1]) g_furthest[1] = -g_w.progress;
            if (g_w.progress >= 1.f || g_w.progress <= -1.f) {
                const int team = g_w.progress >= 1.f ? 0 : 1;  // Red pushes her to Blue's base
                AddTeamScore(team, 1);
                FeedAll(std::string(TeamName(team)) + " delivered the Little Sister");
                g_w.phase = kEsDelivered;
                g_resetAt = now + 3000;
            }
        }
        PlaceAlong((g_w.progress + 1.f) * 0.5f * PathTotal(), dt);
        const FVector goal = g_w.pushTeam <= 1 ? TeamBase(1 - g_w.pushTeam) : here;
        g_w.gx = goal.X, g_w.gy = goal.Y, g_w.gz = goal.Z;
    } else if (g_w.phase == kEsWalking || g_w.phase == kEsGathering) {
        // Horde enemies near her hurt her; they are given her as a forced enemy.
        int close = 0;
        const std::vector<void*> enemies = HordeLiveEnemies();
        for (void* e : enemies)
            if (Dist(ActorLocation(e), here) < 350.f) ++close;
        // At most EscortDrainCap enemies count (live 19:47: 9 wave-1 thugs on her emptied 800 HP in about 25 s,
        // before a player could reach her).
        close = (std::min)(close, g_es.drainCap);
        g_hp -= static_cast<float>(close * g_es.drain) * dt;
        if (now - g_lastForce > 4000) {
            g_lastForce = now;
            void* t = g_sister;
            for (size_t i = 0; i < enemies.size(); i += 2) CallFunction(enemies[i], L"AddForcedEnemy", &t, sizeof(t));
        }
        if (g_hp <= 0.f) {
            g_hp = 0.f;
            g_w.phase = kEsDead;
            FeedAll("The Little Sister was lost");
        } else if (g_w.phase == kEsGathering) {
            if (now >= g_gatherEnd) {
                ++g_w.stop;
                if (g_w.stop >= g_w.stops) {
                    g_w.phase = kEsDelivered;
                    FeedAll("The Little Sister is safe!");
                } else {
                    SetPath(NodePath(g_route[g_w.stop], g_route[g_w.stop + 1]));
                    g_w.phase = kEsWalking;
                    FeedAll("Stop " + std::to_string(g_w.stop) + " of " + std::to_string(g_w.stops) + " done: on to the next");
                }
            }
        } else {
            int n[2], any;
            Near(here, g_es.leash, n, any);
            if (any) g_along += g_es.speed * dt;  // she waits for her escort
            if (g_along >= PathTotal()) {
                g_along = PathTotal();
                g_w.phase = kEsGathering;
                g_gatherEnd = now + static_cast<DWORD>(g_es.gatherSec * 1000);
                FeedAll("The Little Sister is gathering: hold the line");
            }
            PlaceAlong(g_along, dt);
        }
        g_w.progress = PathTotal() > 0.f ? (std::min)(1.f, g_along / PathTotal()) : 1.f;
        const FVector goal = g_path.empty() ? here : SpawnNodes()[g_path.back()];
        g_w.gx = goal.X, g_w.gy = goal.Y, g_w.gz = goal.Z;
    }
    const FVector at = ActorLocation(g_sister);
    g_w.sx = at.X, g_w.sy = at.Y, g_w.sz = at.Z;
    g_w.hpPct = static_cast<uint8_t>(g_es.health > 0 ? (std::min)(100.f, (std::max)(0.f, g_hp * 100.f / g_es.health)) : 0);
    if (now - g_lastSend >= 250) g_lastSend = now, Send();
}

void EscortTick(float) {
    // Every copy: the ADAM of each finished stop, once (escort only).
    if (CurMode() != kEscort || g_w.mode != kEsModeHorde) return;
    if (g_paidRound != RoundId()) g_paidRound = RoundId(), g_paidStop = 0;
    while (g_paidStop < g_w.stop && g_paidStop < kEsMaxStops) {
        ++g_paidStop;
        if (g_es.adamPerStop > 0) AddLocalAdam(g_es.adamPerStop, "escort stop");
    }
}

bool EscortKeeps(const void* a) { return a && a == g_sister; }

bool EscortCheckOver(std::string& why, uint8_t& winnerTeam) {
    if (!Tug()) {
        if (AllPlayersDown()) return why = "everyone is down: the Little Sister is alone", winnerTeam = kNoTeamId, true;
        if (g_w.phase == kEsDelivered) return why = "the Little Sister is safe (" + std::to_string(g_w.stops) + " stops)", winnerTeam = 0, true;
        if (g_w.phase == kEsDead) return why = "the Little Sister was lost at stop " + std::to_string(g_w.stop + 1), winnerTeam = kNoTeamId, true;
        return false;
    }
    for (int t = 0; t < 2; ++t)
        if (TeamScore(t) >= g_es.tugLimit) return why = std::string(TeamName(t)) + " team wins the tug of war", winnerTeam = static_cast<uint8_t>(t), true;
    if (g_set.timeLimitMin > 0 && StateRemainingMs() == 0) {
        const int a = TeamScore(0), b = TeamScore(1);
        if (a != b) winnerTeam = a > b ? 0 : 1;
        else if (g_furthest[0] != g_furthest[1]) winnerTeam = g_furthest[0] > g_furthest[1] ? 0 : 1;
        else winnerTeam = 2;
        why = winnerTeam == 2 ? "time: draw" : std::string("time: ") + TeamName(winnerTeam) + " team wins" + (a == b ? " (pushed her furthest)" : "");
        return true;
    }
    return false;
}

void EscortHud(std::string& top, std::vector<std::string>& lines) {
    char b[160];
    if (g_w.mode == kEsModeTug) {
        snprintf(b, sizeof(b), "TUG OF WAR   Red %d : %d Blue   you: %s", TeamScore(0), TeamScore(1), TeamName(TeamOfPid(LocalPid())));
        top = b;
        const int pos = static_cast<int>((g_w.progress + 1.f) * 10.f + 0.5f);  // 0..20
        std::string bar = "Red base [";
        for (int i = 0; i <= 20; ++i) bar += i == pos ? 'S' : '-';
        bar += "] Blue base";
        lines.push_back(bar + (g_w.pushTeam <= 1 ? std::string("   ") + TeamName(g_w.pushTeam) + " pushing" : "   nobody pushing"));
        return;
    }
    snprintf(b, sizeof(b), "LITTLE SISTER ESCORT   wave %d   stop %u/%u   her health %u%%", CurWave(), g_w.stop + (g_w.phase == kEsDelivered ? 0 : 1),
             g_w.stops, g_w.hpPct);
    top = b;
    const char* ph = g_w.phase == kEsGathering ? "gathering: hold the line" : g_w.phase == kEsWalking ? "walking: stay close to her" :
                     g_w.phase == kEsDelivered ? "safe" : g_w.phase == kEsDead ? "lost" : "";
    if (*ph) lines.push_back(std::string("Little Sister ") + ph);
}

std::string EscortBanner() {
    if (g_w.mode == kEsModeTug) return "";
    return g_w.phase == kEsDelivered ? "The Little Sister is safe!" : "The Little Sister was lost";
}

void EscortTags(std::vector<ModeTag>& out) {
    if (g_w.phase == kEsNone) return;
    FVector s{g_w.sx, g_w.sy, g_w.sz + 70.f};
    char b[64];  // the marker adds the distance itself (live: "Little Sister 41%  29 m 29 m")
    snprintf(b, sizeof(b), "Little Sister %u%%", g_w.hpPct);
    out.push_back(ModeTag{s, g_w.mode == kEsModeTug ? std::string("Little Sister") : std::string(b), IM_COL32(255, 200, 230, 255), true});
    if (g_w.mode == kEsModeHorde && g_w.phase == kEsWalking)
        out.push_back(ModeTag{FVector{g_w.gx, g_w.gy, g_w.gz + 40.f}, "next stop", IM_COL32(200, 255, 200, 255), false});
}

bool EscortCommand(const char* line) {
    if (strncmp(line, "escort", 6) != 0 || (line[6] != ' ' && line[6])) return false;
    const char* a = line[6] ? line + 7 : "";
    if (!strcmp(a, "next") && Host() && g_w.phase == kEsWalking) {  // test: she arrives at the stop now
        Log("escort: CHEAT next stop");
        g_along = PathTotal();
        return true;
    }
    int v = 0;
    if (sscanf_s(a, "hp %d", &v) == 1 && Host()) {  // test: her health
        Log("escort: CHEAT health %d", v);
        g_hp = static_cast<float>(v);
        return true;
    }
    if (sscanf_s(a, "push %d", &v) == 1 && Host() && Tug()) {  // test: progress -100..100
        Log("escort: CHEAT tug progress %d", v);
        g_w.progress = static_cast<float>((std::max)(-100, (std::min)(100, v))) / 100.f;
        return true;
    }
    Log("escort: %s phase %u stop %u/%u hp %.0f (%u%%) progress %.2f push %u, sister %s at (%.0f, %.0f, %.0f), %u path nodes",
        g_w.mode == kEsModeTug ? "tug" : "escort", g_w.phase, g_w.stop, g_w.stops, g_hp, g_w.hpPct, g_w.progress, g_w.pushTeam,
        g_w.path[0] ? g_w.path : "-", g_w.sx, g_w.sy, g_w.sz, static_cast<unsigned>(g_path.size()));
    Log("escort: usage: !escort [status] | next | hp <n> | push <-100..100>");
    return true;
}
}  // namespace mi

bool ModesProtectedActor(const void* actor) { return mi::EscortIsSister(actor); }
}  // namespace coop
