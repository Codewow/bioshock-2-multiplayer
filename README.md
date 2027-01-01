# BioShock 2 Multiplayer

A fan-made multiplayer mod for **BioShock 2 Remastered** on PC (Steam).

**Status: early release (v0.1.0).**

## What it does

- **Co-op campaign** for 2-4 players (up to 8 with `[Coop] MaxPlayers`): the host's game is shared, with shared enemies and damage, story scenes, doors, switches, keypads, hacks, plasmids, Little Sister choices and level changes. Each player sees the others as a Splicer body with a name tag.
  Co-op rules:
  - Story items are shared: every player gets the story plasmids and weapons, and a player who joins later gets them in their starting kit.
  - A plasmid the story makes you buy (Incinerate in Ryan Amusements, and any other required buy) counts as a story item. Whoever buys it pays from their own ADAM, every player gets it, and its gate opens for everyone. A player with too little ADAM is never blocked: any player's buy unlocks it for all.
  - Vending, Gene Banks and world loot are personal: what you pick up or buy is yours, and a picked-up item is gone for the others.
  - Little Sisters: the player who makes the choice gets the ADAM, the effects and the gifts. The objective counts for everyone.
  - A player who dies comes back at the Vita-Chamber nearest the host. With no chamber, they watch until the level ends or everyone is down.
- **PvP switch**: the host can let players hurt each other during co-op, with a kill feed.
- **Match modes** on campaign maps:
  - **Free-for-all** and **Team Deathmatch** for up to 16 players, with optional bots;
  - **Horde** for up to 8 players: waves of splicers and Big Daddies, with an ADAM shop between waves;
  - More modes will come in a later release.
- **Server list**: find games on your local network and your Steam friends' games from the **F10** menu, and join with one click.
- **Steam or direct IP**: play through Steam's relay network (friends list, invites, no port forwarding) or by IP address.
- **Private games**: a host can set a join password, and a Steam host can accept friends only.

## Supported game versions

