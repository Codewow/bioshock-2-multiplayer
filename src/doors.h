#pragma once

namespace coop {
// M6: doors open for remote players' bodies (ShockDoor.Touch / PawnInDoorWasDestroyed by proximity).
void UpdateDoors(float dt);  // game thread, every frame
}  // namespace coop
