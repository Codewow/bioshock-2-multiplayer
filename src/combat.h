#pragma once

#include <cstdint>

namespace coop {
// M6: players' damage to enemies is shared (message 80); see combat.cpp.
void StartCombatSync();  // before StartNet
void UpdateCombat();     // game thread, every frame (host: PvP setting)
void DebugPvp(int on);   // !pvp on|off (host)
void PvpCommand(const char* arg);  // !pvp on|off|status|scores|reset (modewire.h ParsePvpArg)
bool PvpOn();
float EnemyHealth(void* pawn);
void SetEnemyHealth(void* pawn, float h);
float EnemyMaxHealth(void* pawn);  // Pawn.MaxHealth (0 if none)
void SetEnemyMaxHealth(void* pawn, float h);
void KillEnemyLocally(void* enemy);
void InstallVitaNearHostHook();
void DebugEndNoChamberWait();  // !ap endwait (test)
bool NoChamberWaiting();  // down on a map with no Vita-Chamber, waiting for a teammate (spectator)
void DebugKillLocalPlayer();  // !ap die (tests)  // co-op deaths revive at the Vita-Chamber nearest the living host
bool AutopilotHit(void* enemy, bool fire = false);
void DebugKillSequence(void* enemy);  // autopilot test cheat
void DebugAmmo(int rounds = -1);  // !ammo [rounds]
void DebugDirectHits(unsigned seconds);  // !dbgdirect <s> (test)
void DebugHurt(const char* enemySub, const char* stimuliSub);  // !hurt
void DebugHitBody(int id, const char* stimuliSub, const char* bone);  // !phit
// Hack and Hold (host): a held turret hits remote player `player` for `dmg` (sent like a host enemy hit).
void SendMachineHit(uint8_t player, void* machine, float dmg, const char* stimuli);
}  // namespace coop
