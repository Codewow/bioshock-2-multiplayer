# Building BioShock 2 Multiplayer

The mod is one 32-bit DLL, `dinput8.dll`, that the game loads from its own folder.

## Requirements

- Windows 10 or 11.
- Visual Studio 2022 or newer, or the Visual Studio Build Tools, with the **Desktop development with C++**
  workload. CMake and Ninja come with it.
- BioShock 2 Remastered on Steam, to test the build.

The third-party libraries (MinHook, Dear ImGui, ENet) are included in `third_party/`. Their versions are
listed in `third_party/VERSIONS.md`, and each folder keeps its own license.

## Build

From PowerShell in the repository folder:

```powershell
.\build.ps1                     # Release build into .\build
.\build.ps1 -BuildDir C:\tmp\b  # or into another folder
.\build.ps1 -Tests              # also build and run the offline tests
```

The result is `build\dinput8.dll`. The project must be built as 32-bit (x86): `build.ps1` sets up the x86
compiler for you.

The offline tests (`coop_tests`, no game needed) check the network message rules, the log privacy filter and
other pure parts. `build\logscrub.exe <in> <out>` runs the log privacy filter over an existing log.

## Install your build

```powershell
.\build.ps1 -Install -GameDir "<game folder>\Build\Final"
```

This copies `dinput8.dll` into the game folder, plus `coop.ini` if there is none yet (your settings are kept).

## Layout

- `src/` the DLL: proxy, engine access, networking, menus, co-op sync, PvP and match modes
- `third_party/` MinHook, Dear ImGui, ENet
- `tests/` offline tests
- `tools/logscrub.cpp` the log privacy filter as a command-line tool
- `docs/architecture.md` network model and design; `docs/modes.md` the match modes

Some source comments refer to private reverse-engineering notes (`re/...`) that are not part of this repository.

## Developer options

These are for development only and are off in the shipped `coop.ini`. Turning any of them on, using the
debug command file or the autopilot marks the run as a test run, and the mod then blocks Steam achievement
and stat writes for that run.

- `[Testing] AllowMultipleInstances=1`: several copies of the game on one PC.
- `[Testing] BackgroundInput=1`: copies that are not in front still read input.
- `[Testing] SeparateProfile=1` (or `-coopprofile`): this copy uses its own saves and settings even when hosting.
- `coop_cmd.txt` or `coop_cmd_<pid>.txt` next to `Bioshock2HD.exe`: each line is run as a console command
  (lines starting with `!` are mod commands, for example `!steamnet status`).
