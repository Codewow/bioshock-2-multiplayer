# BioShock 2 Remastered Co-op: architecture

Campaign co-op for BioShock 2 Remastered (Steam AppID 409720, `Build\Final\Bioshock2HD.exe`, ChangeNumber 29853),
built as a 32-bit `dinput8.dll` proxy, like the BioShock 1 mod (`..\..\BioShock Remastered\BioShockCoop`). That
mod's design is reused: host-authoritative ENet session, reflection-first engine access, per-process command
files and logs, guest profiles, save-based world sync. Code is copied over only once it has been checked
against this exe. **No BioShock 1 address or offset is assumed**: see `re/engine_core.md` for what was found
again and how it was verified.

## Rules the mod keeps
- Original game files are never modified. The mod is `Build\Final\dinput8.dll` + `coop.ini` + what it writes
  (`coop_logs\`, `coop_cmd_<pid>.txt`, `%LOCALAPPDATA%\BioShock2Coop\profiles\<name>`).
- No Steam/DRM bypass; `steam_api.dll` is untouched. The 2K launcher is already gone (2K removed it).
- Test copies run on their own profiles (`-coopprofile`, or joining), so the player's real settings and saves
  are only ever read (copied in), never written.

## Layers
| Layer | Files | State |
|---|---|---|
| Proxy | `proxy_dinput8.cpp`, `dinput8.def` | forwards the system dinput8; game unchanged |
| Process | `instance.cpp` (mutex `Global\BioshockHD_Bioshock2_IsRunning` per pid, foreign-window scan), `profile.cpp` (SHGetFolderPathW: CSIDL_APPDATA + CSIDL_PERSONAL -> profile), `input_isolation.cpp` (only the foreground copy gets input), `log.cpp` (`coop_logs\coop_<pid>.log`, crash-watch) | ported from BS1, same IAT imports exist in BS2 |
| Engine | `engine.cpp`: signatures for GEngine/GNames/GObjects/ProcessEvent/FName/StaticFindObject; UGameEngine::Tick vtable hook (slot 61); everything else by reflection (`FindPropertyOffset`, `FindFunctionObject`, `CallFunction` via ProcessEvent) | identify lines verified in game |
| Net | `net.cpp` (ENet, hello/welcome, 20 Hz state, relay, module messages 16+) | ported from BS1; Steam transport not ported |
| Session | `session.cpp`: publishes the local pawn, logs remote players, `!` debug commands | new |

## Per-process testing aids
- `coop_cmd_<pid>.txt` in `Build\Final`: each line runs as a console command; `!`-lines are mod commands
  (`!status`, `!props pawn|pc [filter]`, `!funcs`, `!params pawn|pc Fn`, `!classes sub`, `!objects Class [sub]`,
  `!goto x y z`).
- More mod commands: `!puppets on|off`; `!status` also lists puppet positions.
- `[Testing] RunUnfocused=1` (default): the game window never hears it lost focus, so unfocused copies keep
  ticking and rendering.
- Command line: `-coophost`, `-coopjoin=ADDR`, `-coopport=N` (default 27970, BS1 uses 27960), `-coopname=NAME`,
  `-coopbind=ADDR`, `-coopprofile` (own profile even when hosting).

## Window mode for test copies
BS2 reads the window mode from the profile's `Shared.ini [SharedOptions]` (`WindowDisplayMode`: 2 = borderless
fullscreen, 0 = windowed; `ViewportX/Y`), which wins over `Bioshock2SP.ini [WinDrv.WindowsClient]`. Test
profiles are set to `WindowDisplayMode=0` at 960x540 (backed up as `.bak` first).

## Remote player body
BioShock 2's player is Subject Delta (a Big Daddy). Decision (user): remote players are **splicer bodies with
name tags**, as in BioShock 1. `src/puppets.cpp` spawns the first loaded class of SpawnedHumanAggressorPistol,
SpawnedHumanAggressorSMG, SpawnedMeleeThug(Wrench/Club/Baton), then any other `ShockAIClasses.SpawnedHumanAggressor*`
or `SpawnedMeleeThug*` class (classes are cooked per map, so the list is searched per level). `[Puppet] Body=`
in coop.ini names another class, for example `SpawnedBouncer` (cooked in Education) for a Big Daddy body that
looks closer to Delta.

A body is the class's pawn with its AI controller unpossessed and destroyed, and an inert plain controller
linked by pointer. It has setAILOD(0)/SetVisionState(false) where they exist, bDoNotTakeAnyDamage set, PHYS_None
and non-blocking collision. Each frame it moves to the synced position: extrapolated by the update's age,
smoothed, and teleported past 512 uu. The body is removed when its player leaves the map or dies, and forgotten
on a level change. Name tags need a draw hook (BS1 uses its ImGui overlay) and are not in yet.

Animation: the body plays HA_Pistol idle / walk / run clips (forward, back, left, right) through
PlayAnimationOnChannelFlatEaseIn on channel 0, looping. The state comes from the body's smoothed velocity
compared with the player's facing, and SetAnimationPlaybackRate scales the clip to the speed (0.5-2x).
Parameter layouts are checked by ParmsSize before use (ease 0x18, rate 0xC, valid 0xC).

## Loading screen ("Press SPACE to continue")
`src/loadscreen.cpp`. The loading screen is a native object, not script: vtable RVA 0x152ee34, size 0x8c.

| Slot / field | Meaning |
|---|---|
| vtbl[5] at exe+0x90e3d0 | Tick (thiscall, 2 dwords) |
| vtbl[11] at exe+0x90dae0 | IsDone: +0x68 == 0, or +0x64, or +0x6c |
| vtbl[12] at exe+0x90d980 | ReadyToStartLevel: shows CONTINUE in the Flash UI, sets +0x70 = 1 |
| +0x68 | the input object; its vtbl[3]() means "continue pressed" |
| +0x6c | continue flag: Tick sets it when input is pressed and +0x70 is set |

No ProcessEvent function runs between the key press and the level starting: the first new one is
ShockHUD.PostRender (traced with `!trace`). The mod hooks Tick to learn `this`. After the original Tick, when
+0x70 is set and auto-continue is wanted, it sets +0x6c itself: the same flag the key handler sets, so no key
press is faked. It waits 0.3 s after ready.
- Wanted when `[Testing] AutoContinue=1` (the default).
- Armed once by a guest's sync load, so an away guest never holds up the host.
- Tick runs on the loading thread.
- Signature: `83 7E 70 00 74 07 C7 46 6C 01 00 00 00`, Tick = match - 0x156; the prologue is checked.

## Story sync (M5)
`src/gamesync.cpp`, messages 64-68.
1. A guest asks for a sync after connecting (64), and when the host's map differs from its own for 10 s.
2. The host runs `SAVEGAME`. BS2 ignores a name argument and writes `<date>.bsb`. The newest new .bsb in
   the host's SaveGames folder is taken once its size and time have been stable for 1.5 s, sent in
   960-byte reliable chunks with an FNV-1a hash (65/66), then deleted.
3. The guest checks the hash, writes `BSCoopSync.bsb` and runs `LOADGAME BSCoopSync` with auto-continue
   armed, then reports back (67).
4. Travel: 3 s after the host's pawn exists on a new map, the host sends the map name (68). A guest on
   another map asks for a sync.

Save folders come only from the profile module's redirected Documents root. The mod's own
SHGetFolderPathW call is not redirected and would return the user's real Documents, so sync is off without
a separate profile.

## Co-op menu (M10)
- `src/menu.cpp`, drawn by the name-tag overlay (ImGui on the game's DX11 Present). F10 opens and closes it
  (on release; F10 is swallowed so Windows never starts its menu loop), Esc closes it. Works in game and on
  the main menu, since the overlay draws on every Present.
- Contents: status (off / hosting / connecting / connected, players, ping), Name, Port, "Host a game", host
  address + "Join", "Stop / leave", and the PvP checkbox (host only; clients see the host's choice).
- Input: while open, input_isolation's UI capture hides keyboard/mouse/pad from the game, and the game's
  SetCursorPos/ClipCursor calls are ignored so the Windows cursor is free (BS2 re-centres it every frame).
  ImGui reads the window messages (the WndProc filter in instance.cpp calls MenuWndProc first) and falls back to
  the game's mouse device deltas when no Windows mouse messages arrive.
- Net actions run on the game thread (UpdateMenu, from the session tick), using StartNetRuntime / StopNet.
- Profile rule, as in BS1: a joining copy must run on its own profile, chosen at launch. In a copy started
  normally, Join writes `[Net] Mode=join, Address, Port, Name` to coop.ini and asks for a restart; copies already
  on a separate profile join at once.
- This replaces BS1's patched pause-menu Flash movie (frontend.cpp) with the ImGui window only: BS2's menus are
  different Scaleform movies, and patching them is not needed for Host/Join/PvP.

## Steam networking (design only, not built)
Not built because it cannot be tested here with one Steam account. Plan, reusing BS1's `steamnet.cpp`
nearly as is:
- Use only the game's own, already started Steam client: look up the flat API exports of the game's
  steam_api.dll with GetProcAddress (SteamAPI_SteamNetworkingSockets_*, SteamFriends, SteamUser). Never call
  SteamAPI_Init/Shutdown, never change the AppID, never replace or patch steam_api.dll.
- Transport: ISteamNetworkingSockets P2P by SteamID over the Steam Datagram Relay (no port forwarding).
  net.cpp already hides the transport behind Listen/Connect/Poll/Send; add a Steam implementation next to ENet
  and pick it with `[Net] Transport=enet|steam`; fall back to ENet with a status line if Steam is unavailable.
- Joining: rich presence `connect = -coopjoinsteam=<host SteamID>` so friends can use "Join Game" from the
  friends list; the game's GameRichPresenceJoinRequested / NewUrlLaunchParameters callbacks and the command
  line both feed the join request. Invite: open the overlay friends page.
- Menu: a "Transport: ENet / Steam" choice, the local SteamID, a friends-playing list with Join buttons.
- Test plan once two accounts are available: two PCs (or one PC plus Steam Deck), Host on A with Steam, Join
  from B's friends list; check relay status line, ping, and that ENet still works when Steam is off.

## Plan
1. Proxy + log (done). 2. Engine identification (done). 3. Two copies + ENet positions. 4. Puppet.
5. Save-based story sync + travel sync. 6. Damage/enemy sync, doors, shared progression (done 2026-12-23).

After M6 (BS1's M6-M9 scope, renumbered for this mod):
7. Combat completeness: host enemy fire shown on the guest (fire events), every weapon and plasmid both
   ways (incl. projectiles), hacked turrets/bots spare players, Little Sisters (adopt/harvest rewards only
   the player who did it), Big Daddies / Big Sisters / Brutes.
8. Session flow: Vita-Chamber respawn sync, guests never save, disconnect/rejoin, mid-level join, objectives
   and radio for the guest, trigger replication, bodies on the host's map only.
9. PvP toggle (off by default): validated player hits, kill feed, PvP respawn.
10. Polish / 4 players / transport: 4-copy load test, desync detector, Steam networking + invites, the MP
    menu (later, per the user).
