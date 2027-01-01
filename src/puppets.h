#pragma once
#include <string>
#include <vector>
#include "net.h"

namespace coop {
// Game thread, once per frame: keeps one in-world body ("puppet") per remote player in the same map.
void UpdatePuppets(const std::vector<PlayerState>& remotes, const std::string& localMap, float dt);
// Forget all puppets without touching them (the level that owned them is gone).
void ForgetPuppets();
size_t PuppetCount();
void* PuppetActor(uint8_t playerId);
// The player id whose body this actor is, or -1 (any number of players; 8-player test 2026-12-24).
int PuppetOwnerOf(const void* actor);
void InstallPuppetAllyHook();  // player bodies are allies for the bProtectingPlayer getter (not hostile AIs)
// Shared with rep.cpp (host-controlled enemies).
bool MakePawnInert(void* pawn, const FVector& loc, const FRotator& rot);
void* NewBodyAnim(void* actor, const FVector& pos);
void StepBodyAnim(void* h, const FVector& pos, int yaw, float dt);
void FreeBodyAnim(void* h);
std::string PlayAnyClip(void* actor, const char* part);  // testing aid
// Testing aid: when disabled, all puppets are removed and none are spawned.
void SetPuppetsEnabled(bool on);
// Destroys every puppet body now (they are spawned again on the next UpdatePuppets): a save must not
// contain them (bodies came back from saves as invulnerable splicers; suspected in the save crashes).
// Returns how many were removed.
int RemoveAllPuppetsNow();
// Gives a body a skeletal mesh (Actor.Mesh; the engine builds the MeshInstance when it draws).
bool SetPuppetMesh(void* actor, void* mesh);
// The Little Sister's skeletal mesh (GathererGirl.GathererGirl when this map cooks it, else the local player's Little
// Sister shadow mesh), or null.
void* SisterMesh();
// A splicer skeletal mesh cooked into the current map (HA_Anim.LS_Mesh first: it renders lit), or null.
void* FallbackSplicerMesh();
// Modes (TDM): enemy AI here sees this player's body as a player (default) or not.
void SetBodyPerceivedAsPlayer(uint8_t playerId, bool asPlayer);
// Debug: logs the animation names containing <sub> that are valid on this actor's current mesh.
int LogValidAnims(void* actor, const char* sub);
// Debug spawn options for new bodies: nolod (skip setAILOD), novision (skip SetVisionState).
void SetPuppetOption(const char* name, int v);
}  // namespace coop
