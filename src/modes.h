#pragma once
// Match modes (after BioShock 1's pvpmodes/arena/pvpmatch/loadout, rebuilt for BS2): Team Deathmatch, Free-for-all
// and Horde. Host-authoritative round system, in-game bots (host-run splicers, not separate clients), a shared damage
// table for players and bots, random respawns, a Horde wave director and an ADAM shop. Design notes: modes.cpp header
// and docs/modes.md. Messages 130-137; the new modes (hackhold.cpp, escort.cpp, roles.cpp) 138-142, docs/new-modes.md.
//
// Story safety: a mode only ever starts from "!match" / the F10 menu, on the map that start opened, and switches off
// on any other level change. Nothing that starts a mode is written to coop.ini (only the menu's last choices).
#include <cstdint>
#include <string>
#include <vector>

#include "engine.h"

namespace coop {
void StartModes();                 // from StartSession, before StartNet
void UpdateModes(float dt);        // game thread, every frame
bool ModesCommand(const char* line);  // "match ...", "round ...", "bots ...", "horde ...", "shop ..."

// ---- state (game thread) ---------------------------------------------------------------------------
int ModesMode();        // 0 off, 1 ffa, 2 tdm, 3 horde: a mode is running on this copy's map
bool ModesAny();        // a mode is running here (any round state)
bool ModesArena();      // FFA or TDM running
bool ModesHorde();      // Horde running
bool DebugEquipTonic(const char* name);  // tests: TestAddAvailablePlasmid + slot + TestEquipPlasmid
bool ModesPvpOn();      // player hits on bodies count (FFA/TDM, not in countdown/results)
bool ModesLocalDown();  // Horde: the local player is down until the wave is cleared

// ---- combat hooks (combat.cpp, game thread) --------------------------------------------------------
// Participant ids: 0-3 players, 200+ bots, -1 an AI that is not a bot / unknown, -2 the world.
constexpr int kModeAi = -1, kModeWorld = -2;
int ModesBotIdOf(const void* actor);          // host: bot pawn; guest: replica of a bot; else -1
int ModesBotIdByHostPath(const char* path);   // bot id for a host object path, else -1
bool ModesAllowHit(int attacker, int victim);  // false: teammates (TDM), spawn protection, down, countdown
// Damage one hit does to a player or a bot (the shared table). stimId: StimuliSetName. measured: what the game's
// own damage code took (used when the table does not know the stimuli). *head: a head/neck bone was hit.
float ModesDamage(const std::string& stimId, const FNameValue& hiBone, const FNameValue& loBone, bool melee,
                  float measured, bool* head, int attacker = -1);
// The local player takes a mode hit of `dmg` from `attacker` (health, death, respawn, kill message).
// attackerActor: the pawn / machine that hit (Hack and Hold rules for turrets and bots); fromHost: the hit came from the
// host's world (a body hit), not this copy's own.
void ModesLocalHit(float dmg, int attacker, bool head, const char* what, void* attackerActor = nullptr, bool fromHost = false);
// Hack and Hold: a machine of the mode (turret, camera, security bot it called) that its rules govern.
bool ModesMachineOwned(void* actor);
bool ModesMachineMayHitBot(void* machine, int botId);  // host
// Hack and Hold (world.cpp): the local player's hack ended `result` on `obj`; true = the mode took it (not shared).
bool ModesHackHoldHack(void* obj, const char* result);
bool ModesHackHoldRunning();
// Hack and Hold: one of the mode's machines (turret, camera, station) on this copy.
bool ModesHackHoldMachine(const void* actor);
// Escort / tug of war: the mode's Little Sister (host pawn or a guest's replica of it): no hit lands on her.
bool ModesProtectedActor(const void* actor);
// Host: a bot or Horde enemy took `dmg` from participant `attacker` (kill credit).
void ModesNoteEnemyHit(void* enemy, int attacker, float dmg);
// Host, Hack and Hold: a held machine's hit on a bot (its kill is the holding team's, not a spawn death).
void ModesNoteMachineHit(void* enemy, void* machine);

// ---- puppets / tags (game thread) ------------------------------------------------------------------
// Team colour for a remote player's tag (IM_COL32 layout); false: no team colour.
bool ModesTagColor(uint8_t playerId, uint32_t* colour);
struct ModeTag {
    FVector at;
    std::string name;
    uint32_t colour;
    bool always = false;  // drawn at any distance, clamped to the screen edge (Horde last-enemy markers)
};
void ModesExtraTags(std::vector<ModeTag>& out);  // bots (name + team colour), Horde last-enemy markers
// Horde, host: an enemy hit a player on this copy (contact for the stuck-enemy rescue).
void ModesNoteEnemyHitPlayer(void* enemy);
// Horde, autopilot: where to hunt when a wave stalls (the marked last enemies; host: any after 30 s without a kill).
bool ModesHordeHuntTarget(const FVector& from, FVector& at, void*& actor);

// ---- render thread ---------------------------------------------------------------------------------
void DrawModesHud();                    // score line, timers, wave, ADAM, scoreboard
void DrawModesMenuSection();            // inside the F10 window: match setup (host) / match state (guest)
bool ModesShopVisible();
bool ModesShopAvailable();
void ModesShopToggle();
void ModesShopClose();
void DrawModesShop();                   // the ADAM shop window (only while visible)
void ModesMenuGameTick();
// Server listing: the match rules of the running FFA/TDM (kill limit, time limit in minutes; 0 = none).
void ModesListingRules(int* killLimit, int* timeLimitMin);               // game thread (UpdateMenu): runs the menu's match start / stop
}  // namespace coop
