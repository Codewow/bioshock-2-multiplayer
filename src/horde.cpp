// Horde mode (modes.cpp runs the round): host-run waves of the map's own enemy classes, ADAM, and the ADAM shop.
//
// Waves (user decisions, BS1 2026-12-23, kept for BS2):
//   1-5   melee splicers only
//   6-7   melee 60%, pistol 40%
//   8-9   melee 40%, pistol 35%, heavy (machine gun, shotgun, leadhead...) 25%
//   10-11 melee 20%, pistol 30%, heavy 30%, Brutes 20%, plus 1 Big Daddy
//   12-14 melee 10%, pistol 30%, heavy 35%, Brutes 25%, plus 2 Big Daddies
//   15+   melee 5%, pistol 25%, heavy 40%, Brutes 30%, plus 2 + (wave-15)/3 Big Daddies (at most 4)
//   Count: HordeBase + 2(n-1), x(1 + 0.5 per extra player); at most HordeMaxAlive alive at once. A category the map
//   does not cook falls back to the next easier one (logged per wave).
// Big Daddies (Bouncer / Rosie / Rumbler, whichever the map has) are aggressive: every living player is a forced enemy
//   and they are ordered to attack. Health scales with the wave: BDHealthStart at BDHealthStartWave, smoothstep up to
//   the class's own (story) health at BDHealthFullWave.
// Enemy types are taken on demand: a wave looks up the classes its plan needs when it starts; its dead are removed when
//   the wave is cleared, so nothing of a type stays referenced between waves. Classes come from the map (BS2 cooks
//   SeekFree, one package per map: loading another map's types is not possible, see BS1's research in docs/modes.md).
// ADAM: AdamPerKill to the killer, AdamPerWave to every player when a wave is cleared (each copy keeps its own ADAM).
// Down: a player killed during a wave is down (invulnerable, body hidden) until the wave is cleared; when every player
//   is down the round ends. Shop: between waves (B, or it opens by itself at the clear), plasmids, tonics, health.
// Test cheats (logged CHEAT): !horde wave N, !horde clear, !horde adam N.
#include "modes.h"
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
#include "log.h"
#include "menu.h"
#include "nametags.h"
#include "net.h"
#include "puppets.h"
#include "rep.h"
#include "wire_str.h"

