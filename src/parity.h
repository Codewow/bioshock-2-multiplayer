#pragma once
namespace coop {
void StartParity();
void UpdateParity();  // game thread, every frame
// The guest travelled itself to the host's map (snapshot travel): `open` reset its ADAM, so the host's
// first snapshot on that map sets it absolutely (plasmids and weapons come back additively anyway).
void ExpectSnapshotArrival(const char* map);
// Host: another player's Little Sister resolved: the active sister quest one objective on.
bool CreditSisterObjective(const char* why);
// Guest: record / keep its own tonics, slots, ADAM, EVE and weapons across a level change (BS1 KeepOwnPlayerState).
bool KeepOwnStateAcross(const char* why);
// Guest, first join (the host's save): only the story kit is kept; own items come from the last session with this host.
void ExpectFreshJoin();
void UpdateOwnState();  // game thread, every frame
// A test kit was given here (`!ap fullkit`): the next 10 s of plasmid / tonic gains are this player's own.
void NoteTestKitGrant();
}  // namespace coop
