// The new match modes' hooks, called by modes.cpp: each goes to the module of the running mode (hackhold.cpp,
// escort.cpp, roles.cpp) and is a no-op otherwise. Ported from BioShock 1 0.1.4 (docs/new-modes.md).
#include "modes_int.h"
#include "modewire.h"

namespace coop {
namespace mi {
namespace {
int RunMode() { return CurMode(); }
bool Esc() { return RunMode() == kEscort || RunMode() == kTug; }
bool Roles() { return RunMode() == kJugg || RunMode() == kInfect; }
}  // namespace

void NewModesStart() {
    HackHoldStart();
    EscortStart();
    RolesStart();
}
void NewModesBegin(bool newRound) {
    if (RunMode() == kHackHold) HackHoldBegin(newRound);
    if (Esc()) EscortBegin(newRound);
    if (Roles()) RolesBegin(newRound);
}
void NewModesEnd() {
    HackHoldEnd();
    EscortEnd();
    RolesEnd();
}
void NewModesHostTick(float dt) {
    if (RunMode() == kHackHold) HackHoldHostTick(dt);
    if (Esc()) EscortHostTick(dt);
    if (Roles()) RolesHostTick(dt);
}
void NewModesTick(float dt) {
    if (RunMode() == kHackHold) HackHoldTick(dt);
    if (Esc()) EscortTick(dt);
    if (Roles()) RolesTick(dt);
}
bool NewModesKeeps(const void* actor) {
    if (RunMode() == kHackHold) return HackHoldKeeps(actor);
    if (Esc()) return EscortKeeps(actor);
    return false;
}
bool NewModesCheckOver(std::string& why, uint8_t& winnerTeam, int16_t& winnerId) {
    winnerId = -1;
    if (RunMode() == kHackHold) return HackHoldCheckOver(why, winnerTeam);
    if (Esc()) return EscortCheckOver(why, winnerTeam);
    if (Roles()) return RolesCheckOver(why, winnerId);
    return false;
}
int NewModesAllowHit(int attacker, int victim) { return Roles() ? RolesAllowHit(attacker, victim) : -1; }
float NewModesHitScale(int attacker, int victim, const char* stimuli) { return Roles() ? RolesHitScale(attacker, victim, stimuli) : 1.f; }
void NewModesLocalHitTaken(int attacker, float dmg) {
    if (Roles()) RolesLocalHitTaken(attacker, dmg);
}
bool NewModesMachineHitAllowed(void* attackerActor, int victim, bool fromHost) {
    if (RunMode() == kHackHold) return HackHoldMachineHit(attackerActor, victim, fromHost);
    return true;
}
void NewModesOnDeath(int victim, int killer) {
    if (Roles()) RolesOnDeath(victim, killer);
}
bool NewModesCountsKills() { return RunMode() != kJugg; }  // the juggernaut's points are in the kills column
float NewModesHealthScale(int id) { return Roles() ? RolesHealthScale(id) : 1.f; }
int NewModesWantBots(int wanted) { return Roles() ? 0 : wanted; }
bool NewModesTagColour(uint8_t id, uint32_t* colour) { return Roles() && RolesTagColour(id, colour); }
void NewModesHud(std::string& top, std::vector<std::string>& lines, std::string& banner) {
    if (RunMode() == kHackHold) HackHoldHud(top, lines);
    if (Esc()) EscortHud(top, lines);
    if (Roles()) RolesHud(top, lines);
    if (CurState() == kResults && RunMode() == kEscort) banner = EscortBanner();
}
void NewModesTags(std::vector<ModeTag>& out) {
    if (RunMode() == kHackHold) HackHoldTags(out);
    if (Esc()) EscortTags(out);
    if (Roles()) RolesTags(out);
}
bool NewModesCommand(const char* line) {
    if (kClassicModesOnly) return false;  // a classic-modes-only release: the newer modes' commands are not offered
    return HackHoldCommand(line) || EscortCommand(line) || RolesCommand(line);
}
}  // namespace mi
}  // namespace coop
