#pragma once

namespace coop {
// Steam achievement / stat guard: blocked in test copies ([Testing] AllowMultipleInstances / BackgroundInput /
// BlockAchievements, -coopap) and, for the rest of the process, after any cheat, debug command or autopilot run.
void InstallAchievementGuard();  // at DLL load, before the game's SteamAPI_Init
void AchievementGuardTick();     // game thread: disables level ActionAwardAchievement objects while blocked
void MarkCheated(const char* what);
bool AchievementsBlocked();
void AchievementSelfTest();  // !achtest
}  // namespace coop
