#pragma once
// Wire layouts and host-side checks of the newer game modes (Hack and Hold, Little Sister escort / tug of war, Big
// Daddy juggernaut, infection). Pure code (no engine, no network): unit-tested in tests/coop_tests.cpp. The layouts
// are BioShock 1's (src/modewire.h there), on BS2's message ids 138-142.
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace coop {
// ---- Message ids (BS2; modes.cpp uses 130-137) ----
constexpr uint8_t kMsgHackHold = 138;      // host -> all: Hack and Hold machines (state / paths)
constexpr uint8_t kMsgEscort = 139;        // host -> all: the escorted Little Sister
constexpr uint8_t kMsgRoles = 140;         // host -> all: juggernaut / infected
constexpr uint8_t kMsgJuggDamage = 141;    // the juggernaut's copy -> host: a hit he took
constexpr uint8_t kMsgHackClaim = 142;     // a player's copy -> host: "I hacked machine i"

// ---- Mode ids and capability bits (modes_int.h Mode; wire_policy.h ModeCap) ----
// Mode numbers as carried in the round message: 0 off, 1 ffa, 2 tdm, 3 horde (every protocol-4 client), then the
// new ones, which need a Hello capability bit.
enum WireMode : uint8_t { kWmOff = 0, kWmFfa, kWmTdm, kWmHorde, kWmHackHold, kWmEscort, kWmTug, kWmJugg, kWmInfect, kWmModes };
// The classic mode a new one is built on (teams, spawns, bots, waves): Hack and Hold and tug of war on TDM, escort on
// Horde, juggernaut and infection on FFA.
inline uint8_t ModeBase(uint8_t m) {
    switch (m) {
        case kWmHackHold: case kWmTug: return kWmTdm;
        case kWmEscort: return kWmHorde;
        case kWmJugg: case kWmInfect: return kWmFfa;
        default: return m < kWmModes ? m : kWmOff;
    }
}
// A build with only the classic modes (COOP_CLASSIC_MODES_ONLY: the public release until the newer ones are
// hand-tested) offers off / FFA / TDM / Horde; the newer modes are left out of the menu, the commands and the ini.
#ifdef COOP_CLASSIC_MODES_ONLY
constexpr bool kClassicModesOnly = true;
#else
constexpr bool kClassicModesOnly = false;
#endif
inline bool ModeOffered(uint8_t m, bool classicOnly) { return m < kWmModes && (!classicOnly || m <= kWmHorde); }
// The Hello capability bits (wire_policy.h kCap*) a mode needs: 0 for off/ffa/tdm/horde.
inline uint32_t ModeNeedsCaps(uint8_t m) {
    switch (m) {
        case kWmHackHold: return 1u << 0;
        case kWmEscort: case kWmTug: return 1u << 1;
        case kWmJugg: return 1u << 2;
        case kWmInfect: return 1u << 3;
        default: return 0;
    }
}

// ---- Match start (modes.cpp warmup) ----
// Every joined player is on the match map: `onMap` of `peers` report it (with a fresh state) and the host's level sync
// is done. A guest that was already on that map reports it before it has loaded the host's fresh copy (BS1 2026-12-28,
// 1-Medical FFA: the round started while the guest was still loading and it spawned as a late joiner).
inline bool MatchAllArrived(uint32_t onMap, uint32_t peers, bool hostSyncOut) {
    return peers == 0 || (onMap >= peers && !hostSyncOut);
}

// ---- Hack and Hold, message 138 (host -> all) ----
// [ver=1][kind][roundId u16][n] then kind 0 (state): n x {kind, owner, flags, x, y, z (float)}.
//                                    kind 1 (paths): [first] then n x {len, bytes} (host object paths, <= 120 B).
constexpr uint8_t kHhWire = 1;
constexpr uint8_t kHhKindState = 0, kHhKindPaths = 1;
constexpr int kHhMaxMachines = 32;
constexpr size_t kHhMaxPath = 120;
enum HhMachineKind : uint8_t { kHhTurret = 0, kHhCamera = 1, kHhHealth = 2, kHhKinds };
constexpr uint8_t kHhFlagCapturing = 1;  // a bot is taking it (flags)
struct HhWireEntry {
    uint8_t kind, owner, flags;
    float x, y, z;
};
// Returns entries read (0..max) or -1 for a malformed buffer (wrong version/kind, sizes, owner, kind, coordinates).
int HackHoldParseState(const uint8_t* data, size_t len, uint16_t* roundId, HhWireEntry* out, int max);
size_t HackHoldWriteState(uint16_t roundId, const HhWireEntry* e, int n, uint8_t* out, size_t cap);
// Paths chunk: writes paths[first..first+count) (one over kHhMaxPath goes empty, never cut) while they fit; returns bytes, *written = n.
size_t HackHoldWritePaths(uint16_t roundId, const char* const* paths, int first, int count, uint8_t* out, size_t cap,
                          int* written);
// Reads a paths chunk into cb(index, text, len); -1 if malformed, else the number of paths.
using HhPathFn = void (*)(void* ctx, int index, const char* text, size_t len);
int HackHoldParsePaths(const uint8_t* data, size_t len, uint16_t* roundId, HhPathFn cb, void* ctx);
// Host check of a hack claim: the hacker is alive, within reach of the machine and not hacking too fast.
constexpr float kHhHackReach = 900.f;        // uu, hacker to machine (hack range + position lag)
constexpr uint32_t kHhMinHackGapMs = 2500;   // one player, between two captures
bool HackHoldPlausibleHack(float distance, bool hackerDead, uint32_t msSinceLastHack);
// Target rule of the turret/camera priority hook: may a machine owned by `owner` (0/1, 0xFF neutral) attack a
// player of `team` (0/1, 0xFF none)?
inline bool HackHoldMayAttack(uint8_t owner, uint8_t team) { return owner <= 1 && team <= 1 && owner != team; }
// Points of one score tick: every held machine scores its team `perMachine`.
void HackHoldPoints(const uint8_t* owners, int n, int perMachine, int points[2]);
// Hack claim, message 142 (a player's copy -> host): [ver=1][roundId u16][index]. The index is the machine's place
// in the host's list (message 138 order); the host checks reach, rate, team and life (HackHoldPlausibleHack).
struct HhClaim {
    uint16_t roundId = 0;
    uint8_t index = 0;
};
size_t HackHoldWriteClaim(const HhClaim& c, uint8_t* out, size_t cap);
bool HackHoldParseClaim(const uint8_t* data, size_t len, HhClaim* out);
// A held health station heals only its team (owner 0/1); a neutral one (0xFF) heals anyone. team 0xFF = no team.
inline bool HackHoldMayHeal(uint8_t owner, uint8_t team) { return owner > 1 || owner == team; }

// ---- Little Sister escort, message 139 (host -> all) ----
// [ver=1][mode][roundId u16][phase][hpPct][stop][stops][pushTeam][progress f32][sister xyz][goal xyz][pathLen][path]
// mode 0 = Horde escort (stops, she gathers at each), 1 = tug of war (TDM, she walks toward a team's base).
constexpr uint8_t kEsWire = 1;
constexpr uint8_t kEsModeHorde = 0, kEsModeTug = 1;
enum EsPhase : uint8_t { kEsNone = 0, kEsWalking = 1, kEsGathering = 2, kEsDelivered = 3, kEsDead = 4, kEsPhases };
constexpr int kEsMaxStops = 16;
constexpr size_t kEsMaxPath = 120;
constexpr size_t kEsFixed = 38;
struct EsWire {
    uint8_t mode = 0, phase = 0, hpPct = 0, stop = 0, stops = 0, pushTeam = 0xFF;
    uint16_t roundId = 0;
    float progress = 0.f;  // tug: -1 (at Red's base, Blue scores) .. +1 (at Blue's base, Red scores); Horde: 0..1 of the leg
    float sx = 0, sy = 0, sz = 0, gx = 0, gy = 0, gz = 0;
    char path[kEsMaxPath + 1] = {};  // the sister's host object path ("" = none yet)
};
size_t EscortWrite(const EsWire& w, uint8_t* out, size_t cap);
bool EscortParse(const uint8_t* data, size_t len, EsWire* out);
// Tug of war: the team with more living players within reach of her pushes (0/1), 0xFF on a tie or nobody.
inline uint8_t TugPushTeam(int red, int blue) { return red > blue ? 0 : blue > red ? 1 : 0xFF; }
// Tug of war: progress after `dt` seconds of `team` pushing at `rate` per second (Red pushes toward +1), clamped.
float TugStep(float progress, uint8_t team, float dt, float rate);
// Horde escort stops: from `n` candidate points (x,y,z triples) pick up to `want` stops, starting at the one nearest
// `start`, each next the farthest-reachable remaining point within [minGap, maxGap] of the previous (greedy, no
// repeats). Writes indices to `out`, returns the count.
int EscortPickStops(const float* pts, int n, const float start[3], int want, float minGap, float maxGap, int* out);
// Escort / tug walks (BS2: the host moves her over the spawn nodes): the fewest-links path from `from` to `to` over
// `links` (neighbour lists), both ends included; empty if none or an index is out of range.
std::vector<int> LinkPath(const std::vector<std::vector<int>>& links, int from, int to);
// The Little Sister's skeletal mesh (the escort / tug sister wears it; GA_ clips play on it).
constexpr const char* kSisterMeshPath = "GathererGirl.GathererGirl";
inline bool IsSisterMeshPath(const char* path) { return path && std::strcmp(path, kSisterMeshPath) == 0; }
// Guest: the replica of a host actor wears `localMesh` and the host's wears `hostMesh` (object paths, "" for none).
// True when the replica must take the Little Sister mesh: the host's is hers and the replica's is not (a matched
// actor of the same path keeps its own splicer mesh otherwise).
inline bool ReplicaNeedsSisterMesh(const char* hostMesh, const char* localMesh) {
    return IsSisterMeshPath(hostMesh) && !IsSisterMeshPath(localMesh);
}
// ---- Juggernaut / infection roles, message 140 (host -> all) ----
// [ver=1][mode][roundId u16][n][ids n bytes]. mode 0 = juggernaut (n 0..1: the juggernaut), 1 = infection (the
// infected). Ids are player ids (0..15) or bot ids; no duplicates.
constexpr uint8_t kRoWire = 1;
constexpr uint8_t kRoJugg = 0, kRoInfect = 1;
constexpr int kRoMaxIds = 32;
struct RoWire {
    uint8_t mode = 0;
    uint16_t roundId = 0;
    uint8_t n = 0;
    uint8_t ids[kRoMaxIds] = {};
};
size_t RolesWrite(const RoWire& w, uint8_t* out, size_t cap);
bool RolesParse(const uint8_t* data, size_t len, RoWire* out);
// ---- Juggernaut damage report, message 141 (the juggernaut's copy -> host) ----
// [ver=1][roundId u16][attacker][amount u16]: a PvP hit the juggernaut took (whole health points).
struct RoDamage {
    uint16_t roundId = 0;
    uint8_t attacker = 0;
    uint16_t amount = 0;
};
size_t RolesWriteDamage(const RoDamage& d, uint8_t* out, size_t cap);
bool RolesParseDamage(const uint8_t* data, size_t len, RoDamage* out);
// Host check of a report: amount 1..400 and no more than the juggernaut's max health (+10%) in this life.
inline bool JuggDamagePlausible(int amount, int lifeTotal, int maxHealth) {
    return amount >= 1 && amount <= 400 && maxHealth > 0 && lifeTotal + amount <= maxHealth + maxHealth / 10;
}
// Infection: who wins now. survivors = living-or-not uninfected participants, total = participants.
// 1 = the last survivor wins (3+ participants, one left), 2 = the infection took everyone, 0 = going on.
inline int InfectionOutcome(int survivors, int total) { return survivors == 0 && total >= 2 ? 2 : survivors == 1 && total >= 3 ? 1 : 0; }
// Juggernaut / infection hit rule: only hits across the role line count (the juggernaut on a hunter or back; an
// infected on a survivor or back).
inline bool RoleHitCounts(bool attackerHasRole, bool victimHasRole) { return attackerHasRole != victimHasRole; }
// The next juggernaut after `jugg` died: his player killer (0..199, not himself), else the hunter with the most damage
// this life (ids[i] dealt dealt[i]; ties: the first), else `fallback` (a random player). -1 if none.
inline int NextJuggernaut(int jugg, int killer, const int* ids, const int* dealt, int n, int fallback) {
    if (killer >= 0 && killer < 200 && killer != jugg) return killer;
    int best = -1, bd = 0;
    for (int i = 0; i < n; ++i)
        if (ids[i] != jugg && dealt[i] > bd) bd = dealt[i], best = ids[i];
    return best >= 0 ? best : fallback;
}
// "!pvp <arg>" (console / command file): what the argument asks for. Only on/1/off/0 change PvP; "scores" prints the
// scores and "reset" is reported (BS2 keeps no co-op PvP scores); anything else (a typo) prints the usage and changes
// nothing. Before, "!pvp scores" switched PvP off (anything not on/1 meant off).
enum PvpArg { kPvpArgStatus, kPvpArgOn, kPvpArgOff, kPvpArgScores, kPvpArgReset, kPvpArgUnknown };
inline PvpArg ParsePvpArg(const char* a) {
    if (!a || !*a || strcmp(a, "status") == 0) return kPvpArgStatus;
    if (strcmp(a, "on") == 0 || strcmp(a, "1") == 0) return kPvpArgOn;
    if (strcmp(a, "off") == 0 || strcmp(a, "0") == 0) return kPvpArgOff;
    if (strcmp(a, "scores") == 0) return kPvpArgScores;
    if (strcmp(a, "reset") == 0) return kPvpArgReset;
    return kPvpArgUnknown;
}
}  // namespace coop
