#pragma once

#include <cstdint>

namespace coop {
// M8: one-shot level triggers fired by a local player are fired on every copy (see triggers.cpp).
void StartTriggerSync();   // before StartNet
void UpdateTriggerSync();  // game thread, every frame
unsigned TriggerSentAgeMs();
// Script.execute calls of a script on this copy since its level loaded (the real dispatcher reached it); whether
// Script.execute is hooked yet
unsigned ScriptExecuteCount(void* sc);
bool ScriptExecuteWatched();
void NoteMyStoryScript(void* sc);  // the bot ran a personal-message script's actions itself (msg 99 mirror)  // ms since this player last fired a trigger and sent it (0xFFFFFFFF: never)
// A reactive actor a player used or broke (peer = LocalPlayerId() for this copy's own player; on the host, a guest's
// replayed use or break): a reaction script (MessageRAReacted) that its label starts may then be mirrored (triggers.cpp).
void NoteReactSource(uint8_t peer, void* actor);
}  // namespace coop
