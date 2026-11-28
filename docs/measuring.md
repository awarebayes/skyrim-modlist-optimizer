# Measuring with skyrim-devtools

`modlist-optimizer scan`, `clone-profile`, `apply` and `revert` work from files alone. Live numbers come from
[skyrim-devtools](https://github.com/Mudcrab-Team/skyrim-devtools), a separate project that this repository depends
on but does not vendor. This page sums up what it provides and how `modlist-optimizer measure` uses it. Its own
docs are authoritative.

## What skyrim-devtools provides

- **An SKSE plugin** (`SkyrimDevTools.dll`) that exposes a JSON-RPC API inside the game. Its runtime is Skyrim SE
  1.7.104, and it also loads on 1.6.1170 with SKSE 2.2.6 (see its `docs/profiling.md`, "Other runtimes").
- **A Python client and an MCP server** (`skyrim-use`), so an agent can start and stop the game, load saves, run
  console commands, walk with `nav_goto`, fight with `combat_fight`, take screenshots, and read alerts.
- **A Windows host script** (`windows/host.ps1`, run as a scheduled task) that launches the game on the test PC. The
  client reaches it through a host config JSON that names the test PC.
- **Frame statistics**: `Perf.frameStats` (mean, p50, p95, p99, min, max frame time, fps over a window) and
  `Perf.hitches` (frames over a threshold, with CPU and kernel time).
- **A sampling CPU profiler** inside the game process (`skyrim-devtools-profile record|report|export|diff`). It
  splits time by game, plugins, SKSE, driver and Windows, shows what the main thread waits on, keeps stacks of slow
  frames, and exports to the Firefox Profiler.
- **An I/O and load trace** (`SKYRIM_DEVTOOLS_IOTRACE=1`, then `skyrim-devtools-io`). It records every file open
  and read with the mod it came from, plus per-phase totals (plugin loads, data load, to main menu, cell loads)
  and per-plugin `SKSEPlugin_Load` times.
- **Sharing one test PC**: one game session can run at a time. Its `docs/test-pipeline.md` describes a lock for
  one or two agents, and a batched Tester role for more.

## Wiring it to an MO2 profile

Follow skyrim-devtools `docs/profiling.md`, sections "Profiling a mod manager setup" and "Profiles with local
saves". In short:

1. Put `SkyrimDevTools.dll` in its own mod (`SKSE\Plugins\SkyrimDevTools.dll`) and enable it **in the clone
   only** (`modlist-optimizer clone-profile ...`). NspStartup keeps that DLL's DataLoaded handler in place
   (`sDeferKeep`).
2. Start the game through MO2 (`ModOrganizer.exe -p "<clone profile>" "moshortcut://:<executable title>"`) from a
   process that has the `SKYRIM_DEVTOOLS_*` variables set, with MO2 not already running, so the game inherits
   them. Set `SKYRIM_DEVTOOLS_IMAGE` to the hash of the executable the profile runs.
3. For local saves, set `SKYRIM_DEVTOOLS_SAVES_DIR=<MO2 instance>\profiles\<clone>\saves`. skyrim-devtools only
   accepts a test profile: its name ends in `-devtools`, or it contains an empty `skyrim-devtools-profile` file.
   `clone-profile` writes that file unless you pass `--no-devtools-marker`.

Install the client next to this tool (Python 3.13 for skyrim-devtools):

```
pip install -e '.[measure]'      # or: pip install git+https://github.com/Mudcrab-Team/skyrim-devtools
```

## What `modlist-optimizer measure` runs

Every subcommand prints the exact command first. It starts the game only with `--launch`.

| command | runs | records |
|---|---|---|
| `measure startup --config host.json --arm off` | `skyrim-devtools-smoke --config host.json --mode windowed --cycles 1` (launch, main menu, save load, clean stop) | `mainMenuSeconds`, `loadSeconds`, a 10 s frame-stat window |
| `measure scene --config host.json --arm on --scene market --phase walk --save S --cell C` | `skyrim-devtools-profile record ... --out measure-runs/market-on` | fps, p50, p99, frame count from the recording |
| `measure compare results.jsonl --base off --opt on` | nothing | markdown table of the arms |
| `measure frames times.txt` | nothing | avg fps, p50/p99/p99.9, worst frame, hitches per minute |
| `measure plan` | nothing | the A/B protocol |

Results go to `results.jsonl` (one JSON object per run, ignored by git). For finer scripted scenes (a fixed route
through a town, spawned fights, door transitions) write a skyrim-devtools live-test script. Record its
`Perf.frameStats` window per scene in the same JSONL shape: `{"kind": "scene", "scene": ..., "arm": ..., "fps": ...,
"p99Ms": ..., "maxMs": ...}`.

## Startup phases without a profiler

NspStartup writes `NspStartup.log` to the SKSE log folder: one tab-separated line per mark. Each line holds ms since
process creation, epoch ms, thread id, event and detail. Marks cover each plugin's load, each SKSE listener's time
per message per DLL, each plugin file's open and close, D3D device creation, the loading, fader and main menus, and
"menu ready". That alone shows where startup time goes. Leave `[Marks]` on: the marks are cheap.
