// Big Daddy Juggernaut and Infection (BS1 0.1.4 roles.cpp, rebuilt for BS2; docs/new-modes.md). Both run on the FFA
// base with no bots (bots do not follow the role rules).
//
// JUGGERNAUT: one player is the juggernaut: RoleJuggHealth x the mode's health, RoleJuggSpeed x his ground speed, his
// hits RoleJuggDamage x (applied on the victim's copy), a gold tag and marker everyone sees. In BS2 every player
// already is a Big Daddy (Subject Delta: drill, rivet gun), so he keeps the normal kit; the remote bodies stay splicer
// bodies (puppets.cpp: per-player body classes are not done). Only hits on him or by him count. His killer is next;
// with no player killer the hunter who did the most damage this life, else a random player; if he leaves, a random
// player. Points (the kills column): 1 per kill as him, RoleJuggKillPoints for killing him, 1 per
// RoleJuggDamagePerPoint damage dealt to him (his copy reports each hit he took, message 141; the host checks it:
// JuggDamagePlausible, the reporter is the juggernaut, the attacker a participant). The kill limit is the score limit.
// INFECTION: one random starter is infected (RoleInfectedHealth, RoleInfectedSpeed, RoleInfectedMelee on drill and
// melee stimuli, a green tag). Only hits across the sides count, and any survivor's death infects. InfectionOutcome:
// the last survivor of 3+ players wins; no survivor with 2+ players means the infection wins; at the time limit the
// survivors win. A round with one player never ends by itself (BS1 06437cc).
// Message 140 (host -> all, on change and every second): mode, round, the juggernaut / the infected.
#include "modes_int.h"
#include "modewire.h"
#include "net.h"
#include "wire_policy.h"

#include <windows.h>
#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "config.h"
#include "engine.h"
#include "log.h"
#include "net.h"
#include "scripthook.h"

