#pragma once

namespace coop {
// Starts networking (per config) and registers the per-frame session update.
void StartSession();
// Before a map change we start (open / LOADGAME): remote bodies destroyed, all mod sync frozen until the new map has a
// pawn for 1 s. Level travel events close the same gate by themselves.
void PrepareMapChange(const char* why);
// The map gate: open once this copy's level is ready (the same pawn for 1 s). The generation counts its closes: a
// change means another level instance, also a reload of the same map at the same ULevel address (a round restart).
bool MapGateOpen();
unsigned MapGateGeneration();
}  // namespace coop
