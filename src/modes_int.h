#pragma once
// Internal state shared by modes.cpp (rounds, arena, bots, damage) and horde.cpp (waves, ADAM shop).
#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

#include "engine.h"
#include "modes.h"
#include "player_cap.h"

namespace coop {
namespace mi {
// The numbers are modewire.h WireMode (the round message carries them). New modes run on a classic base mode
// (ModeBase): Hack and Hold and tug of war on TDM, escort on Horde, juggernaut and infection on FFA.
enum Mode : uint8_t { kOff = 0, kFfa = 1, kTdm = 2, kHorde = 3, kHackHold = 4, kEscort = 5, kTug = 6, kJugg = 7, kInfect = 8, kModes };
enum State : uint8_t { kIdle = 0, kWarmup, kCountdown, kMatch, kResults, kStates };

struct Settings {
    std::string map = "Ghetto";
    int mode = kTdm;
    int killLimit = 20;      // FFA: a player's kills, TDM: a team's
    int timeLimitMin = 10;   // 0 = none
    int warmupSec = 6;       // after every player is on the map
    int countdownSec = 5;
    int resultsSec = 12;
    int hp = 250;            // FFA/TDM max health for players and bots (user: ~5-6 rivets, 2 headshots)
    int bots = -1;           // -1 auto (fill to botFill participants), 0 off, N
    int botFill = 4;
    int respawnMs = 2500;    // bots
    int protectMs = 2000;    // players after a respawn
    int hordeHp = 100;
    int hordeIntermission = 25;
    int hordeBase = 6;
    int hordeMaxAlive = 12;
    int bdStart = 600, bdStartWave = 10, bdFullWave = 20;  // Big Daddy health by wave (smoothstep to story health)
    int adamPerKill = 10, adamPerWave = 40;
    // [Horde] stuck-enemy rescue and last-enemy markers (BS1's tested values)
    int stuckMs = 40000;        // StuckEnemySeconds (0 = off)
    int stuckRescues = 2;       // StuckRescues
    bool rescueForced = true;   // RescueForcedEnemy
    float contactDist = 2000.f; // ContactDistance
    bool markLast = true;       // MarkLastEnemies
    // [Coop] MaxPlayers=4, [PvP] MaxPlayers=16 (FFA/TDM), [PvP] HordeMaxPlayers=8 (player_cap.h)
    coop::PlayerLimits limits;
};
extern Settings g_set;

bool Host();
void CountKill(int player);  // Horde: a kill on the scoreboard
int CurMode();   // running mode here (kOff if none)
int CurState();
int CurWave();
uint16_t RoundId();
float MapHealth();  // max health of this mode (players)

// Navigation points used for spawns (largest connected part of the level's path network).
const std::vector<FVector>& SpawnNodes();
// A spawn point minD..maxD uu from `center` (random among the candidates). False if none.
bool PointAround(const FVector& center, float minD, float maxD, FVector& out);
// Living players (host: own pawn + remote players on this map), with their ids; down players left out.
struct PlayerPos {
    int id;
    FVector at;
    void* actor;  // local pawn or the player's body here
};
std::vector<PlayerPos> LivePlayers();
void* SpawnAiAt(void* cls, const FVector& at, int yaw);  // dressed (mesh) if the class has none
void RemoveActor(void* a);                               // Destroy + its weapons (waits for the frame start inside a game event)
bool RemoveLevelAi(void* a);                             // false: waiting already. A level AI: also waits until it is quiet (wire::AiRemovalStep)
void PumpRemovals();                                     // every frame: the removals that waited
float PawnHealth(void* p);
void SetPawnHealth(void* p, float hp, float maxHp);  // maxHp <= 0: keep MaxHealth
void FeedAll(const std::string& line);              // host: every copy's feed
std::string NameOf(int id);
void* FindClassByName(const char* name);
std::vector<void*> LoadedClasses(const char* prefix);  // ShockAIClasses classes whose name starts with prefix
int LocalAdam();
void AddLocalAdam(int n, const char* why);
void GiveLoadout(bool horde);  // weapons, ammo, plasmids for this mode (local player)
bool AddPlasmid(const char* name, int slot);  // available + equipped in slot (unlocking slots)
void TopUpAmmo();

// ---- horde.cpp --------------------------------------------------------------------------------------
void HordeBegin();            // host + clients: a Horde round starts (state countdown)
void HordeEnd();              // round over / mode off: remove enemies
void HordeHostTick(float dt);  // host, state match
bool HordeIsEnemy(const void* a);
std::vector<void*> HordeLiveEnemies();  // host: the living wave enemies
void HordeEnemyKilled(void* a, int killer);
int HordeWaveForMsg();
int HordeAliveForMsg();
uint32_t HordeIntermissionMs();
void HordeOnLocalDown();
int HordeHealthBonus();  // max health bought in the shop (this match)
// modes.cpp: players' down state (Horde)
bool AllPlayersDown();   // host: every present player is down
void ReviveAll();        // host: the wave was cleared; every copy's downed player is back
void HordeClientRound(int wave, uint32_t intermissionMs);  // every copy, from the round message
void HordeNoteHit(void* e, int attacker);
void HordeNoteEnemyHitPlayer(void* enemy);
void HordeMarkTags(std::vector<ModeTag>& out);
bool HordeHuntTarget(const FVector& from, FVector& at, void*& actor);
extern unsigned long g_reequipAt;  // GetTickCount() when the first plasmid is put in hand again (0: none)
extern bool g_reequipAgain;       // set with a loadout: the re-equip also runs 5 s and 17 s after the first
void EquipFirstPlasmid();
void* MeshForClass(const std::string& className, bool* needsOwnMesh);  // null + needsOwnMesh: not loaded here
bool HordeCommand(const char* line);  // "horde ..." test commands
void StartHorde();
bool ShopAvailableNow();
void ShopGameTick();  // game thread: run queued purchases

// ---- shared with the new modes (hackhold.cpp, escort.cpp, roles.cpp) --------------------------------------
constexpr uint8_t kNoTeamId = 0xFF;
int BaseModeNow();          // ModeBase of the running mode (kOff if none here)
int LocalPid();             // this copy's participant id (0 = host)
uint8_t TeamOfPid(int id);  // 0 Red, 1 Blue, kNoTeamId
std::vector<int> PresentPids(bool withBots);  // participants on the map now (host: authoritative; client: the table)
int16_t TeamScore(int team);
void AddTeamScore(int team, int n);  // host
void AddPoints(int id, int n);       // host: the scoreboard's points (the kills column)
int PointsOf(int id);
// Host: the round is over now (results state). winnerTeam 0/1, 2 draw, kNoTeamId none; winnerId -1 none.
void EndRoundNow(const std::string& why, uint8_t winnerTeam, int16_t winnerId);
FVector TeamBase(int team);
uint32_t StateRemainingMs();  // current state's time left (0 = no timer)
bool LocalDownNow();
bool SpawnProtectedNow();  // the local player's spawn protection runs (a respawn just filled its health)
// The spawn nodes' links (same order as SpawnNodes): neighbour indices over the level's path network.
const std::vector<std::vector<int>>& SpawnLinks();
uint32_t TeamColour(int team);
const char* TeamName(int team);
void BannerLocal(const std::string& text, uint32_t ms);  // a short centred banner on this copy's HUD
void* LocalPawnNow();
std::vector<PlayerPos> LiveBots();  // host: living bots (id 200+, position, pawn)

// Every hook below is a no-op outside its own mode. Called by modes.cpp.
void NewModesStart();                       // StartModes: message handlers
void NewModesBegin(bool newRound);          // every copy, entering the countdown
void NewModesEnd();                         // every copy: results, idle, mode off
void NewModesHostTick(float dt);            // host, match state
void NewModesTick(float dt);                // every copy, every frame while a mode runs here
bool NewModesKeeps(const void* actor);      // host level sweep: an actor the mode uses (machines, the sister)
bool NewModesCheckOver(std::string& why, uint8_t& winnerTeam, int16_t& winnerId);  // host, match state
int NewModesAllowHit(int attacker, int victim);  // -1 no say, 0 refuse, 1 allow
float NewModesHitScale(int attacker, int victim, const char* stimuli);  // on the victim's copy
void NewModesLocalHitTaken(int attacker, float dmg);  // the local player took a mode hit (after scaling)
bool NewModesMachineHitAllowed(void* attackerActor, int victim, bool fromHost);  // a turret / bot hit on a participant
void NewModesOnDeath(int victim, int killer);  // host, Credit()
bool NewModesCountsKills();                    // the kills column is kills (false: the mode keeps points there)
float NewModesHealthScale(int id);
int NewModesWantBots(int wanted);              // bots for the mode (FFA-base roles: none)
void NewModesHud(std::string& top, std::vector<std::string>& lines, std::string& banner);  // game thread
void NewModesTags(std::vector<ModeTag>& out);
bool NewModesTagColour(uint8_t id, uint32_t* colour);  // juggernaut gold, infected green
bool NewModesCommand(const char* line);
// hackhold.cpp
void HackHoldStart();
void HackHoldBegin(bool newRound);
void HackHoldEnd();
void HackHoldHostTick(float dt);
void HackHoldTick(float dt);
bool HackHoldKeeps(const void* a);
bool HackHoldCheckOver(std::string& why, uint8_t& winnerTeam);
bool HackHoldMachineHit(void* attacker, int victim, bool fromHost);
bool HackHoldIsMachine(const void* a);
int HackHoldOwnerOf(const void* actor, std::string* name);  // a held machine's team (0/1), else -1
void HackHoldHud(std::string& top, std::vector<std::string>& lines);
void HackHoldTags(std::vector<ModeTag>& out);
bool HackHoldCommand(const char* line);
// escort.cpp
void EscortStart();
void EscortBegin(bool newRound);
void EscortEnd();
void EscortHostTick(float dt);
void EscortTick(float dt);
bool EscortKeeps(const void* a);
bool EscortCheckOver(std::string& why, uint8_t& winnerTeam);
void EscortHud(std::string& top, std::vector<std::string>& lines);
void EscortTags(std::vector<ModeTag>& out);
bool EscortCommand(const char* line);
void* EscortSister();
bool EscortIsSister(const void* a);
std::string EscortBanner();  // results banner (escort; "" for tug)  // host: the escorted sister (Horde enemies are sent at her)
// roles.cpp
void RolesStart();
void RolesBegin(bool newRound);
void RolesEnd();
void RolesHostTick(float dt);
void RolesTick(float dt);
bool RolesCheckOver(std::string& why, int16_t& winnerId);
int RolesAllowHit(int attacker, int victim);
float RolesHitScale(int attacker, int victim, const char* stimuli);
void RolesLocalHitTaken(int attacker, float dmg);
void RolesOnDeath(int victim, int killer);
float RolesHealthScale(int id);
void RolesHud(std::string& top, std::vector<std::string>& lines);
void RolesTags(std::vector<ModeTag>& out);
bool RolesTagColour(uint8_t id, uint32_t* colour);
bool RolesCommand(const char* line);
}  // namespace mi
}  // namespace coop
