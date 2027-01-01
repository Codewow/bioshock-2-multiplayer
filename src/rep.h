#pragma once
#include <string>

namespace coop {
// M6 step 2: the host runs the enemies, guests show frozen replicas (see rep.cpp).
void StartRep();               // before StartNet
void UpdateRep(float dt);      // game thread, every frame
bool RepActive();              // guest: host snapshots arriving for this map
std::string RepWirePath(void* actor);              // host path of a replica (else its own path)
void* RepFindByHostPath(const std::string& path);
bool RepIsReplica(void* actor);  // guest: a replica of a host enemy
bool RepIsHiddenLocal(void* actor);  // guest: this copy's own enemy hidden as not in the host's game
bool IsMySummon(void* actor);  // guest: a Swarm / Decoy this copy spawned (not a host enemy)  // replica of a host enemy, or null
void SetRepEnabled(bool on);
void SetRepFireHooks(bool on);  // !rep fires on|off
void RepBeforeLocalHit(void* actor);  // guest: around a local player's hit on a replica
void RepAfterLocalHit(void* actor);
// Guest: a live replica whose death this copy holds for the host (bDoNotDieButTakeDamage set by rep.cpp): a local
// lethal hit leaves it at wire::kHeldDeathFloor, and it dies when the host's copy does.
bool RepDeathHeld(void* actor);
void RepReleaseForDeath(void* actor);  // guest: unfreeze a replica that is about to die here   // !rep on|off
void DebugRepState();  // !rep dump
}  // namespace coop
