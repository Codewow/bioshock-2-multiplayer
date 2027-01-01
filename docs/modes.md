# Match modes: Team Deathmatch, Free-for-all, Horde

Code: `src/modes.cpp` (rounds, teams, bots, damage table, HUD, menu), `src/horde.cpp` (waves, ADAM, shop),
`src/modes.h` (API for the other modules), `src/modes_int.h` (shared between the two). The design comes from
BS1's `pvpmatch.cpp` / `arena.cpp` / `loadout.cpp`. Messages 130-137. Messages 138-142 belong to newer modes that this release leaves out (COOP_CLASSIC_MODES_ONLY).

## Starting a mode
- F10 menu, "Match" section: map, mode, bots, kill limit, time. Start (host only).
- Or the command `!match <map> <ffa|tdm|horde> [bots N|auto] [kills N] [time MIN] [hp N]`, `!match stop|status`.
- The host runs `open <map>`, which loads a fresh copy of the map and no story save. Joined players follow through
  the travel sync. The mode begins 1.5 s after the host arrives on the new level. It gives up if there is no
  arrival within 120 s.
- Warmup waits until every connected player is on the map, or for 90 s at most. Then: countdown, match, results,
  and the next round.

## Story safety
- The mode is tied to the level it opened. The key is the level address plus the local pawn's name: `open Ghetto`
  from Ghetto reused the same ULevel address, and each load makes a new pawn.
- Any other level change switches the mode off on the host: a story load, a travel or a plain `open`. This was
  tested at 11:21: `open Ghetto` gave "horde stopped: the level changed".
- A client is in a mode only while round messages arrive (fresh within 6 s) and it is on the same map.
- coop.ini only stores the last menu choices (`[Match]`). Nothing ever starts a mode by itself.

## While a mode runs
- Off: parity (each player keeps their own ADAM, plasmids and weapons), the trigger relay, the joiner's
  move-aside and fall-rescue teleports, and story AI. Level AI is swept every 2 s, so only bots and Horde
  enemies remain. Locked doors are unlocked.
- Training boxes ("PRESS SPACE TO CONTINUE") are native Flash. The training manager's
  LastMessageDisplayedName/Time shows that one is up; Space is then posted to the copy's own window.
  `SuppressTrainingMessages` is set as well.
