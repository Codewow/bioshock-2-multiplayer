#pragma once
#include <string>

namespace coop {
// Testing aid: lets several game instances run at once by giving the game's
// single-instance mutex a per-process name. Only active when coop.ini enables it.
void InstallMultiInstanceHooks();
// Appends " [coop pid N]" to the game window title once it exists (background thread).
void StartWindowTagger();
// Text shown after the pid in the window title (connection state; any thread).
void SetWindowStatus(const std::string& s);
// Logs SteamAPI_Init's result and ExitProcess callers (diagnostics only).
void InstallStartupDiagnostics();
}  // namespace coop
