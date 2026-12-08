# Skyrim MCP for No Room Loading

Install the [development DLL](../../README.md#build) to use this server. Start the SKSE loader on Windows with `SEAMLESS_AGENT=1` to enable the bridge on `127.0.0.1:47800`. Set `SEAMLESS_AGENT_LOAD` to load an existing test save by name without its `.ess` extension.

From this directory in PowerShell, install the locked dependencies and initialize a one-off MCP session.

```powershell
$env:UV_CACHE_DIR = Join-Path $PWD '.uv-cache'
uv sync --locked --python 3.10
.\.venv\Scripts\python.exe run_tool.py
.\.venv\Scripts\python.exe run_tool.py game_status
```

For a persistent stdio connection, point your MCP client at `.venv\Scripts\python.exe` with the absolute path to `server.py` as its argument. The `game_launch` tool requires a persistent connection because the MCP client can terminate child processes when a session closes. To use `run_tool.py` against a game, start the SKSE loader separately. Set `background_mode=false` when launching with MCP on a Windows session without access to virtual desktops.

By default the server detects Skyrim from Windows' game installation registry entry and reads the plugin log at `Documents\My Games\Skyrim Special Edition\SKSE\NoRoomLoading.log`. Set `SKYRIM_GAME_DIR` or `SKYRIM_DOCS_DIR` for a different installation or Documents folder.

Use `get_state`, `refs_near`, `activate`, and `read_log` to examine a transition, or `place_list` to see the locations used by the development tests. Save sequences with `route_save` and replay them with `run_route`. To record a frame burst during a route, include a `{"frames": 16}` step before the action and set `capture=true`.

With the plugin installed and Skyrim closed, run a development test with `.\.venv\Scripts\python.exe` and the script name. Each script opens its own MCP session and closes the Skyrim process it launches. Pass `--help` for options.

| Script | Coverage |
| --- | --- |
| `test_transition.py` | Prepared interior traversal and the normal loading path through an exterior door. |
| `test_door_coverage.py` | Door types, fast travel, and direct moves. Use `--only` to choose cases. |
| `test_terrain.py` | Terrain and scene-object diagnostics after exterior arrival. |
| `test_npc_pose.py` | Actor pose traces near Belethor's door. |

Use `sampler_report.py` to inspect files from the native bridge's `profile` command. The report can resolve No Room Loading symbols using the matching local DLL and PDB from `build/dev/RelWithDebInfo`.
