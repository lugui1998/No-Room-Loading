# No Room Loading

An experimental SKSE plugin for Skyrim Special Edition 1.7.104. It finds nearby linked load doors as you move and prepares their destinations using Skyrim's asset loader. By default it holds up to three interiors and one outdoor destination. An outdoor destination's cells are attached in the background scene one at a time across game frames.

[![Download the latest version for Vortex](https://img.shields.io/badge/Download-latest%20version-2f6f3e?style=for-the-badge)](https://github.com/lugui1998/No-Room-Loading/releases/latest/download/NoRoomLoading.zip)

**[Watch the demo](https://youtu.be/IPNH4e-g-Ao)**

Ready transitions fade to black before Skyrim moves the player to the normal arrival marker and runs its arrival events. Doors and levers use Skyrim's own animations and sounds. For a prepared door with an opening animation, the plugin leaves at least 150 ms before it starts the fade. The plugin requests a 90 ms fade out and a 100 ms fade in when it controls the timing. The world map can prepare a selected destination while the confirmation dialog is open.

City gates and shop exits reuse Skyrim's buffered outdoor grid when available. When the plugin prepares a different outdoor grid, it warms its terrain and scenery while leaving NPC movement initialization to Skyrim on arrival.

Travel uses Skyrim's loading screen when a destination is cold, unavailable, or too far away in the active outdoor worldspace to prepare safely. Preloading uses extra memory and can advance cell-attach and object-load events for scripts. The log records attachment timings and the duration of each prepared handoff.

## Install and test

Requires SKSE and Address Library for Skyrim 1.7.104. Disable SeamlessSkyrim when testing this plugin because the two patch overlapping engine code. The plugin also stays inactive if its expected travel or cell handoff code is already patched.

Install the built mod through your mod manager, with `SKSE/Plugins/NoRoomLoading.dll` and `NoRoomLoading.ini` at the mod root under `SKSE/Plugins`. Start Skyrim through SKSE and use a test save. Set `bEnabled=0` in the INI and restart for a comparison run.

1. Approach an unlocked load door and give the destination time to prepare. Try the upstairs door in Windhelm's Palace of the Kings (`000C0E0E`), both directions through Belethor's front door, or the Whiterun gate. Check the arrival position and lighting, and look for `Prepared door` in `Documents/My Games/Skyrim Special Edition/SKSE/NoRoomLoading.log`.
2. For a map transition, open the map from inside Whiterun, select Riverwood, and leave the confirmation dialog open for a moment before confirming. A discovered marker must be available for fast travel in your test save.

In `NoRoomLoading.ini`, `iDistance` controls the door search radius in Skyrim units and `iMaxInteriors` controls the interior cache size. Set `bPreloadExteriors=0` to disable the preparation of outdoor destinations. Restart Skyrim after making changes.

## Build

Use Visual Studio 2022 with the C++ toolchain, CMake 3.25 or newer, and the pinned CommonLib and vcpkg sources. The preset expects them at `extern/CommonLibSSE-NG` and `vcpkg`. Build and stage the release DLL for your mod manager.

```powershell
powershell -ExecutionPolicy Bypass -File tools/configure.ps1
cmake --build --preset release
cmake --install build --config RelWithDebInfo --prefix build/mod
```

To use Skyrim MCP, build and stage the development DLL separately after configuring the project.

```powershell
cmake --build --preset development
cmake --install build --config RelWithDebInfo --component development --prefix build/mod-dev
```

Both variants use the filename `NoRoomLoading.dll`. Install one at a time. The development DLL enables the bridge when the game is launched with `SEAMLESS_AGENT=1`. The `no_room_loading` command reports the prepared destinations, their readiness, loading-menu opens, and the latest prepared trip. `tools/skyrim-mcp/test_door_coverage.py` uses a temporary character and includes cases for caves, trapdoors, Dwemer lifts, map travel, and automatic doors. In the walk-up cases, the character moves with collision enabled, aims at the door or lever, and presses the interact key after the crosshair picks the intended reference.

`src/Preload.cpp` handles destination selection and travel. `src/Cell` owns cell preparation and handoff. `src/Bridge` is compiled into the development DLL only.

### Publish a release

Update the version in `CMakeLists.txt`, then push a matching tag such as `v0.3.1`. GitHub Actions builds the release DLL and publishes `NoRoomLoading.zip`. The download button points to that filename in the latest release.

## License

Based on [SeamlessSkyrim 0.12.2](https://github.com/OneManMonkeySquad/SeamlessSkyrim/tree/bc5fa68) by OneManMonkeySquad. This prototype reuses its cell lifecycle and handoff code and installs a separate set of hooks. The fork is GPL-3.0-or-later. See [LICENSE](LICENSE) and the licenses shipped with the individual dependencies.

## Disclosure

AI tools where used in the process of creating this project.
