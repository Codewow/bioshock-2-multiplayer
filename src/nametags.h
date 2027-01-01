#pragma once
#include <string>

namespace coop {
// Remote players' names above their bodies, drawn by an ImGui overlay on DXGI Present.
void InstallNameTags();  // game thread, first frame
void UpdateNameTags();   // game thread, every frame: publishes camera + tag points
// A line in the top-right feed (kill feed, PvP state) for 6 s. Any thread.
void PostFeed(const std::string& line);
// !shot [tag]: the next presented frame is saved as coop_logs\\shots\\<pid>_<time>_<tag>.bmp (the game's back buffer).
void RequestFrameShot(const std::string& tag);
}  // namespace coop
