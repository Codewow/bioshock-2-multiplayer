#pragma once

namespace coop {
// Story sync (M5): host save -> guest (SAVEGAME/LOADGAME BSCoopSync), travel notices.
void StartGameSync();   // registers the net message handlers (before StartNet)
void GameSyncTick();    // game thread, once per frame
// Guest: a level exit of our own (GameInfo.ProcessServerTravel) while connected: blocked and sent to the host, which
// travels everyone (BS1 behaviour). True = block.
bool GuestBlocksLevelTravel(void* func, void* parms);
bool HostReloadLastSave(const char* why);  // host: LOADGAME its newest save (everyone down, no Vita-Chamber)
void RequestGameSync(); // guest: ask the host for its save now (!sync)
// Whether the game itself would allow saving now: ShockPlayerController.SaveGameOptionDisabled is 0 (the game disables
// its Save option during scripted moments; a console SAVEGAME then throws inside the engine and the copy crashes).
// why: optional out, the reason when not.
void SetSavesOff(bool off);  // !saves off|on
bool GameSaveAllowed(const char** why = nullptr);
// QuickSave with the puppet bodies removed first (they respawn next frame).
bool SaveWithoutPuppets(void* controller);
// Guest: open a fresh copy of the map it is already on (the host's match start opened one, with no story state).
void GuestReopenForMatch(const char* map);
// Host: its level-change sync (travel notice, a save for a guest) is still on its way. False on a guest.
bool HostLevelSyncOut();
}  // namespace coop