- A spawn that the level undoes (Ghetto's intro train put the guest back at the start) is checked after 2.5 s
  and redone, up to 3 times.

## Damage (TDM / FFA)
- Players and bots share one table and the same health (250 by default).

  | Weapon | Body | Head |
  |---|---|---|
  | Rivet | 45 | 125 |
  | Pistol | 45 | 125 |
  | Machine gun | 16 | 40 |
  | Shotgun | 85 | 140 |
  | Spear | 140 | 260 |
  | Explosives | 150 | 150 |
  | Melee | 40 | 40 |
  | Drill | 25 | 25 |
  | Electro | 15 | 15 |
  | Fire | 25 | 25 |
  | Ice | 15 | 15 |
  | Telekinesis | 60 | 60 |

  Anything else takes the game's number, capped at 60.
- A headshot is a BN_Head_S00 or BN_Neck_S00 bone in TakeDamage's highBone or lowBone.
- The game's own damage code still runs, on a 10000-HP buffer that it cannot empty. The table then decides.
  Some AI hits (the melee thug club) measured the whole buffer, so measured numbers are capped.
- Bot hits on bots are applied on the host. A lethal hit kills the bot there.
- Kill credit uses the last hit within 10 s. A bot or player kill is credited to the participant (players 0-3,
  bots 200+).

## Teams, crosshair, bots
- TDM: humans alternate by id, and bots fill the smaller team.
- Bots are spawned splicers: SpawnedHumanAggressor* 75%, SpawnedMeleeThug 25%, with class names that have no `_`.
  Flashlight and HandCart thugs are excluded, and a class that spawns dead is retried with another.
- Bots on the host's team get `bProtectingPlayer` + `bProtectPlayerForever`. With these they fight hostile
  splicers and never the host. `BecomeFriendlyTowardsPlayer` alone did nothing.
- Friendly bots get the other team's bodies as forced enemies (`AddForcedEnemy`). Every 4 s each bot is ordered
  onto its nearest enemy (`AttackSpecifiedTarget`, forced within 3000 uu).
- A bot that stays 3500+ uu from every enemy for 30 s is moved to 1500-2500 uu from the nearest one. Ghetto's
  bases are 8400 uu apart.
- FFA: every other bot is a forced enemy too, because spawned splicers share a faction.
- On the host, other-team bodies are not perceived as players, so hostile bots ignore them
  (`SetBodyPerceivedAsPlayer`).
- Crosshair: a teammate's body and a teammate bot's replica carry `bProtectingPlayer` (+Forever on replicas).
  Without Forever the AI drops the flag at once. With it the crosshair stays white on teammates. Screenshots
  are in the 11:00-11:05 test notes.
- Spawns: TDM round start at the team base. All other spawns are random among the best quarter of path nodes
  far from enemies, 250 uu from anyone. The nodes are PathNodes of the largest connected network with at least
  2 links.

## Horde
- 100 HP at the start, no PvP, and no bots.
- Waves:

  | Waves | Melee | Pistol | Heavy | Brutes | Big Daddies |
  |---|---|---|---|---|---|
  | 1-5 | 100% | - | - | - | - |
  | 6-7 | 60% | 40% | - | - | - |
  | 8-9 | 40% | 35% | 25% | - | - |
  | 10-11 | 20% | 30% | 30% | 20% | 1 |
  | 12-14 | 10% | 30% | 35% | 25% | 2 |
  | 15+ | 5% | 25% | 40% | 30% | 2 + (n-15)/3, at most 4 |

  A category that the map does not cook goes to the nearest one it has, easier first (also at spawn time). This
  is logged per wave. A wave only ends empty when the map has no enemy class at all.
- Count: `base + 2(n-1)`, ×(1 + 0.5 per extra player), with at most 12 alive.
- Big Daddies (Bouncer, Rosie, Rumbler, else Sinclair's daddies on Persephone, else a Big Sister) take every player as a forced enemy. Their health is 600 at wave 10,
  rising (smoothstep) to the class's own health at wave 20.
- Enemy hits on players: table × (0.5 + 0.03 per wave), which reaches ×1 at wave 18.
- On demand: a wave looks up the classes its plan needs when it starts. Its corpses are removed at the clear.
  BS2 cooks SeekFree, one package per map, so types from another map cannot be loaded. "All maps" means each
  map's own enemies; Ghetto has melee, pistol, Brute and Rosie (no heavy splicers).
- A downed player is invulnerable and hidden until the wave is cleared. When every player is down, the round
  ends.
- ADAM: 10 per kill to the killer, 40 per cleared wave to everyone.
- Shop: between waves. It opens by itself and B toggles it.
  - Plasmids: Incinerate 60, Winter Blast 70, TK 60, Cyclone 80, Swarm 90, Hypnotize 100, Decoy 50,
    Security Command 70.
  - Tonics (TestAddAvailablePlasmid + TestEquipPlasmid with the tonic's name): Armored Shell 60/100,
    Headshot Damage Bonus 70, Bloodlust 80, Electric Flesh 60, Walking Inferno 80, Static Discharge 80,
    Sharpened Drill 50, EVE Saver 60.
  - Max health +25 for 60. Refill for 25.
- Tonics act on the mode's damage table (the table replaces the game's numbers, so the game's own tonic
  modifiers never reach it). The local player's equipped tonics are checked every 2 s:
  - Armored Shell ×0.85, Armored Shell 2 ×0.75, both ×0.65 on physical hits taken.
  - Electric Flesh ×0.5 on electric hits taken.
  - Headshot Damage Bonus ×1.25 on headshots dealt; Sharpened Drill ×1.4 on drill hits.
- Test cheats, each logged as CHEAT: `!horde wave N|clear|adam N|spawn <cat>|kill N|buy <i>|tonic <Name>|bring|load <path> [class]|status`.

## Maps (2026-12-24 runs, host + guest, Horde to wave 12 and TDM with 4 bots)
| Map (package) | Horde types | Big Daddy | TDM bots |
|---|---|---|---|
| Atlantic Express (WelcomeBack) | melee, pistol, heavy | none cooked | pass after fix: the flooded floor (Z -3598) kills at spawn |
| Ryan Amusements (Education) | melee, pistol, heavy | Bouncer | pass |
| Pauper's Drop (Ghetto) | melee, pistol, Brute | Rosie (seen attacking) | pass |
| Siren Alley (Redlight) | heavy, Brute (no melee) | none cooked | pass |
| Dionysus Park (Gallery) | heavy (no melee) | Bouncer | pass |
| Fontaine Futuristics (Abyss) | heavy (no melee) | none cooked | pass, bots fight |
| Outer Persephone (Eden) | melee, heavy, Brute | none cooked | pass |
| Inner Persephone (Gulag) | heavy, Assassin, Brute (no melee) | Sinclair's daddies (MD_Mesh) | pass, bots fight |

- Brutes and Big Daddies only spawn when their own mesh is loaded on the map, so none spawns with a splicer mesh.
  Classes and meshes of other maps cannot be loaded (`!horde load` → none).
- Maps without melee thugs start Horde with splicers that have guns. Waves 1-5 still hit at ×0.5-0.62.
- Deadly floors: a bot that dies within 3 s of its spawn with no hit marks that floor (same Z ±150, 4000 uu
  around) as no-spawn, and the death does not count. A team base there moves to the nearest safe node (sent to
  the guests), and a player standing there is respawned.
- Entry is the main menu: `!match` refuses it.

## Test commands
- `!phit <id> <stimuli> [bone]`: the local player hits that player's body.
- `!hurt <enemy> <stimuli>`: hits an enemy or bot.
- `!round start|results`: skips the warmup, or ends the round as if time ran out.
- `!bots N|auto`.
- `!mdmg <stimuli>`: shows the table value.
