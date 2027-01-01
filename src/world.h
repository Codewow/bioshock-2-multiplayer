#pragma once
#include <cstdint>
#include <string>

namespace coop {
// In-level progression sync: replayed uses, shared pickups (see world.cpp).
void StartWorldSync();  // before StartNet
void UpdateWorld();
void DebugHack(const char* name);
void DebugHackAs(const char* args);  // !hackas <name> [fail]
void DebugHackUi(const char* name);  // !hackui <name>
void DebugHackGames();
void DebugHackStart(const char* name);    // !hackstart <name>: ShockPlayer.OnStartHacking(info, obj, false), as a use key press
void DebugPeek(const char* args);         // !peek <object>[@hexoff] [dwords]
bool ArmBotHack(void* target);
bool ArmDartHack(void* target);  // timed presses for the minigame the bot's Hack Tool dart opens
bool IsHackable(void* obj);     // a real hack target (GetHackInfo and OnHackSucceeded; not a SecurityBotSpawner)
int HackedState(void* obj);      // IsHacked(): 1, 0, -1 unknown  // the autopilot's real hack: timed presses for the minigame its Use opens
void DebugHackAuto(const char* args);     // !hackauto <target> [offset ms] [gap ms]: timed HACK presses on the real minigame
void DebugHackPress(const char* args);    // !hackpress <ms> [ms...]: pc.Hack at those times from now (game thread)
void DebugMemWatch(const char* args);  // !memwatch <obj|pawn|pc>[@hexoff] <hex bytes> <samples> <ms>: dwords that change  // !hackgame: each live HackingGame stage (speed, start, bounces, meter dwords)
void DebugPickupFail(const char* name);  // !pickfail <pickup>: TEST restore path (use recorded, not taken, paused 2.5 s)
void DebugHackDone(const char* args);  // !hackdone <name> <result>
  // !hack <name>     // game thread, every frame
unsigned long VentReplayTick();
// Another player opened its Little Sister gift in the last 60 s (msg 107): its ADAM and tonic gains are its own.
bool OtherPlayersGiftWindow();
// This player used a pickup of that item ("X_Tonic" for X_Tonic_Pickup) in the last ms; this player opened its gift lately.
bool MyPickupRecent(const std::string& item, unsigned ms);
bool MyGiftRecent(unsigned ms);
// Telekinesis: the object this player holds, or threw in the last 5 s.
bool IsMyTkObject(void* actor);
bool IsRemoteTkObject(void* actor);  // moved here by another player's Telekinesis (its hits are that player's)
bool IsTrapActor(void* actor);  // a Cyclone Trap (SpringBoardTrapMarker)
// Little Sister turns: who may claim her (0 = the host / unclaimed); the host hands one to a player.
uint8_t SisterOwner(const std::string& name);
bool SisterClaimed(const std::string& hostName);  // handed to someone (the host included) already
bool SisterResolved(void* g);  // rescued (still an actor) or gone
std::string HostSisterName(void* sis);        // guest: the host's name of this copy's sister
void* SisterHere(const std::string& hostName);  // this copy's sister for the host's name
void ClaimSister(const std::string& name, uint8_t owner);  // GetTickCount of the last replayed Little Sister vent use (0 = none)
}  // namespace coop