namespace coop {
namespace mi {
namespace {
constexpr uint8_t kMsgAward = 134;
enum Cat { kMelee, kPistol, kHeavy, kBrute, kBD, kCats };
const char* const kCatName[kCats] = {"melee", "pistol", "heavy", "brute", "bigdaddy"};

struct Enemy {
    void* a = nullptr;
    int cat = kMelee;
    DWORD spawned = 0, lastOrder = 0;
    DWORD contactTick = 0;  // spawn, last time within ContactDistance of a living player, or a hit on one
    DWORD hitTick = 0;      // spawn or last hit on a player
    FVector anchor{};       // where it stood when anchorTick was set (moving 200 uu resets it)
    DWORD anchorTick = 0;
    int rescues = 0;
    std::set<void*> forced;
};
std::vector<Enemy> g_enemies;
std::vector<void*> g_dead;  // corpses of this wave (removed at the clear)
int g_wave = 0, g_toSpawn = 0, g_bdToSpawn = 0, g_spawnedThisWave = 0;
DWORD g_interEnd = 0, g_nextSpawn = 0;
bool g_inWave = false;
int g_pct[kCats] = {};
std::map<int, std::vector<void*>> g_classes;  // cat -> classes for this wave
std::set<std::string> g_typesLoaded;
std::map<void*, int> g_classFails;  // spawned dead (11:15: every SpawnedMeleeThug<Weapon> variant on Ghetto): 2 -> not used
uint32_t g_clientInterMs = 0;
bool g_clearCheat = false;  // !horde clear ended this wave
int g_clientWave = 0;

#pragma pack(push, 1)
struct AwardMsg {
    int16_t adam;
    char why[40];
};
#pragma pack(pop)

uint32_t Rnd() {
    static uint32_t s = GetTickCount() * 2654435761u;
    s ^= s << 13;
    s ^= s >> 17;
    s ^= s << 5;
    return s;
}
float Dist(const FVector& a, const FVector& b) {
    const float dx = a.X - b.X, dy = a.Y - b.Y, dz = a.Z - b.Z;
    return sqrtf(dx * dx + dy * dy + dz * dz);
}

// DynamicLoadObject (script, on the local pawn): a class this map did not load, e.g. ShockAIClasses.SpawnedRosie on
// Atlantic Express (12:19: "no Big Daddy class on WelcomeBack").
void* LoadByPath(const std::string& path, const char* className) {
    LocalPlayer me = ReadLocalPlayer();
    void* cls = FindLoadedClass(className);
    if (!me.pawn || !cls || FunctionParmsSize(me.pawn, L"DynamicLoadObject") != 24) return nullptr;
    std::wstring w(path.begin(), path.end());
    struct {
        const wchar_t* data;
        int num, max;
        void* cls;
        uint32_t mayFail;
        void* ret;
    } p{w.c_str(), static_cast<int>(w.size() + 1), static_cast<int>(w.size() + 1), cls, 1u, nullptr};
    static_assert(sizeof(p) == 24, "DynamicLoadObject parms");
    CallFunction(me.pawn, L"DynamicLoadObject", &p, sizeof(p));
    Log("horde: load %s (%s) -> %s", path.c_str(), className, p.ret ? ObjectPath(p.ret).c_str() : "none");
    return p.ret;
}
bool Plain(const std::string& n) { return n.find('_') == std::string::npos; }
std::vector<void*> ClassesFor(int cat) {
    std::vector<void*> out;
    auto add = [&](const char* prefix, bool plainOnly, const char* without) {
        for (void* c : LoadedClasses(prefix)) {
            const std::string n = ObjectName(c);
            if (plainOnly && !Plain(n)) continue;
            if (without && n.find(without) != std::string::npos) continue;
            out.push_back(c);
        }
    };
    switch (cat) {
    case kMelee:  // the SpawnedMeleeThug<Weapon> classes are not pawns (spawned dead on every map, 12:05-12:28)
        add("SpawnedMeleeThug", true, nullptr);
        out.erase(std::remove_if(out.begin(), out.end(), [](void* c) { return ObjectName(c) != "SpawnedMeleeThug"; }), out.end());
        break;
    case kPistol: add("SpawnedHumanAggressorPistol", true, nullptr); break;
    case kHeavy:
        add("SpawnedHumanAggressor", true, "Pistol");
        add("SpawnedLeadhead", true, nullptr);
        add("SpawnedGrenadier", true, nullptr);
        add("SpawnedHoudini", true, nullptr);
        add("SpawnedSpider", true, nullptr);
        add("SpawnedAssassin", true, nullptr);
        break;
    case kBrute:
        add("SpawnedBrute", true, nullptr);
        if (out.empty()) add("SpawnedBrute", false, "Intro");
        break;
    case kBD:
        for (const char* p : {"SpawnedBouncer", "SpawnedRosie", "SpawnedRumbler", "SpawnedMadDaddy"}) add(p, true, nullptr);
        if (out.empty())
            for (const char* p : {"SpawnedBouncer", "SpawnedRosie", "SpawnedRumbler", "SpawnedMadDaddy"}) add(p, false, "Ranged");
        if (out.empty()) add("SpawnedBigSister", true, nullptr);  // Persephone: Sinclair's daddies, else a Big Sister
        break;
    }
    // Scripted variants are not wave material; nor are classes that spawned dead twice, nor a Brute or Big Daddy whose own
    // mesh this map has not loaded (12:34: a SpawnedMadDaddyShotgun on Siren Alley would have been a splicer).
    out.erase(std::remove_if(out.begin(), out.end(), [](void* c) {
                  if (g_classFails.count(c) && g_classFails[c] >= 2) return true;
                  const std::string n = ObjectName(c);
                  bool own = false;
                  if (!MeshForClass(n, &own) && own) {
                      static std::set<std::string> told;
                      if (told.insert(n + "@" + CurrentMapName()).second) Log("horde: %s left out: its mesh is not loaded on this map", n.c_str());
                      return true;
                  }
                  return n.find("Intro") != std::string::npos || n.find("Quest") != std::string::npos ||
                         n.find("Lemming") != std::string::npos || n.find("Gatherer") != std::string::npos ||
                         n.find("Flashlight") != std::string::npos || n.find("HandCart") != std::string::npos ||
                         n.find("Weapon") != std::string::npos;  // SpawnedRosieRangedWeapon is not a pawn
              }),
              out.end());
    return out;
}

void PlanWave(int n) {
    int p[kCats] = {};
    if (n <= 5) p[kMelee] = 100;
    else if (n <= 7) p[kMelee] = 60, p[kPistol] = 40;
    else if (n <= 9) p[kMelee] = 40, p[kPistol] = 35, p[kHeavy] = 25;
    else if (n <= 11) p[kMelee] = 20, p[kPistol] = 30, p[kHeavy] = 30, p[kBrute] = 20;
    else if (n <= 14) p[kMelee] = 10, p[kPistol] = 30, p[kHeavy] = 35, p[kBrute] = 25;
    else p[kMelee] = 5, p[kPistol] = 25, p[kHeavy] = 40, p[kBrute] = 30;
    // Classes of another map can come back at the same address: failures count per level.
    static std::string failsLevel;
    if (failsLevel != LevelKey()) failsLevel = LevelKey(), g_classFails.clear();
    g_classes.clear();
    for (int c = 0; c < kCats; ++c) g_classes[c] = ClassesFor(c);
    // An empty category goes to the nearest one the map has, easier first (Gulag, Siren Alley, Fontaine Futuristics and
    // Dionysus Park have no melee thugs: 12:24-12:29 their wave 1 had no types and was "cleared" at once).
    std::string fb;
    for (int c = kBrute; c >= kMelee; --c)
        if (p[c] && g_classes[c].empty()) {
            int to = -1;
            for (int d = 1; d < kBD && to < 0; ++d) {
                if (c - d >= 0 && !g_classes[c - d].empty()) to = c - d;
                else if (c + d < kBD && !g_classes[c + d].empty()) to = c + d;
            }
            if (to < 0) continue;
            p[to] += p[c];
            fb += std::string(" ") + kCatName[c] + "->" + kCatName[to];
            p[c] = 0;
        }
    // Easy shares (melee, pistol) moved to the heavy splicers (GalleryCarousel has neither: 12-27 02:22 its wave 1 had
    // Assassins): before wave 10 only the plain SpawnedHumanAggressor heavies take them (no Assassin, Houdini, Spider,
    // Leadhead or Grenadier), so the ramp to the tough splicers stays as designed.
    if (n < 10 && (fb.find("melee->heavy") != std::string::npos || fb.find("pistol->heavy") != std::string::npos)) {
        auto& h = g_classes[kHeavy];
        std::vector<void*> plain;
        for (void* c : h)
            if (ObjectName(c).rfind("SpawnedHumanAggressor", 0) == 0) plain.push_back(c);
        if (!plain.empty() && plain.size() < h.size()) {
            h.swap(plain);
            fb += " (plain heavies only)";
        }
    }
    memcpy(g_pct, p, sizeof(p));
    int players = 0;
    for (auto& pp : LivePlayers()) (void)pp, ++players;
    players = (std::max)(1, players);
    g_toSpawn = static_cast<int>((g_set.hordeBase + 2 * (n - 1)) * (1.f + 0.5f * (players - 1)));
    g_bdToSpawn = n < 10 ? 0 : n <= 11 ? 1 : n <= 14 ? 2 : (std::min)(4, 2 + (n - 15) / 3);
    if (g_classes[kBD].empty() && g_bdToSpawn) {
        Log("horde: wave %d: no Big Daddy class on %s; the wave plays without one", n, CurrentMapName().c_str());
        g_bdToSpawn = 0;
    }
    std::string types;
    for (int c = 0; c < kCats; ++c)
        for (void* cls : g_classes[c])
            if ((c == kBD ? g_bdToSpawn : p[c]) > 0) {
                const std::string nm = ObjectName(cls);
                types += " " + nm;
                if (g_typesLoaded.insert(nm).second) Log("horde: type %s taken on demand for wave %d", nm.c_str(), n);
            }
    Log("horde: wave %d plan: %d enemies (melee %d%% pistol %d%% heavy %d%% brute %d%%) + %d Big Daddies, %d player(s)%s; types:%s",
        n, g_toSpawn, p[kMelee], p[kPistol], p[kHeavy], p[kBrute], g_bdToSpawn, players,
        fb.empty() ? "" : (", fallback" + fb).c_str(), types.c_str());
}

float BdHealth(int wave, float story) {
    if (g_set.bdStart <= 0 || story <= 0.f) return story;
    if (wave <= g_set.bdStartWave) return (std::min)(static_cast<float>(g_set.bdStart), story);
    if (wave >= g_set.bdFullWave) return story;
    float t = static_cast<float>(wave - g_set.bdStartWave) / static_cast<float>(g_set.bdFullWave - g_set.bdStartWave);
    t = t * t * (3.f - 2.f * t);
    return g_set.bdStart + (story - g_set.bdStart) * t;
}

bool SpawnOne(int cat) {
    auto& v = g_classes[cat];
    if (v.empty()) return false;
    void* cls = v[Rnd() % v.size()];
    auto players = LivePlayers();
    if (players.empty()) return false;
    FVector at{};
    bool ok = false;
    for (int tries = 0; tries < 6 && !ok; ++tries) {
        const PlayerPos& p = players[Rnd() % players.size()];
        if (!PointAround(p.at, 1200.f, 3200.f, at)) continue;
        ok = true;
        for (const PlayerPos& q : players) ok &= Dist(q.at, at) > 900.f;
    }
    if (!ok) {
        const PlayerPos& p = players[Rnd() % players.size()];
        ok = PointAround(p.at, 900.f, 5000.f, at);
    }
    if (!ok) return false;
    at.Z += 60.f;
    void* a = SpawnAiAt(cls, at, static_cast<int>(Rnd() & 0xFFFF));
    if (!a) {
        Log("horde: spawn of %s failed at (%.0f, %.0f, %.0f)", ObjectName(cls).c_str(), at.X, at.Y, at.Z);
        return false;
    }
    SetBoolProp(a, "bDoNotTakeAnyDamage", false);
    if (PawnHealth(a) <= 0.f) {
        // Spawned this way, a pawn's health is set later by its AI setup (11:12: every melee thug read 0 here). Its
        // MaxHealth, else a per-type default.
        static const float kDefault[kCats] = {100.f, 100.f, 150.f, 600.f, 1500.f};
        const int off = CheckedPropOffset(a, "MaxHealth", "FloatProperty", 4);
        float hp = off >= 0 ? *reinterpret_cast<const float*>(static_cast<const uint8_t*>(a) + off) : 0.f;
        if (hp <= 1.f) hp = kDefault[cat];
        SetPawnHealth(a, hp, hp);
    }
    if (PawnHealth(a) <= 0.f || !ActorLive(a)) {
        // Not a pawn at all (the SpawnedMeleeThug<Weapon> classes: health 0, no controller, no MaxHealth): dropped at once.
        const bool pawn = IsA(a, "Pawn");
        const int n = g_classFails[cls] += pawn ? 1 : 2;
        Log("horde: %s spawned dead (pawn %d, health %.0f, live %d, controller %s): removed%s", ObjectName(cls).c_str(), pawn ? 1 : 0, PawnHealth(a), ActorLive(a) ? 1 : 0,
            ActorLive(a) && GetObjectProp(a, "Controller") ? ClassName(GetObjectProp(a, "Controller")).c_str() : "-", n >= 2 ? " (not used again)" : "");
        RemoveActor(a);
        if (n >= 2) {
            v.erase(std::remove(v.begin(), v.end(), cls), v.end());
            if (v.empty() && cat != kMelee) Log("horde: no %s class left on this map", kCatName[cat]);
        }
        return false;
    }
    Enemy e;
    e.a = a;
    e.cat = cat;
    e.spawned = e.contactTick = e.hitTick = e.anchorTick = GetTickCount();
    e.anchor = ActorLocation(a);
    if (cat == kBD) {
        const float story = PawnHealth(a);
        const float hp = BdHealth(g_wave, story);
        SetPawnHealth(a, hp, hp);
        Log("horde: Big Daddy %s: health %.0f (story %.0f) at wave %d, mesh %s", ObjectPath(a).c_str(), hp, story, g_wave,
            GetObjectProp(a, "Mesh") ? ObjectPath(GetObjectProp(a, "Mesh")).c_str() : "(none)");
    }
    g_enemies.push_back(e);
    ++g_spawnedThisWave;
    return true;
}

void Award(int player, int adam, const char* why) {
    if (player < 0 || player >= 200 || adam <= 0) return;
    const int me = IsNetActive() ? LocalPlayerId() : 0;
    if (player == me) {
        AddLocalAdam(adam, why);
        return;
    }
    AwardMsg m{static_cast<int16_t>(adam), {}};
    wire::Put(m.why, why);  // a label that does not fit goes empty, never cut
    SendMsg(kMsgAward, &m, sizeof(m), static_cast<uint8_t>(player), true);
}
void OnAward(uint8_t from, const uint8_t* d, size_t n) {
    if (from != 0 || n < sizeof(AwardMsg)) return;
    AwardMsg m;
    memcpy(&m, d, sizeof(m));
    if (!wire::Terminated(m.why)) return;
    AddLocalAdam(m.adam, m.why);
}

void ClearWaveDead() {
    int n = 0;
    for (void* c : g_dead)
        if (ActorLive(c)) RemoveActor(c), ++n;
    g_dead.clear();
    if (n) Log("horde: %d corpse(s) of wave %d removed (their types are no longer referenced)", n, g_wave);
}

void StartWave(int n) {
    g_wave = n;
    g_spawnedThisWave = 0;
    PlanWave(n);
    g_inWave = true;
    g_interEnd = 0;
    g_nextSpawn = GetTickCount() + 1500;
    FeedAll("Wave " + std::to_string(n) + (g_bdToSpawn ? "  (Big Daddies!)" : ""));
    ModesShopClose();
}

// Every few seconds: hunt the nearest player; Big Daddies get every player as a forced enemy.
bool IsMarkedEnemy(const void* a);  // below, with the marks
void OrderEnemies() {
    const DWORD now = GetTickCount();
    auto players = LivePlayers();
    if (players.empty()) return;
    for (Enemy& e : g_enemies) {
        if (!e.a || !ActorLive(e.a) || PawnHealth(e.a) <= 0.f) continue;
        const FVector at = ActorLocation(e.a);
        const PlayerPos* best = nullptr;
        float bd = 1e30f;
        for (const PlayerPos& p : players)
            if (Dist(at, p.at) < bd) bd = Dist(at, p.at), best = &p;
        // Stuck / lost: far from every player for 40 s -> moved closer (twice), then removed.
        // Stuck-enemy rescue (BS1's tested Horde settings, [Horde] in coop.ini): no player within ContactDistance and no
        // hit on one for StuckEnemySeconds (40 s), or near a player but neither moving 200 uu nor hitting anyone for
        // StuckEnemySeconds + 20 s (60 s). Teleported 600-1200 uu from the nearest player and given that player as a
        // forced enemy (RescueForcedEnemy); after StuckRescues teleports (2) the next one removes it. RedlightChurch
        // 12-27 19:37: the last of wave 3 stood 2600 uu off for 8 minutes, out of its path network's reach.
        if (bd <= g_set.contactDist) e.contactTick = now;
        if (Dist(at, e.anchor) > 200.f) e.anchor = at, e.anchorTick = now;
        if (g_set.stuckMs > 0) {
            const DWORD sm = static_cast<DWORD>(g_set.stuckMs);
            const bool idle = now - e.anchorTick >= sm + 20000 && now - e.hitTick >= sm + 20000;
            const bool out = now - e.contactTick >= sm && now - e.hitTick >= sm;
            // A marked last enemy that hit no player for StuckEnemySeconds + 20 s (60 s) while the bots hunt it: a
            // teleporting one (Houdini splicers, RedlightChurch wave 9 round 17: 9 minutes, two Assassins kept
            // escaping the hunt) resets contact and its anchor by itself, so neither rule above ever held.
            const bool evasive = !out && !idle && now - e.hitTick >= sm + 20000 && now - e.anchorTick < sm &&
                                 IsMarkedEnemy(e.a) && now - e.spawned >= sm + 20000;
            if (out || idle || evasive) {
                const char* why = out ? "out of contact" : idle ? "idle near a player" : "evading the hunt";
                const DWORD since = now - (out ? (std::max)(e.contactTick, e.hitTick) : (std::max)(e.anchorTick, e.hitTick));
                FVector to{};
                if (e.rescues < g_set.stuckRescues && best && PointAround(best->at, 600.f, 1200.f, to)) {
                    ++e.rescues;
                    to.Z += 60.f;
                    const int moved = MoveActorTo(e.a, to, false) || MoveActorTo(e.a, to, true);
                    if (g_set.rescueForced && best->actor && !e.forced.count(best->actor)) {
                        void* t = best->actor;
                        CallFunction(e.a, L"AddForcedEnemy", &t, sizeof(t));
                        e.forced.insert(t);
                    }
                    Log("horde: rescued stuck enemy %s (%s %u s, %.0f uu from the nearest player): moved (try %d of %d) -> %d",
                        ObjectPath(e.a).c_str(), why, since / 1000u, bd, e.rescues, g_set.stuckRescues, moved);
                    e.contactTick = e.hitTick = e.anchorTick = now;
                    e.anchor = ActorLocation(e.a);
                    e.lastOrder = 0;
                } else {
                    Log("horde: stuck enemy %s (%s %u s) after %d rescues: removed", ObjectPath(e.a).c_str(), why, since / 1000u,
                        e.rescues);
                    RemoveActor(e.a);
                    e.a = nullptr;
                    continue;
                }
            }
        }
        if (now - e.lastOrder < 5000 || !best || !best->actor) continue;
        e.lastOrder = now;
        if (e.cat == kBD)
            for (const PlayerPos& p : players)
                if (p.actor && !e.forced.count(p.actor)) {
                    void* t = p.actor;
                    CallFunction(e.a, L"AddForcedEnemy", &t, sizeof(t));
                    e.forced.insert(t);
                }
        struct {
            void* target;
            int32_t force;
        } parms{best->actor, 0};
        if (FunctionParmsSize(e.a, L"AttackSpecifiedTarget") == static_cast<int>(sizeof(parms)))
            CallFunction(e.a, L"AttackSpecifiedTarget", &parms, sizeof(parms));
    }
}

}  // namespace

// ---- shared with modes.cpp -------------------------------------------------------------------------------------------
std::map<void*, std::pair<int, DWORD>> g_hordeLastHit;
void HordeNoteHit(void* e, int attacker) {
    if (attacker >= 0 && HordeIsEnemy(e)) g_hordeLastHit[e] = {attacker, GetTickCount()};
}

// Host: a Horde enemy hit a player (local pawn or a body on this copy): contact for the stuck-enemy rescue.
void HordeNoteEnemyHitPlayer(void* enemy) {
    if (!enemy || !Host()) return;
    for (Enemy& e : g_enemies)
        if (e.a == enemy) e.hitTick = e.contactTick = GetTickCount();
}

// ---- last-enemy markers (BS1's MarkLastEnemies) -------------------------------------------------------------------------
// When a wave's remaining enemies (alive + still to spawn) drop to N or fewer (waves 1-9: 1, 10-24: 3, 25+: 5), every living
// one gets a red marker drawn through walls by the overlay. The host picks them every 500 ms and sends message 137 (host
// object paths + positions); guests follow the matching replica (RepFindByHostPath), else the sent position.
namespace {
constexpr uint8_t kMsgMarks = 137;
struct Mark {
    void* actor;
    std::string path;
    FVector loc;
};
std::vector<Mark> g_marks;  // game thread
DWORD g_marksRecv = 0;
bool g_marksSent = false;
bool IsMarkedEnemy(const void* a) {
    for (const Mark& m : g_marks)
        if (m.actor == a) return true;
    return false;
}
int MarkCountForWave(int w) { return w >= 25 ? 5 : w >= 10 ? 3 : 1; }
void SendMarks(bool reliable) {
    if (!IsNetActive()) return;
    std::vector<uint8_t> b{static_cast<uint8_t>(g_marks.size())};
    for (const Mark& m : g_marks) {
        const uint8_t* f = reinterpret_cast<const uint8_t*>(&m.loc);
        b.insert(b.end(), f, f + sizeof(FVector));
        const size_t n = wire::Fits(m.path, 120) ? m.path.size() : 0;  // over 120: empty (the mark keeps its spot), never cut
        b.push_back(static_cast<uint8_t>(n));
        b.insert(b.end(), m.path.begin(), m.path.begin() + static_cast<long>(n));
    }
    SendMsg(kMsgMarks, b.data(), b.size(), kToAll, reliable);
}
void PickMarks() {
    std::vector<Mark> marks;
    const int n = g_set.markLast && g_inWave ? MarkCountForWave(g_wave) : 0;
    int left = g_toSpawn + g_bdToSpawn;
    for (const Enemy& e : g_enemies) left += e.a ? 1 : 0;
    if (n > 0 && left <= n)
        for (const Enemy& e : g_enemies)
            if (e.a && ActorLive(e.a) && PawnHealth(e.a) > 0.f) marks.push_back(Mark{e.a, ObjectPath(e.a), ActorLocation(e.a)});
    if (marks.size() != g_marks.size() && !marks.empty()) {
        Log("horde: marking the last %u enemies of wave %d (threshold %d)", static_cast<unsigned>(marks.size()), g_wave, n);
        for (const Mark& m : marks) Log("horde:   last enemy %s at (%.0f, %.0f, %.0f)", m.path.c_str(), m.loc.X, m.loc.Y, m.loc.Z);
    }
    g_marks.swap(marks);
    if (!g_marks.empty()) SendMarks(false), g_marksSent = true;
    else if (g_marksSent) SendMarks(true), g_marksSent = false;
}
void OnMarksMsg(uint8_t from, const uint8_t* p, size_t n) {
    if (from != 0 || Host() || n < 1) return;
    const size_t count = p[0];
    if (count > 16) return;
    size_t i = 1;
    std::vector<Mark> marks;
    for (size_t k = 0; k < count; ++k) {
        if (i + sizeof(FVector) + 1 > n) return;
        Mark m{};
        memcpy(&m.loc, p + i, sizeof(FVector));
        i += sizeof(FVector);
        const size_t len = p[i++];
        if (i + len > n || !wire::BodyOk(p + i, len, 120)) return;
        m.path.assign(reinterpret_cast<const char*>(p + i), len);
        i += len;
        if (!std::isfinite(m.loc.X) || !std::isfinite(m.loc.Y) || !std::isfinite(m.loc.Z)) continue;
        marks.push_back(m);
    }
    if (marks.size() != g_marks.size() && !marks.empty())
        Log("horde: the host marks the last %u enemies", static_cast<unsigned>(marks.size()));
    g_marks.swap(marks);
    g_marksRecv = GetTickCount();
}
}  // namespace

// Every frame, both sides: positions of the marked enemies (the replica here when it is found).
void HordeMarkTags(std::vector<ModeTag>& out) {
    if (!Host() && GetTickCount() - g_marksRecv > 3000) g_marks.clear();
    for (Mark& m : g_marks) {
        void* a = Host() ? m.actor : RepFindByHostPath(m.path);
        if (a && ActorLive(a) && PawnHealth(a) > 0.f) m.loc = ActorLocation(a);
        else if (Host()) continue;
        FVector at = m.loc;
        at.Z += 100.f;
        out.push_back(ModeTag{at, "[ LAST ENEMY ]", IM_COL32(255, 60, 50, 255), true});
    }
}
// The autopilot's Horde hunt: the nearest marked enemy, or (host) the nearest live one when nothing died for 30 s.
bool HordeHuntTarget(const FVector& from, FVector& at, void*& actor) {
    float bd = 1e30f;
    bool any = false;
    for (const Mark& m : g_marks) {
        // A marked enemy that died here since the last mark list is no target (round 16: the hunt goal named an enemy
        // already dead until the next list came). On the host a mark's actor is always known; on a guest a replica not
        // found yet is hunted at the host's last place for it.
        void* a = Host() ? m.actor : RepFindByHostPath(m.path);
        if (a && (!ActorLive(a) || PawnHealth(a) <= 0.f)) continue;
        if (!a && Host()) continue;
        const FVector l = a ? ActorLocation(a) : m.loc;
        if (Dist(from, l) < bd) bd = Dist(from, l), at = l, actor = a, any = true;
    }
    if (any || !Host() || !g_inWave) return any;
    static DWORD lastCount = 0, since = 0;
    const DWORD n = static_cast<DWORD>(g_enemies.size()) + static_cast<DWORD>(g_spawnedThisWave) * 1000u;
    if (n != lastCount) lastCount = n, since = GetTickCount();
    if (GetTickCount() - since < 30000) return false;
    for (const Enemy& e : g_enemies)
        if (e.a && ActorLive(e.a) && PawnHealth(e.a) > 0.f) {
            const FVector l = ActorLocation(e.a);
            if (Dist(from, l) < bd) bd = Dist(from, l), at = l, actor = e.a, any = true;
        }
    return any;
}

void HordeBegin() {
    if (!Host()) return;
    for (Enemy& e : g_enemies)
        if (e.a) RemoveActor(e.a);
    g_enemies.clear();
    ClearWaveDead();
    g_wave = 0;
    g_inWave = false;
    g_interEnd = GetTickCount() + static_cast<DWORD>(g_set.countdownSec * 1000) + 3000;
    g_hordeLastHit.clear();
    Log("horde: round begins (first wave in %d s)", g_set.countdownSec + 3);
}
void HordeEnd() {
    if (!Host()) {
        g_marks.clear();
        ModesShopClose();
        return;
    }
    int n = 0;
    for (Enemy& e : g_enemies)
        if (e.a && ActorLive(e.a)) RemoveActor(e.a), ++n;
    g_enemies.clear();
    ClearWaveDead();
    g_inWave = false;
    g_interEnd = 0;
    ModesShopClose();
    if (n) Log("horde: %d enemies removed (round over)", n);
    g_marks.clear();
    if (g_marksSent) SendMarks(true), g_marksSent = false;
}
std::vector<void*> HordeLiveEnemies() {
    std::vector<void*> v;
    for (const Enemy& e : g_enemies)
        if (e.a && ActorLive(e.a) && PawnHealth(e.a) > 0.f) v.push_back(e.a);
    return v;
}
bool HordeIsEnemy(const void* a) {
    for (const Enemy& e : g_enemies)
        if (e.a == a) return true;
    for (void* c : g_dead)
        if (c == a) return true;
    return false;
}
void HordeEnemyKilled(void* a, int killer) {
    if (killer >= 0 && killer < 200) {
        Award(killer, g_set.adamPerKill, "Horde kill");
        CountKill(killer);
    }
    (void)a;
}
int HordeWaveForMsg() { return g_wave; }
int HordeAliveForMsg() {
    int n = 0;
    for (const Enemy& e : g_enemies) n += e.a ? 1 : 0;
    return n + g_toSpawn + g_bdToSpawn;
}
uint32_t HordeIntermissionMs() { return g_interEnd > GetTickCount() ? g_interEnd - GetTickCount() : 0; }

void HordeHostTick(float) {
    const DWORD now = GetTickCount();
    if (!g_inWave) {
        if (g_interEnd && now >= g_interEnd) StartWave(g_wave + 1);
        return;
    }
    // Deaths
    for (Enemy& e : g_enemies) {
        if (!e.a) continue;
        if (ActorLive(e.a) && PawnHealth(e.a) > 0.f) continue;
        int killer = kModeAi;
        auto it = g_hordeLastHit.find(e.a);
        if (it != g_hordeLastHit.end() && now - it->second.second < 15000) killer = it->second.first;
        HordeEnemyKilled(e.a, killer);
        if (ActorLive(e.a)) g_dead.push_back(e.a);
        g_hordeLastHit.erase(e.a);
        e.a = nullptr;
    }
    g_enemies.erase(std::remove_if(g_enemies.begin(), g_enemies.end(), [](const Enemy& e) { return !e.a; }), g_enemies.end());
    // Spawns
    if ((g_toSpawn > 0 || g_bdToSpawn > 0) && now >= g_nextSpawn && static_cast<int>(g_enemies.size()) < g_set.hordeMaxAlive) {
        g_nextSpawn = now + 1200;
        // Big Daddies come in the second half of the wave.
        const bool bdTime = g_bdToSpawn > 0 && (g_toSpawn <= g_spawnedThisWave || g_toSpawn == 0);
        if (bdTime) {
            if (SpawnOne(kBD)) --g_bdToSpawn;
            else g_bdToSpawn = 0;
        } else if (g_toSpawn > 0) {
            int r = static_cast<int>(Rnd() % 100), cat = kMelee;
            for (int c = 0; c < kBD; ++c) {
                if (r < g_pct[c]) {
                    cat = c;
                    break;
                }
                r -= g_pct[c];
            }
            // An empty category: the nearest one with classes, easier first (Gulag and Siren Alley have no melee thugs).
            if (g_classes[cat].empty())
                for (int d = 1; d < kBD; ++d) {
                    if (cat - d >= 0 && !g_classes[cat - d].empty()) { cat -= d; break; }
                    if (cat + d < kBD && !g_classes[cat + d].empty()) { cat += d; break; }
                }
            if (SpawnOne(cat)) --g_toSpawn;
            else if (g_classes[cat].empty()) {
                bool any = false;
                for (int c = 0; c < kBD; ++c) any |= !g_classes[c].empty();
                if (!any) {
                    Log("horde: no enemy class left on %s for wave %d", CurrentMapName().c_str(), g_wave);
                    g_toSpawn = 0;
                }
            }
        }
    }
    static DWORD lastMarks = 0;
    if (now - lastMarks > 500) lastMarks = now, PickMarks();
    static DWORD lastOrder = 0;
    if (now - lastOrder > 1000) {
        lastOrder = now;
        OrderEnemies();
    }
    // Wave clear
    if (g_toSpawn <= 0 && g_bdToSpawn <= 0 && g_enemies.empty()) {
        g_inWave = false;
        g_interEnd = now + static_cast<DWORD>(g_set.hordeIntermission * 1000);
        FeedAll("Wave " + std::to_string(g_wave) + " cleared! +" + std::to_string(g_set.adamPerWave) + " ADAM. Shop open (B)");
        // Every player on the map gets the bonus, down players too (they are back now).
        Award(IsNetActive() ? LocalPlayerId() : 0, g_set.adamPerWave, "wave cleared");
        for (const PlayerState& r : RemotePlayers())
            if (_stricmp(r.map.c_str(), CurrentMapName().c_str()) == 0) Award(r.id, g_set.adamPerWave, "wave cleared");
        ReviveAll();
        ClearWaveDead();
        PickMarks();
        Log("horde: wave %d cleared; next in %d s%s", g_wave, g_set.hordeIntermission, g_clearCheat ? " (CHEAT clear: wave flow only)" : "");
        g_clearCheat = false;
    }
}

void HordeOnLocalDown() { ModesShopClose(); }
void HordeClientRound(int wave, uint32_t intermissionMs) {
    if (wave != g_clientWave && intermissionMs == 0) ModesShopClose();
    // the wave number of the HUD ("HORDE wave N"), as the host sent it (round 9: the guests' wave was never logged)
    // and the wave's end here: the host's intermission starting (a cleared wave)
    if (wave != g_clientWave || ((intermissionMs != 0) != (g_clientInterMs != 0) && intermissionMs != 0))
        Log("horde: wave %d from the host (HUD), %s", wave, intermissionMs ? "intermission" : "in wave");
    g_clientWave = wave;
    g_clientInterMs = intermissionMs;
}

// ==== ADAM shop ===================================================================================================================
namespace {
struct Item {
    const char* label;
    int kind;  // 0 plasmid, 1 tonic, 2 health, 3 refill
    const char* name;
    int price;
};
const Item kItems[] = {
    {"Incinerate!", 0, "IncinerationBasicPlasmid", 60},
    {"Winter Blast", 0, "WinterBlastBasicPlasmid", 70},
    {"Telekinesis", 0, "TelekinesisBasicPlasmid", 60},
    {"Cyclone Trap", 0, "CycloneTrapBasicPlasmid", 80},
    {"Insect Swarm", 0, "SwarmBasicPlasmid", 90},
    {"Hypnotize", 0, "HypnotizeBasicPlasmid", 100},
    {"Decoy", 0, "DecoyBasicPlasmid", 50},
    {"Security Command", 0, "SecurityCommandBasicPlasmid", 70},
    {"Armored Shell", 1, "ArmoredShell_Tonic", 60},
    {"Armored Shell 2", 1, "ArmoredShell2_Tonic", 100},
    {"Headshot Damage Bonus", 1, "HeadshotDamageBonus_Tonic", 70},
    {"Bloodlust", 1, "Bloodlust_Tonic", 80},
    {"Electric Flesh", 1, "ElectricFlesh_Tonic", 60},
    {"Walking Inferno", 1, "WalkingInferno_Tonic", 80},
    {"Static Discharge", 1, "StaticDischarge_Tonic", 80},
    {"Sharpened Drill", 1, "SharpenedDrill_Tonic", 50},
    {"EVE Saver", 1, "EveSaver_Tonic", 60},
    {"Max health +25", 2, nullptr, 60},
    {"Refill health, EVE and ammo", 3, nullptr, 25},
};
constexpr int kItemCount = static_cast<int>(sizeof(kItems) / sizeof(kItems[0]));
std::mutex g_shopMu;
int g_buy = -1;            // queued purchase (render -> game thread)
std::string g_shopNote;    // last result (game -> render)
std::set<int> g_owned;     // items bought this round
uint16_t g_ownedRound = 0;
int g_hpBonus = 0;
int g_plasmidSlots = 1, g_tonicSlots = 0;
int g_adamShown = 0;
bool g_availShown = false;
volatile bool g_shopAvail = false;  // ShopAvailableNow() as of the last game frame (read from the window thread)

// Tonics are "plasmids" on gene tracks 1-3 (plasmids are track 0): GetTrackForPlasmid names the track, the next free
// slot of that track is unlocked when needed, TestEquipPlasmid(name, slot) puts it there, IsPlasmidEquipped checks.
int TonicTrack(void* pawn, const FNameValue& nv) {
    uint8_t p[12] = {};
    memcpy(p, &nv, sizeof(nv));
    return FunctionParmsSize(pawn, L"GetTrackForPlasmid") == 9 && CallFunction(pawn, L"GetTrackForPlasmid", p, 9) ? p[8] : -1;
}
bool IsEquipped(void* pawn, const FNameValue& nv) {
    uint8_t p[12] = {};
    memcpy(p, &nv, sizeof(nv));
    return CallFunction(pawn, L"IsPlasmidEquipped", p, sizeof(p)) && (p[8] & 1);
}
int TrackInt(void* pawn, const wchar_t* fn, int track) {
    uint8_t p[8] = {};
    p[0] = static_cast<uint8_t>(track);
    return CallFunction(pawn, fn, p, sizeof(p)) ? *reinterpret_cast<int32_t*>(p + 4) : -1;
}
bool EquipTonic(const char* name, int) {
    LocalPlayer me = ReadLocalPlayer();
    FNameValue nv;
    if (!me.pawn || !LookupName(name, nv)) return false;
    uint8_t a[8] = {};
    memcpy(a, &nv, sizeof(nv));
    CallFunction(me.pawn, L"TestAddAvailablePlasmid", a, sizeof(a));
    const int track = TonicTrack(me.pawn, nv);
    const int used = TrackInt(me.pawn, L"NumEquippedPlasmids", track);
    int slots = TrackInt(me.pawn, L"GetNumTrackSlots", track);
    for (int i = 0; i < 4 && slots <= used; ++i) {
        int32_t t = track;
        CallFunction(me.pawn, L"TestUnlockTrackSlot", &t, sizeof(t));
        slots = TrackInt(me.pawn, L"GetNumTrackSlots", track);
    }
    uint8_t e[12] = {};
    memcpy(e, &nv, sizeof(nv));
    const int32_t slot = used < 0 ? 0 : used;
    memcpy(e + 8, &slot, 4);
    CallFunction(me.pawn, L"TestEquipPlasmid", e, sizeof(e));
    const bool eq = IsEquipped(me.pawn, nv);
    Log("horde: tonic %s: track %d, %d equipped of %d slots, slot %d -> equipped %d", name, track, used, slots, slot, eq);
    return eq;
}
}  // namespace

int HordeHealthBonus() { return g_hpBonus; }

bool ShopAvailableNow() {
    if (CurMode() != kHorde || CurState() != kMatch || ModesLocalDown()) return false;
    const uint32_t inter = Host() ? HordeIntermissionMs() : g_clientInterMs;
    return inter > 0;
}

void ShopGameTick() {
    if (RoundId() != g_ownedRound) {  // a new round: the shop starts over
        g_ownedRound = RoundId();
        g_owned.clear();
        g_hpBonus = 0;
        g_plasmidSlots = 1;
        g_tonicSlots = 0;
    }
    const bool avail = ShopAvailableNow();
    g_shopAvail = avail;
    if (avail && !g_availShown) {  // the wave was cleared: the shop opens by itself
        if (!ModesShopVisible()) ModesShopToggle();
    }
    if (!avail && ModesShopVisible()) ModesShopClose();
    g_availShown = avail;
    int buy;
    {
        std::lock_guard<std::mutex> l(g_shopMu);
        buy = g_buy;
        g_buy = -1;
        g_adamShown = LocalAdam();
    }
    if (buy < 0 || buy >= kItemCount) return;
    const Item& it = kItems[buy];
    std::string note;
    const int adam = LocalAdam();
    if (!avail) note = "The shop is closed during a wave";
    else if ((it.kind == 0 || it.kind == 1) && g_owned.count(buy)) note = std::string(it.label) + ": already bought";
    else if (adam < it.price) note = "Not enough ADAM for " + std::string(it.label);
    else {
        bool ok = false;
        LocalPlayer me = ReadLocalPlayer();
        if (it.kind == 0) ok = AddPlasmid(it.name, g_plasmidSlots < 8 ? g_plasmidSlots++ : 7);
        else if (it.kind == 1) ok = EquipTonic(it.name, g_tonicSlots++);
        else if (it.kind == 2) {
            g_hpBonus += 25;
            if (me.pawn) SetPawnHealth(me.pawn, MapHealth(), MapHealth());
            ok = true;
        } else if (it.kind == 3) {
            if (me.pawn) SetPawnHealth(me.pawn, MapHealth(), MapHealth());
            float eve = 200.f;
            if (me.pawn) CallFunction(me.pawn, L"AddBioAmmo", &eve, sizeof(eve));
            TopUpAmmo();
            ok = true;
        }
        if (ok) {
            AddLocalAdam(-it.price, it.label);
            if (it.kind <= 1) g_owned.insert(buy);
            note = std::string("Bought ") + it.label;
        } else {
            note = std::string(it.label) + ": could not be given on this map";
        }
    }
    Log("horde: shop: %s", note.c_str());
    std::lock_guard<std::mutex> l(g_shopMu);
    g_shopNote = note;
}
}  // namespace mi
bool DebugEquipTonic(const char* name) { return mi::EquipTonic(name, 0); }  // !tonic <name> (tests)

using namespace mi;

bool ModesShopAvailable() { return g_shopAvail; }
bool ModesShopVisible() { return MenuVisible() && MenuPage() == 1; }
void ModesShopToggle() {
    if (ModesShopVisible()) SetMenuPage(-1);
    else if (g_shopAvail) SetMenuPage(1);
}
void ModesShopClose() {
    if (ModesShopVisible()) SetMenuPage(-1);
}
void DrawModesShop() {
    int adam;
    std::string note;
    {
        std::lock_guard<std::mutex> l(g_shopMu);
        adam = g_adamShown;
        note = g_shopNote;
    }
    ImGuiIO& io = ImGui::GetIO();
    // Below the mode's HUD lines (top 70 px), scrolling when the screen is short (960x540 test windows).
    const float top = 70.f, h = (std::min)(640.f, io.DisplaySize.y - top - 10.f);
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, top), ImGuiCond_Always, ImVec2(0.5f, 0.f));
    ImGui::SetNextWindowSize(ImVec2(440.f, h), ImGuiCond_Always);
    ImGui::Begin("ADAM shop  (B / Esc to close)", nullptr, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings);
    ImGui::Text("ADAM: %d", adam);
    ImGui::SameLine();
    ImGui::TextDisabled("  next wave in %u s", (Host() ? HordeIntermissionMs() : g_clientInterMs) / 1000);
    const char* heads[] = {"Plasmids", "Gene tonics", "Health"};
    int lastKind = -1;
    for (int i = 0; i < kItemCount; ++i) {
        const Item& it = kItems[i];
        const int group = it.kind >= 2 ? 2 : it.kind;
        if (group != lastKind) {
            ImGui::SeparatorText(heads[group]);
            lastKind = group;
        }
        const bool owned = it.kind <= 1 && g_owned.count(i);
        char label[96];
        snprintf(label, sizeof(label), "%s%s##%d", it.label, owned ? "  (owned)" : "", i);
        ImGui::BeginDisabled(owned || adam < it.price);
        if (ImGui::Button(label, ImVec2(330.f, 0.f))) {
            std::lock_guard<std::mutex> l(g_shopMu);
            g_buy = i;
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::Text("%d", it.price);
    }
    if (!note.empty()) {
        ImGui::Separator();
        ImGui::TextWrapped("%s", note.c_str());
    }
    ImGui::End();
}

