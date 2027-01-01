#pragma once

namespace coop {
// Hooks the native loading screen so it continues past "Press SPACE to continue" by itself when
// [Testing] AutoContinue=1 (default), or once after ArmAutoContinueOnce() (guest sync/travel loads).
void InstallLoadScreenHook();
void ArmAutoContinueOnce();
}  // namespace coop