namespace coop {
namespace mi {
namespace {
struct Settings {
    float juggHealth = 4.f, juggSpeed = 0.8f, juggDamage = 1.25f, infHealth = 1.5f, infSpeed = 1.1f, infMelee = 1.5f;
    int juggKillPoints = 3, juggDamagePerPoint = 100;
} g_ro;

std::set<int> g_ids;            // juggernaut (one) / the infected
uint16_t g_round = 0;
bool g_on = false;
DWORD g_lastSend = 0;
int g_lifeTotal = 0;            // host: damage reported for this juggernaut life
std::map<int, int> g_dealt;     // host: damage per hunter this life
std::map<int, int> g_dealtPart; // host: damage not yet turned into points
// local speed
void* g_speedPawn = nullptr;
float g_baseSpeed = -1.f;
float g_speedSet = -1.f;

bool Jugg() { return CurMode() == kJugg; }
bool Infect() { return CurMode() == kInfect; }
bool Has(int id) { return g_ids.count(id) != 0; }
int TheJugg() { return Jugg() && !g_ids.empty() ? *g_ids.begin() : -1; }
uint32_t Rand() {
    static uint32_t s = GetTickCount() ^ (GetCurrentProcessId() << 8);
    s ^= s << 13;
    s ^= s >> 17;
    s ^= s << 5;
    return s;
}
int RandomPlayer(int except) {
    std::vector<int> v;
    for (int id : PresentPids(false))
        if (id != except) v.push_back(id);
    return v.empty() ? -1 : v[Rand() % v.size()];
}
bool IsMelee(const char* stim) {
    if (!stim) return false;
    std::string s(stim);
    for (auto& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return s.find("melee") != std::string::npos || s.find("drill") != std::string::npos || s.find("wrench") != std::string::npos;
}

void Send() {
    if (!IsNetActive()) return;
    RoWire w;
    w.mode = Jugg() ? kRoJugg : kRoInfect;
    w.roundId = g_round;
    for (int id : g_ids)
        if (w.n < kRoMaxIds && id >= 0 && id < 256) w.ids[w.n++] = static_cast<uint8_t>(id);
    if (w.mode == kRoJugg && w.n > 1) w.n = 1;
    uint8_t b[5 + kRoMaxIds];
    const size_t n = RolesWrite(w, b, sizeof(b));
    if (n) SendMsg(kMsgRoles, b, n, kToAll, true);
}
void SetJugg(int id, const char* why) {
    g_ids.clear();
    if (id >= 0) g_ids.insert(id);
    g_lifeTotal = 0;
    g_dealt.clear();
    g_dealtPart.clear();
    if (id >= 0) FeedAll("Juggernaut: " + NameOf(id) + " (" + why + ") - hunt him down");
    Log("roles: juggernaut -> %d (%s)", id, why);
    Send();
}

void OnRoles(uint8_t from, const uint8_t* d, size_t n) {
    if (from != 0 || Host()) return;
    RoWire w;
    if (!RolesParse(d, n, &w)) return;
    std::set<int> ids;
    for (uint8_t i = 0; i < w.n; ++i) ids.insert(w.ids[i]);
    if (ids != g_ids) {
        const int me = LocalPid();
        if (Has(me) != (ids.count(me) != 0))
            BannerLocal(ids.count(me) ? (w.mode == kRoJugg ? "You are the JUGGERNAUT" : "You are INFECTED: spread it") : "You are a hunter again", 4000);
        Log("roles: %s now %u player(s)", w.mode == kRoJugg ? "juggernaut" : "infected", static_cast<unsigned>(ids.size()));
    }
    g_ids.swap(ids);
    g_round = w.roundId;
}

// Host: damage the juggernaut took from `attacker`.
void HostJuggDamage(int attacker, int amount) {
    const int j = TheJugg();
    if (j < 0 || attacker == j || attacker < 0 || attacker >= 200) return;
    const std::vector<int> present = PresentPids(false);
    if (std::find(present.begin(), present.end(), attacker) == present.end()) return;
    // Only an attacker whose hit on the juggernaut the host passed recently (net.cpp checks PvP hits in the relay).
    if (attacker != LocalPid() && !NetSawPvpHit(static_cast<uint8_t>(attacker), static_cast<uint8_t>(j), wire::kKillCreditMs)) {
        static DWORD said = 0;
        if (GetTickCount() - said > 5000) said = GetTickCount(), Log("roles: juggernaut damage report by %d refused: no recent hit seen", attacker);
        return;
    }
    const int juggMax
 = static_cast<int>(static_cast<float>(g_set.hp) * g_ro.juggHealth);
    if (!JuggDamagePlausible(amount, g_lifeTotal, juggMax)) {
        Log("roles: juggernaut damage report %d by %d refused (life total %d, max %d)", amount, attacker, g_lifeTotal, juggMax);
        return;
    }
    g_lifeTotal += amount;
    g_dealt[attacker] += amount;
    int& part = g_dealtPart[attacker];
    part += amount;
    if (g_ro.juggDamagePerPoint > 0)
        while (part >= g_ro.juggDamagePerPoint) part -= g_ro.juggDamagePerPoint, AddPoints(attacker, 1);
}
void OnJuggDamage(uint8_t from, const uint8_t* d, size_t n) {
    if (!Host() || !Jugg() || CurState() != kMatch) return;
    RoDamage r;
    if (!RolesParseDamage(d, n, &r) || r.roundId != g_round || static_cast<int>(from) != TheJugg()) return;
    HostJuggDamage(r.attacker, r.amount);
}

// BS2 recomputes the walking speed every frame in GamepadPlayerInput.PlayerInput:
//   Pawn.GroundSpeed = MovementSpeed * (Pawn.default.GroundSpeed + Pawn.GroundSpeedBonus)
// (live 19:51: a GroundSpeed write was undone each frame, 5000 log lines in 90 s, so it never moved anyone faster).
// The role scale goes into GroundSpeedBonus instead: (default + natural bonus) * scale - default. The natural bonus
// (tonics: ShockPawn.UpdateGroundSpeed from the GroundSpeed_Bonus stat) is taken again whenever the game changes it.
void ApplySpeed() {
    void* me = LocalPawnNow();
    if (!me) return;
    static void* defObj = nullptr;  // the pawn class's defaults (looked up once per pawn)
    if (me != g_speedPawn) g_speedPawn = me, g_baseSpeed = -1.f, g_speedSet = -1e9f, defObj = ClassDefaultObject(FindLoadedClass(ClassName(me).c_str()));
    const int ob = CheckedPropOffset(me, "GroundSpeedBonus", "FloatProperty", 4);
    const int og = CheckedPropOffset(me, "GroundSpeed", "FloatProperty", 4);
    if (ob < 0 || og < 0) return;
    if (!defObj) return;
    const float def = *reinterpret_cast<const float*>(static_cast<const uint8_t*>(defObj) + og);
    if (!(def > 0.f && def < 100000.f)) return;
    float& bonus = *reinterpret_cast<float*>(static_cast<uint8_t*>(me) + ob);
    if (g_speedSet < -1e8f || fabsf(bonus - g_speedSet) > 0.001f) g_baseSpeed = bonus;  // the game's own bonus (tonics)
    const int id = LocalPid();
    const float scale = !g_on ? 1.f : Jugg() && Has(id) ? g_ro.juggSpeed : Infect() && Has(id) ? g_ro.infSpeed : 1.f;
    const float want = scale == 1.f ? g_baseSpeed : (def + g_baseSpeed) * scale - def;
    if (fabsf(bonus - want) > 0.0001f) {
        bonus = want;
        static float logged = -1e9f;
        if (fabsf(want - logged) > 0.0001f)
            logged = want, Log("roles: ground speed x%.2f: GroundSpeedBonus %.3f (default %.3f, game bonus %.3f)", scale, want, def,
                               g_baseSpeed);
    }
    g_speedSet = want;
}

void ReadSettings() {
    const std::wstring ini = ConfigPath();
    auto f = [&](const wchar_t* k, float def, float lo, float hi) {
        wchar_t buf[32];
        GetPrivateProfileStringW(L"Match", k, L"", buf, 32, ini.c_str());
        float v = buf[0] ? static_cast<float>(_wtof(buf)) : def;
        return v < lo ? lo : v > hi ? hi : v;
    };
    g_ro.juggHealth = f(L"RoleJuggHealth", 4.f, 1.f, 20.f);
    g_ro.juggSpeed = f(L"RoleJuggSpeed", 0.8f, 0.3f, 2.f);
    g_ro.juggDamage = f(L"RoleJuggDamage", 1.25f, 0.1f, 10.f);
    g_ro.infHealth = f(L"RoleInfectedHealth", 1.5f, 0.5f, 10.f);
    g_ro.infSpeed = f(L"RoleInfectedSpeed", 1.1f, 0.3f, 2.f);
    g_ro.infMelee = f(L"RoleInfectedMelee", 1.5f, 0.1f, 10.f);
    g_ro.juggKillPoints = static_cast<int>(f(L"RoleJuggKillPoints", 3.f, 0.f, 100.f));
    g_ro.juggDamagePerPoint = static_cast<int>(f(L"RoleJuggDamagePerPoint", 100.f, 0.f, 10000.f));
}
}  // namespace

void RolesStart() {
    ReadSettings();
    RegisterMsgHandler(kMsgRoles, &OnRoles);
    RegisterMsgHandler(kMsgJuggDamage, &OnJuggDamage);
}

void RolesBegin(bool newRound) {
    g_on = true;
    if (!Host()) return;
    if (!newRound && !g_ids.empty()) return;
    ReadSettings();
    g_round = RoundId();
    g_ids.clear();
    const int first = RandomPlayer(-1);
    if (Jugg()) SetJugg(first, "picked at random");
    else {
        if (first >= 0) g_ids.insert(first), FeedAll("Infected: " + NameOf(first) + " - survive!");
        Log("roles: infection starter %d", first);
        Send();
    }
}

void RolesEnd() {
    if (g_on) Log("roles: round over");
    g_on = false;
    g_ids.clear();
    ApplySpeed();  // back to the base speed
    g_speedPawn = nullptr;
}

void RolesHostTick(float) {
    const DWORD now = GetTickCount();
    const std::vector<int> present = PresentPids(false);
    if (Jugg()) {
        const int j = TheJugg();
        if (j < 0 || std::find(present.begin(), present.end(), j) == present.end()) {
            const int next = RandomPlayer(-1);
            if (next >= 0 && next != j) SetJugg(next, "the juggernaut left");
        }
    } else {
        for (auto it = g_ids.begin(); it != g_ids.end();)  // the infected who left
            if (std::find(present.begin(), present.end(), *it) == present.end()) it = g_ids.erase(it);
            else ++it;
        if (g_ids.empty() && present.size() >= 2) {
            const int first = RandomPlayer(-1);
            if (first >= 0) g_ids.insert(first), FeedAll("Infected now: " + NameOf(first));
        }
    }
    if (now - g_lastSend >= 1000) g_lastSend = now, Send();
}

// Speed meter for the live check (`!roles status`): the top horizontal speed over the last 3 s, from the pawn's moves.
float g_topSpeed = 0.f, g_lastTop = 0.f;
DWORD g_topSince = 0;
// The walk test's steady speed: distance over time in each 2 s leg past its first 0.5 s (the start-up), per leg.
float g_legDist = 0.f, g_legTime = 0.f;
std::vector<float> g_legs;
DWORD g_legStart = 0;
void MeterSpeed(float dt) {
    static FVector was{};
    static void* pawn = nullptr;
    void* me = LocalPawnNow();
    if (!me || dt <= 0.f) return;
    const FVector at = ActorLocation(me);
    if (me == pawn) {
        const float d = sqrtf((at.X - was.X) * (at.X - was.X) + (at.Y - was.Y) * (at.Y - was.Y));
        const float v = d / dt;
        if (v < 5000.f && v > g_topSpeed) g_topSpeed = v;  // a teleport is no speed
        if (v < 5000.f && g_legStart && GetTickCount() - g_legStart >= 500) g_legDist += d, g_legTime += dt;
    }
    pawn = me, was = at;
    if (GetTickCount() - g_topSince > 3000) g_topSince = GetTickCount(), g_lastTop = g_topSpeed, g_topSpeed = 0.f;
}

// Walk test (`!roles walk <seconds> [axis]`, this copy): background test copies get no movement keys (the viewport takes
// no input unfocused), so the move is set where the autopilot steers: the controller's ProcessMove gets a newAccel along
// the pawn's facing (x axis), and the controller's aBaseY / aForward are held as a key press holds them (BS2 keeps them
// on the controller: PlayerInput has no aBaseY, "aBaseY NOT FOUND" 12-31). The walk physics clamps the pawn's speed
// to GroundSpeed. The meter's top speed is logged each second.
DWORD g_walkUntil = 0;
float g_walkAxis = 1.f;
std::map<void*, int> g_walkPm;  // ProcessMove function -> its newAccel offset
void* g_walkPc = nullptr;
void SetFloatProp(void* o, const char* name, float v) {
    const int off = o ? CheckedPropOffset(o, name, "FloatProperty", 4) : -1;
    if (off >= 0) *reinterpret_cast<float*>(static_cast<uint8_t*>(o) + off) = v;
}
bool OnWalkProcessMove(void* self, void* func, void* parms) {
    if (!g_walkUntil || self != g_walkPc || !parms) return false;
    auto it = g_walkPm.find(func);
    if (it == g_walkPm.end() || it->second < 0) return false;
    const LocalPlayer lp = ReadLocalPlayer();
    if (!lp.pawn) return false;
    const float a = lp.rotation.Yaw * 3.14159265f / 32768.f;
    *reinterpret_cast<FVector*>(static_cast<uint8_t*>(parms) + it->second) =
        FVector{cosf(a) * 2048.f * g_walkAxis, sinf(a) * 2048.f * g_walkAxis, 0.f};
    SetFloatProp(self, "aBaseY", 1200.f * g_walkAxis);
    SetFloatProp(self, "aForward", 1200.f * g_walkAxis);
    return false;
}
void HoldWalkAxis() {
    if (!g_walkUntil) return;
    const LocalPlayer lp = ReadLocalPlayer();
    bool hooked = false;
    if (lp.controller && EnsureScriptHook()) {
        g_walkPc = lp.controller;
        if (void* f = FindFunctionObject(lp.controller, L"ProcessMove")) {
            if (!g_walkPm.count(f)) {
                int off = FunctionParamOffset(lp.controller, L"ProcessMove", "newAccel");
                if (off < 0) off = FunctionParamOffset(lp.controller, L"ProcessMove", "NewAccel");
                g_walkPm[f] = off;
                if (off >= 0) HookScriptFunction(f, &OnWalkProcessMove);
                Log("roles: walk: %s.ProcessMove newAccel at +%d", ObjectPath(f).c_str(), off);
            }
            hooked = g_walkPm[f] >= 0;
        }
        SetFloatProp(lp.controller, "aBaseY", 1200.f * g_walkAxis);
    }
    const DWORD now = GetTickCount();
    // Legs of 2 s, forward then back (the walk stays on one stretch of floor; a wall ended a straight 8 s walk 12-31).
    if (!g_legStart) g_legStart = now, g_legDist = g_legTime = 0.f, g_legs.clear();
    if (now - g_legStart >= 2000 || now >= g_walkUntil) {
        if (g_legTime > 0.5f) {
            g_legs.push_back(g_legDist / g_legTime);
            Log("roles: walk: leg %u (axis %+.0f): %.0f uu/s steady", static_cast<unsigned>(g_legs.size()), g_walkAxis, g_legs.back());
        }
        g_walkAxis = -g_walkAxis, g_legStart = now, g_legDist = g_legTime = 0.f;
    }
    static DWORD said = 0;
    if (now - said < 1000 && now < g_walkUntil) return;
    said = now;
    void* in = lp.controller ? GetObjectProp(lp.controller, "PlayerInput") : nullptr;
    float ms = -1.f, gs = -1.f;
    const int om = in ? CheckedPropOffset(in, "MovementSpeed", "FloatProperty", 4) : -1;
    if (om >= 0) ms = *reinterpret_cast<const float*>(static_cast<const uint8_t*>(in) + om);
    const int og = lp.pawn ? CheckedPropOffset(lp.pawn, "GroundSpeed", "FloatProperty", 4) : -1;
    if (og >= 0) gs = *reinterpret_cast<const float*>(static_cast<const uint8_t*>(lp.pawn) + og);
    Log("roles: walk: top %.0f uu/s (last 3 s %.0f), MovementSpeed %.3f, GroundSpeed %.3f, axis %s", g_topSpeed, g_lastTop, ms, gs,
        hooked ? "held" : "NOT FOUND");
    if (now >= g_walkUntil) {
        std::vector<float> v = g_legs;
        std::sort(v.begin(), v.end());
        // the steady speed: the best legs' median (a leg into a wall is slow, never fast)
        const float best = v.empty() ? 0.f : v[v.size() - 1 - (v.size() - 1) / 4];
        Log("roles: walk test over: steady %.0f uu/s (%u legs, GroundSpeed %.0f)", best, static_cast<unsigned>(v.size()), gs);
        g_walkUntil = 0, g_legStart = 0;
    }
}
void OnPlayerTickPre(void*, void*) { HoldWalkAxis(); }

void RolesTick(float dt) {
    ApplySpeed();
    MeterSpeed(dt);
    HoldWalkAxis();
    // Taking the role: full health at the role's maximum (losing it: modes.cpp caps health at the normal maximum).
    static bool had = false;
    static uint16_t round = 0;
    const bool has = Has(LocalPid());
    if (round != g_round) round = g_round, had = false;
    if (has && !had)
        if (void* me = LocalPawnNow()) SetPawnHealth(me, MapHealth(), MapHealth()), Log("roles: my role: health %.0f", MapHealth());
    had = has;
}

bool RolesCheckOver(std::string& why, int16_t& winnerId) {
    if (Jugg()) {
        for (int id : PresentPids(false))
            if (g_set.killLimit > 0 && PointsOf(id) >= g_set.killLimit)
                return why = NameOf(id) + " reached " + std::to_string(g_set.killLimit) + " points", winnerId = static_cast<int16_t>(id), true;
        return false;  // the time limit: the FFA one (most points)
    }
    const std::vector<int> present = PresentPids(false);
    int survivors = 0, last = -1;
    for (int id : present)
        if (!Has(id)) ++survivors, last = id;
    const int out = InfectionOutcome(survivors, static_cast<int>(present.size()));
    if (out == 1) return why = "the last survivor: " + NameOf(last), winnerId = static_cast<int16_t>(last), true;
    if (out == 2) return why = "The infection took everyone.", winnerId = -1, true;
    if (g_set.timeLimitMin > 0 && StateRemainingMs() == 0) return why = "The survivors held out to the end!", winnerId = -1, true;
    return false;
}

int RolesAllowHit(int attacker, int victim) {
    if (attacker < 0 || victim < 0 || attacker == victim) return -1;
    if (Jugg()) {
        const int j = TheJugg();
        return RoleHitCounts(attacker == j, victim == j) ? 1 : 0;
    }
    return RoleHitCounts(Has(attacker), Has(victim)) ? 1 : 0;
}

float RolesHitScale(int attacker, int, const char* stimuli) {
    if (Jugg() && attacker >= 0 && attacker == TheJugg()) return g_ro.juggDamage;
    if (Infect() && attacker >= 0 && Has(attacker) && IsMelee(stimuli)) return g_ro.infMelee;
    return 1.f;
}

void RolesLocalHitTaken(int attacker, float dmg) {
    if (!Jugg() || LocalPid() != TheJugg() || attacker < 0 || attacker >= 200 || dmg < 1.f) return;
    const int amount = static_cast<int>((std::min)(400.f, dmg + 0.5f));
    if (Host()) {
        HostJuggDamage(attacker, amount);
        return;
    }
    RoDamage r;
    r.roundId = g_round;
    r.attacker = static_cast<uint8_t>(attacker);
    r.amount = static_cast<uint16_t>(amount);
    uint8_t b[6];
    if (RolesWriteDamage(r, b, sizeof(b))) SendMsg(kMsgJuggDamage, b, sizeof(b), kToHost, true);
}

void RolesOnDeath(int victim, int killer) {
    if (!Host()) return;
    if (Jugg()) {
        const int j = TheJugg();
        if (victim == j) {
            std::vector<int> ids, dealt;
            for (auto& kv : g_dealt) ids.push_back(kv.first), dealt.push_back(kv.second);
            const int fallback = RandomPlayer(j);
            const int next = NextJuggernaut(j, killer, ids.data(), dealt.data(), static_cast<int>(ids.size()), fallback);
            const bool killed = next == killer && killer >= 0;
            if (killed) AddPoints(killer, g_ro.juggKillPoints);
            if (next >= 0) SetJugg(next, killed ? "killed him" : g_dealt.count(next) ? "most damage to him" : "picked at random");
        } else if (killer == j) {
            AddPoints(j, 1);
        }
        return;
    }
    if (!Has(victim)) {
        g_ids.insert(victim);
        FeedAll("Infected: " + NameOf(victim));
        Send();
    }
}

float RolesHealthScale(int id) {
    if (!g_on) return 1.f;
    if (Jugg() && id == TheJugg()) return g_ro.juggHealth;
    if (Infect() && Has(id)) return g_ro.infHealth;
    return 1.f;
}

bool RolesTagColour(uint8_t id, uint32_t* c) {
    if (!g_on) return false;
    if (Jugg() && id == TheJugg()) return *c = IM_COL32(255, 200, 40, 255), true;
    if (Infect() && Has(id)) return *c = IM_COL32(120, 255, 90, 255), true;
    return false;
}

void RolesHud(std::string& top, std::vector<std::string>& lines) {
    const int me = LocalPid();
    char b[160];
    if (Jugg()) {
        const int j = TheJugg();
        snprintf(b, sizeof(b), "BIG DADDY JUGGERNAUT   %d points   juggernaut: %s", PointsOf(me), j < 0 ? "-" : j == me ? "YOU" : NameOf(j).c_str());
        top = b;
        if (j == me) lines.push_back("You are the juggernaut: everyone hunts you");
        return;
    }
    int infected = 0, survivors = 0;
    for (int id : PresentPids(false)) (Has(id) ? infected : survivors) += 1;
    snprintf(b, sizeof(b), "INFECTION   survivors %d / infected %d   you: %s", survivors, infected, Has(me) ? "INFECTED" : "survivor");
    top = b;
}

void RolesTags(std::vector<ModeTag>& out) {
    const int j = TheJugg();
    if (!Jugg() || j < 0 || j == LocalPid()) return;
    for (const PlayerPos& p : LivePlayers())
        if (p.id == j) {
            FVector at = p.at;
            at.Z += 120.f;
            out.push_back(ModeTag{at, "JUGGERNAUT " + NameOf(j), IM_COL32(255, 200, 40, 255), true});
        }
}

bool RolesCommand(const char* line) {
    if (strncmp(line, "roles", 5) != 0 || (line[5] != ' ' && line[5])) return false;
    const char* a = line[5] ? line + 6 : "";
    int id = -1;
    {
        float sec = 0.f, ax = 1.f;
        if (sscanf_s(a, "walk %f %f", &sec, &ax) >= 1) {  // test (this copy): hold the forward axis for <sec> s
            static bool hooked = false;
            if (!hooked) {
                hooked = true;
                RegisterEventHook("Engine.PlayerController.PlayerTick", &OnPlayerTickPre, true);
                RegisterEventHook("ShockGame.ShockPlayerController.PlayerTick", &OnPlayerTickPre, true);
            }
            g_walkAxis = ax < -2.f ? -2.f : ax > 2.f ? 2.f : ax;
            g_walkUntil = GetTickCount() + static_cast<DWORD>((sec < 0.f ? 0.f : sec > 60.f ? 60.f : sec) * 1000.f);
            Log("roles: CHEAT walk test: forward axis %.2f for %.0f s", g_walkAxis, sec);
            return true;
        }
    }
    if (sscanf_s(a, "jugg %d", &id) == 1) {  // test (host): make <id> the juggernaut
        if (Host() && Jugg()) Log("roles: CHEAT juggernaut %d", id), SetJugg(id, "test");
        return true;
    }
    if (sscanf_s(a, "infect %d", &id) == 1) {  // test (host): <id> is the only infected
        if (Host() && Infect()) {
            Log("roles: CHEAT infected = %d", id);
            g_ids.clear();
            g_ids.insert(id);
            Send();
        }
        return true;
    }
    std::string ids;
    for (int i : g_ids) ids += " " + std::to_string(i);
    Log("roles: %s round %u ids:%s, my health x%.2f", Jugg() ? "juggernaut" : Infect() ? "infection" : "off", g_round, ids.c_str(),
        RolesHealthScale(LocalPid()));
    if (void* me = LocalPawnNow()) {
        float gs = 0.f, gb = 0.f;
        const int og = CheckedPropOffset(me, "GroundSpeed", "FloatProperty", 4), ob = CheckedPropOffset(me, "GroundSpeedBonus", "FloatProperty", 4);
        if (og >= 0) gs = *reinterpret_cast<const float*>(static_cast<const uint8_t*>(me) + og);
        if (ob >= 0) gb = *reinterpret_cast<const float*>(static_cast<const uint8_t*>(me) + ob);
        Log("roles: speed: top %.0f uu/s over the last 3 s, GroundSpeed %.3f, GroundSpeedBonus %.3f", (std::max)(g_lastTop, g_topSpeed), gs, gb);
    }
    Log("roles: usage: !roles [status] | jugg <id> | infect <id> | walk <seconds> [axis]");
    return true;
}
}  // namespace mi
}  // namespace coop
