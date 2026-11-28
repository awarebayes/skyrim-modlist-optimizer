# Optional SKSE plugins

Three plugins carry the shipped levers from [docs/ideas.md](../docs/ideas.md). Each lever is one key in the
plugin's ini, and the ini's off value restores the original behaviour. The `apply` command writes the ini for the
levers you pick. The ini files here document every key and hold the configuration measured on the case-study list.

| plugin | levers | needs | licence |
|---|---|---|---|
| `NspStartup` | startup and load: CNO sleep skip, D3DCompile cache, KID replay, deferred and parallel DataLoaded handlers, large-reference index, INI and cwd caches, file-array index, file-position cache, dynamic_cast cache, hook batching; phase marks and the form-state hash | CommonLibSSE-NG, MinHook, Address Library | GPL-3.0-or-later |
| `NspPerf` | merged loose-file tree for USVFS listings and stats | MinHook only (no game structures) | MIT |
| `PerfFixes` | frame time: Engine Fixes alpha-test re-hook, occlusion memo, CS "BSX" key, per-frame staging and dedup, constant-buffer bind filter | CommonLibSSE-NG, MinHook, Address Library | GPL-3.0-or-later |

The "Nsp" prefix records the modlist they were first measured on. Nothing in them is specific to that list: module
names, the MO2 instance, the profile and the cache folder are all ini settings.

**Status: these sources were not built for this repository's first release.** They are the sources that ran in the
case study, with two changes. Raw executable offsets were replaced by Address Library IDs, and a byte check of the
game's code was removed. Build them and run the verify modes before you rely on them.

## Runtimes

- AE runtimes (1.6.x and 1.7.x). The CommonLibSSE-NG build options in `cmake/commonlib-options.cmake` select AE
  only.
- `iLargeRefIndex`, `iFileArrayIndex` and two startup phase marks depend on engine layouts verified on 1.6.1170.
  Other runtimes log "build not pinned" and skip them.
- PerfFixes resolves every target through Address Library IDs. Before installing, each fix checks whether another
  module already hooks its target and stays off if so.

## Build (Windows x64, Visual Studio 2022, CMake, vcpkg)

1. Install MinHook with vcpkg (`x64-windows-static-md`). For NspStartup and PerfFixes, also install CommonLibSSE-NG's
   dependencies (fmt, spdlog, directxtk, directxmath, rapidcsv, nlohmann-json).
2. For NspStartup and PerfFixes, build and install
   [CommonLibSSE-NG](https://github.com/alandtse/CommonLibSSE-NG) (tested against
   `7c27a75da3eb0db080c1f1f63f6df1b7cd733c2a`) with the options in `cmake/commonlib-options.cmake`, into a prefix
   of your choice.
3. Configure and build each plugin:

```powershell
$vcpkg = "<vcpkg root>"
$commonlib = "<CommonLibSSE-NG install prefix>"
foreach ($p in "NspStartup", "PerfFixes") {
  cmake -S plugins/$p -B build/$p -G "Visual Studio 17 2022" -A x64 `
    -DCMAKE_TOOLCHAIN_FILE="$vcpkg/scripts/buildsystems/vcpkg.cmake" -DVCPKG_MANIFEST_MODE=OFF `
    -DVCPKG_TARGET_TRIPLET=x64-windows-static-md -DCOMMONLIB_PREFIX="$commonlib"
  cmake --build build/$p --config Release
}
cmake -S plugins/NspPerf -B build/NspPerf -G "Visual Studio 17 2022" -A x64 `
  -DCMAKE_TOOLCHAIN_FILE="$vcpkg/scripts/buildsystems/vcpkg.cmake" -DVCPKG_MANIFEST_MODE=OFF `
  -DVCPKG_TARGET_TRIPLET=x64-windows-static-md
cmake --build build/NspPerf --config Release
```

4. Copy the three DLLs into one folder and pass it to `modlist-optimizer apply --plugin-dir <folder>`. The tool
   installs each DLL into its own mod in the cloned profile: "MLO NspStartup" (as `!!NspStartup.dll`, so it loads
   before other SKSE plugins), "MLO NspPerf" and "MLO PerfFixes".

To install by hand, put each DLL and its ini under `SKSE/Plugins/` of a new mod in a cloned profile. For PerfFixes
`bAlphaTest`, also ship `EngineFixesCustom.toml`. If the list already has one, merge the key into a copy of it.

## Third-party byte pattern (one)

`sCodeSkips` in NspStartup.ini holds one entry, `CompassNavigationOverhaul.dll@68e00:4883EC28488BD1488D4C2438`. It
names a function inside one build of the Compass Navigation Overhaul DLL by offset and its first 12 bytes, and
turns the first byte into a return. It applies only when those exact bytes are present, so other CNO builds are
left untouched and logged. No hook point outside CNO's own code can return early from its fixed `sleep_for` loop.
Leave `sCodeSkips` empty to turn it off.

## Logs

- `NspStartup.log` and `PerfFixes.log` go to the SKSE log folder (`Documents\My Games\Skyrim Special Edition\SKSE`).
- `nspperf.log` goes to `%TEMP%`, or to `SKYRIM_DEVTOOLS_RUN_DIR` when skyrim-devtools set it.

## Licences

NspStartup and PerfFixes link CommonLibSSE-NG and are GPL-3.0-or-later (`LICENSE-GPL-3.0.txt`). See CommonLibSSE-NG's
notices and
[linking exceptions](https://github.com/alandtse/CommonLibSSE-NG/blob/7c27a75da3eb0db080c1f1f63f6df1b7cd733c2a/EXCEPTIONS.md).
PerfFixes' alpha-test predicate follows [SSE Engine Fixes](https://github.com/aers/EngineFixesSkyrim64) (MIT). No
Community Shaders code is used. NspPerf is MIT like the rest of the repository. MinHook is BSD-2-Clause.