| Game | Store | Status |
|---|---|---|
| **BioShock 2 Remastered** (2016) | Steam (app 409720), build 27329463, updated 2026-12-22 | **Supported.** Every test on this page ran on this build. |
| BioShock 2 Remastered | GOG, Epic or other stores | Not tested. |
| BioShock 2 (2010 original) | any | Not supported. |
| BioShock Remastered, BioShock Infinite | any | Not supported (BioShock Remastered has its own mod, [BioShock Multiplayer](https://github.com/Codewow/bioshock-multiplayer)). |

The mod relies on details of the game's executable (`Build\Final\Bioshock2HD.exe`, file version 1.0.0.1, 35,681,048 bytes in the tested build). If a game update breaks it, please [open an issue](https://github.com/Codewow/bioshock-2-multiplayer/issues) with your build ID: the `buildid` line in the `appmanifest_409720.acf` file in your Steam library.

## Test coverage

Last updated 2026-12-31. All tests ran on 2 copies of the game (a host and one guest) on one PC, with test bots playing.

**Co-op campaign, led by the guest** (the guest's bot did each objective; the host only followed):

| Level | Result |
|---|---|
| Adonis Luxury Resort | Passed |
| Atlantic Express | Passed |
| Ryan Amusements | Passed (2 test cheats: ADAM for the story buy, one fire hit on the door ice) |
| Pauper's Drop | Passed |
| Siren Alley | Passed |
| Dionysus Park | Passed, including all three Little Sisters rescued by the guest |
| Fontaine Futuristics | Passed |
| Outer Persephone | Passed |
| Inner Persephone | Passed: the guest pulled the release lever, destroyed the pipes, made the final escape and reached the ending and credits on both copies (the final fight from a save just before it; earlier steps in an earlier guest-led run) |

In the passed levels, these objectives were done by the guest: uses, switches, keypads, hacks, plasmid casts, research camera, pickups and the quest steps they start. Test help was needed in places and is logged in the project's coverage notes: travel teleports, the hack minigame's result, and the host's bot for Big Daddy fights.

**Checked for every player:** shared enemies and damage, story items and scenes, doors, switches and keypads, hacks, level changes, the Little Sister rescue (the rescuer's reward only), and loot. A searched body or container is emptied for everyone (keys and quest items reach everyone).

**Tested since:** a guest death (the guest comes back at the Vita-Chamber nearest the host) and everyone dead at once (all come back at a chamber). A guest buying from a vending machine through its menu is tested too (only the buyer pays). A guest harvesting a Little Sister at the real prompts is tested too: the guest gets its own choice prompt, and only the harvester gets the ADAM.

**Match modes:** Free-for-all, Team Deathmatch and Horde passed in earlier rounds.

**Release settings:** the `coop.ini` shipped here was checked with these results:
- the F10 menu and the project banner work;
- a join saved from the menu happens once and is not repeated on the next start;
- the game refuses a second copy, as intended.

**Network robustness:** a fuzz test sent 2,390 malformed and unknown messages at a host, and the host stayed up.

## Known limitations

- There is no entry in the game's own main menu yet: the multiplayer menu is **F10** only.
- Other players are shown as Splicer bodies (no Big Daddy or Subject Delta model).
- A guest's aimed fire on a Big Daddy (Bouncer) and a Big Sister was tested with the machine gun, drill, rivets and grenades: the same health on both copies throughout, and the kill on both copies at the same time (within a tenth of a second). Story bosses were not fought this way. **A human hand-test of a guest's kills on story bosses is recommended before relying on it.**
- Tested only with 2 copies on one PC. Four or more players spread out over a level have not been tested on this build.

## How it works

The mod is a single `dinput8.dll` placed next to the game's executable, plus a settings file. It doesn't modify any game files: delete those files to uninstall. Every player needs their own copy of the game.

The host runs the real game; guests get the host's save when they join and follow the host from level to level. Enemies, story scripts and shared objects are decided by the host, and each player's own items (ADAM, money, tonics, Little Sister rewards, loot they pick up) stay their own.

## Install

You need **BioShock 2 Remastered on Steam**. Every player needs their own copy of the game. The mod doesn't change the game's DRM, its executable or any of its files.

1. Download the latest release zip and unpack it.
2. Open the game folder: in Steam, right-click **BioShock 2 Remastered** > **Manage** > **Browse local files**, then open `Build\Final` (the folder with `Bioshock2HD.exe`).
3. Copy `dinput8.dll` and `coop.ini` into that folder.
4. Start the game from Steam as usual. Press **F10** on the main menu or in game to open the multiplayer menu.

To play together, one player hosts and the others join:
- **Host**: load your save (or start a new game), press F10 and choose **Host a game**.
- **Over Steam**: choose Steam in the F10 menu. Friends join from your Steam friends list (**Join Game**) or an invite, with no port forwarding. Others can also join with your SteamID, shown in your F10 menu.
- **Direct IP**: the host shares their address. For internet play the host forwards UDP port 27970, or picks another port in the menu or in `coop.ini`.
- **Server list**: F10 > **Server list...** shows games on your local network and your Steam friends' games.
- **Join**: enter the host's address or SteamID in the F10 menu and choose **Join**, then restart the game when the menu asks. A joining copy plays on its own profile, so it never writes to your own saves.
- **Private games**: the host can set a **Join password** in the F10 menu, and a Steam host can accept friends only (`[Net] FriendsOnly=1` in `coop.ini`).

Match modes (Free-for-all, Team Deathmatch, Horde and the others) are started by the host from the **Match** section of the F10 menu. Joined players follow the host to the match map.

## Uninstall

1. In `Build\Final`, delete `dinput8.dll`, `coop.ini` and the `coop_logs` and `coop_saves` folders.
2. Optional: delete `%LOCALAPPDATA%\BioShock2Coop`. It holds the profile a joining copy plays on (including that copy's saves).

The game is back to normal after step 1. Your own saves are never touched.

## Reporting bugs

Open an [issue](https://github.com/Codewow/bioshock-2-multiplayer/issues) and include:
- what happened and what you expected;
- the level, whether you were the host or a guest, the number of players and the mode (co-op, Free-for-all, Team Deathmatch, Horde or another match mode);
- the log from `Build\Final\coop_logs` (`coop_<number>.log`, the newest one). Logs from the other players help too.

Logs are privacy-safe, so you can attach them as they are. Before anything is written, the mod replaces folder paths that contain your user name (your user, Documents, OneDrive, AppData and temp folders, and the game folder), your Windows user and computer names, Steam IDs and IP addresses with placeholders such as `<home>`, `<docs>`, `<game>`, `<user>`, `<pc>`, `<steamid>` and `lan`. The mod never reads or logs Steam persona names. The only player names left in a log are the names players chose in the mod. The mod writes no crash dumps; on a crash it only logs where it happened.

## Building from source

See [BUILDING.md](BUILDING.md).

## Disclaimer

This is an unofficial fan project. It isn't affiliated with or endorsed by 2K, 2K Marin, Irrational Games or Take-Two Interactive. BioShock is a trademark of Take-Two Interactive Software, Inc. No game files are included or distributed. Use at your own risk.

## License

[MIT](LICENSE)