// ---- commands (tests: every cheat is logged as CHEAT) -------------------------------------------------------------------------------
namespace mi {
bool HordeCommand(const char* line) {
    if (strncmp(line, "horde ", 6) != 0) return false;
    const char* a = line + 6;
    if (!strncmp(a, "wave ", 5) && Host()) {
        const int n = atoi(a + 5);
        Log("CHEAT horde: jump to wave %d", n);
        for (Enemy& e : g_enemies)
            if (e.a) RemoveActor(e.a);
        g_enemies.clear();
        StartWave((std::max)(1, n));
    } else if (!strcmp(a, "clear") && Host()) {
        Log("CHEAT horde: clear wave %d (%u alive, %d+%d to spawn)", g_wave, static_cast<unsigned>(g_enemies.size()), g_toSpawn, g_bdToSpawn);
        g_toSpawn = g_bdToSpawn = 0;
        g_clearCheat = true;  // the wave's end is logged as the cheat's (a wave-flow test, not combat)
        for (Enemy& e : g_enemies)
            if (e.a && ActorLive(e.a)) KillEnemyLocally(e.a);
    } else if (!strncmp(a, "spawn ", 6) && Host()) {  // !horde spawn melee|pistol|heavy|brute|bigdaddy
        int cat = -1;
        for (int c = 0; c < kCats; ++c)
            if (!strcmp(a + 6, kCatName[c])) cat = c;
        if (cat < 0) return true;
        if (g_classes[cat].empty()) g_classes[cat] = ClassesFor(cat);
        Log("CHEAT horde: spawn one %s -> %d", kCatName[cat], SpawnOne(cat));
    } else if (!strncmp(a, "kill ", 5) && Host()) {  // !horde kill N: N enemies die as if the host killed them
        int n = atoi(a + 5);
        const int me = IsNetActive() ? LocalPlayerId() : 0;
        Log("CHEAT horde: kill %d as player %d", n, me);
        for (Enemy& e : g_enemies)
            if (n > 0 && e.a && ActorLive(e.a)) {
                g_hordeLastHit[e.a] = {me, GetTickCount()};
                KillEnemyLocally(e.a);
                --n;
            }
    } else if (!strcmp(a, "bring") && Host()) {  // !horde bring: Big Daddies to ~400 uu from the host, same floor (test)
        LocalPlayer me = ReadLocalPlayer();
        int k = 0;
        for (Enemy& e : g_enemies) {
            if (e.cat != kBD || !e.a || !ActorLive(e.a) || !me.pawn) continue;
            bool ok = false;
            for (int d = 0; d < 8 && !ok; ++d, ++k) {
                const float ang = static_cast<float>(k % 8) * 0.785398f;
                const FVector at{me.location.X + 400.f * cosf(ang), me.location.Y + 400.f * sinf(ang), me.location.Z + 10.f};
                ok = MoveActorTo(e.a, at, false);
                if (ok) Log("CHEAT horde: bring %s to (%.0f, %.0f, %.0f)", ObjectPath(e.a).c_str(), at.X, at.Y, at.Z);
            }
        }
    } else if (!strncmp(a, "load ", 5)) {  // !horde load <Package.Object> [Class]: DynamicLoadObject (test)
        char path[128] = {}, cn[64] = "Class";
        sscanf_s(a + 5, "%127s %63s", path, 128u, cn, 64u);
        LoadByPath(path, cn);
    } else if (!strncmp(a, "tonic ", 6)) {  // !horde tonic <Name_Tonic>: equip it here (test)
        Log("CHEAT horde: tonic %s -> %d", a + 6, EquipTonic(a + 6, 0));
    } else if (!strncmp(a, "adam ", 5)) {
        Log("CHEAT horde: +%d ADAM", atoi(a + 5));
        AddLocalAdam(atoi(a + 5), "CHEAT");
    } else if (!strncmp(a, "buy ", 4)) {  // !horde buy <item index>: what the shop button does
        std::lock_guard<std::mutex> l(g_shopMu);
        g_buy = atoi(a + 4);
    } else if (!strcmp(a, "status")) {
        Log("horde: wave %d in wave %d, %u alive, %d+%d to spawn, intermission %u ms, hp bonus %d, owned %u", g_wave, g_inWave,
            static_cast<unsigned>(g_enemies.size()), g_toSpawn, g_bdToSpawn, HordeIntermissionMs(), g_hpBonus,
            static_cast<unsigned>(g_owned.size()));
    } else {
        return false;
    }
    return true;
}

void StartHorde() {
    RegisterMsgHandler(kMsgAward, &OnAward);
    RegisterMsgHandler(kMsgMarks, &OnMarksMsg);
}
}  // namespace mi
}  // namespace coop
