#pragma once
#include <windows.h>

namespace coop {
// M10: co-op menu (F10): Host / Join / Stop / PvP. See menu.cpp.
bool MenuVisible();
void ToggleMenu();
// Page shown while the menu is open: 0 the co-op menu, 1 the Horde ADAM shop. SetMenuPage(-1) closes it,
// SetMenuPage(n) opens that page. Any thread.
int MenuPage();
void SetMenuPage(int page);
// Called first by the game window's WndProc filter (instance.cpp); true = handled, *result is the answer.
bool MenuWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, LRESULT* result);
void DrawMenu();    // overlay thread, inside an ImGui frame
// "<mod name> - <project page>" for ~12 s once a session starts (hosting with a player, or joined); overlay thread.
void DrawSessionBanner();
// The project page without "https://" (display text).
const char* RepoDisplay();
void UpdateMenu();
// Test commands (command file): !menu open | close | press <button label>. True if the line was a !menu command.
bool MenuCommand(const char* line);  // game thread, every frame
}  // namespace coop
