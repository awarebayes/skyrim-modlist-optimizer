# Ideas catalog

One entry per idea. Each entry says what the idea is, which modlists it applies to (the detection hint the `scan`
command uses), the expected gain, the risk, how to verify it and how to turn it off.

**About the numbers.** Every gain quoted here was measured on one Wabbajack modlist (Nordic Souls, "NSP", about
1,600 mods, Community Shaders, Engine Fixes, 1.6.1170 runtime) on one PC. The label "NSP example" marks them.
**Measured on one modlist/PC; yours will differ.** Measure your own list before and after
(see [the skill](../skills/modlist-optimizer/SKILL.md) and [the case study](case-study-nsp.md)).

Statuses:
- **shipped**: code in `plugins/` and an id that `apply` can turn on.
- **not done**: measured or sized, but not built or not applied, usually because it needs the user's decision.
- **rejected**: built or tried and measured with no gain or a loss. Listed so nobody repeats it.

Each shipped lever is one ini key, and a key's off value restores the original behaviour. `apply` writes every
key of a plugin explicitly. Turning an idea off with `revert` sets the key back, and the last revert removes the
mod.

Contents: [Shipped: startup and load](#shipped-startup-and-load) · [Shipped: frame time](#shipped-frame-time) ·
[Not done](#not-done) · [Rejected](#rejected)

---

## Shipped: startup and load

### <a id="nspperf-merged-tree"></a>NspPerf: loose-file listings and stats from an in-process merged tree

- **What.** Under MO2 every directory listing and file-attribute probe inside `Data` goes through USVFS, which
  merges every mod's copy of that folder on each call. A large list walks its whole loose tree that way at startup:
  the engine's stat and folder enumeration, Community Shaders' shader/feature probes, Open Animation Replacer's
  replacer scan. NspPerf builds the merged tree itself at plugin load: 8 threads walk game `Data`, then the
  enabled mods by priority, then `overwrite`, using MO2's rules (priority order, `*.mohidden`, a file shadowing a
  folder, the casing of the lowest source). It then answers `FindFirstFile*` listings and
  `GetFileAttributes*`/`NtQuery*AttributesFile` probes from memory. Opens and reads are untouched, the `Data` root
  listing (plugin enumeration) stays with USVFS, and a folder that anything writes into falls back to USVFS for the
  rest of the session.
- **Applies to.** Every MO2 list. The gain grows with loose-file count (the scan reports it). Below about 20k
  loose files expect little.
- **Gain.** NSP example: launch to main menu 126-128 s → 80 s (-37 %), with run-to-run spread under 2 s. Cell
  load: no change. Cost: 70-76 MB RAM, about 3 s of background tree build that overlaps startup, no disk cache.
- **Risk.** Low to medium. A wrong answer can only make a file look present or absent, or report a wrong size or
  time. A first build took names' casing from the highest-priority mod (USVFS keeps the lowest), which broke an
  icon font and picked other mesh variants. That is fixed and covered by verify mode, which now compares casing.
  Known gaps: renames through `NtSetInformationFile`, `CopyFile*`, `ReplaceFile` and changes made by other
  processes during the session are not seen. USVFS has the same limit for other processes.
- **Verify.** `Verify=N` compares the first N served listings and stats with USVFS (sorted names, case-sensitive,
  existence, directory bit, size) and logs `verified listings N (bad B)`. Also diff the SKSE log folder between an
  on and an off run (asset counts, missing-asset warnings) and compare the models loaded near the player.
- **Off.** `[NspPerf] Enabled=0`, or `revert --idea nspperf-merged-tree`.

### <a id="startup-hook-batching"></a>NspStartup: enable all detours in one batch (MinHook batching)

- **What.** Each MinHook enable freezes and resumes every thread in the process, about 45 ms each on a large list.
  NspStartup queues its hooks and applies them in one batch.
- **Applies to.** Always, as part of NspStartup.
- **Gain.** NSP example: hook installation 550 → 50 ms.
- **Risk.** None known.
- **Verify.** `hooks applied` line in `NspStartup.log`.
- **Off.** `bBatchHooks=0` (each hook is enabled at once).

### <a id="startup-cno-sleep-skip"></a>NspStartup: skip Compass Navigation Overhaul's sleep at plugin load

- **What.** One Compass Navigation Overhaul build sleeps about 5.6 s inside its `SKSEPlugin_Load`. Plugin loading
  is serial on the main thread, so this delays every later plugin and the whole engine start. The sleep is a
  `std::this_thread::sleep_for` loop, so shortening `Sleep` itself does not help. Instead a "code skip" turns the
  first byte of that function into a return. It applies only when the bytes at the offset are exactly the
  expected ones, so the skip fires only for the same CNO build and anything else is left alone and logged. The DLL
  on disk is never changed.
- **Applies to.** Lists with `CompassNavigationOverhaul.dll`. Check the log for `code skip ... applied`. A
  different CNO build logs `bytes differ, left alone`. Every sleep of 50 ms or more from any plugin before PostLoad
  is logged, which helps find other offenders.
- **Gain.** NSP example: about -4 s to the main menu.
- **Risk.** Low. The skipped wait had no observable purpose in testing: the compass and HUD worked, checked with a
  screenshot. A future CNO build may need the wait, but it would also not match the bytes.
- **Verify.** Compass present on the HUD after load. `code skip ... applied` in the log.
- **Off.** `bSkipLoadSleep=0` or empty `sCodeSkips`.

### <a id="startup-shader-cache"></a>NspStartup: persistent D3DCompile cache

- **What.** Community Shaders compiles shaders synchronously with `D3DCompile` during renderer init on every
  launch. NspStartup serves `D3DCompile`/`D3DCompileFromFile` results from disk. The key is every argument plus
  the compiler DLL's size. Every file the compiler opened during the original compile is stored with its size and
  content hash and rechecked before a cached result is served. Compiles with a caller-supplied include handler are
  never cached.
- **Applies to.** Lists with Community Shaders (`CommunityShaders.dll`), or any plugin that compiles shaders at
  startup.
- **Gain.** NSP example: 175/175 hits, 6.0 → 0.25 s of compile time. The first launch fills the cache, which is
  why the warmup run exists (SKILL.md).
- **Risk.** Low: the cache invalidates itself on any source or include change.
- **Verify.** No compile errors in `CommunityShaders.log`. Per-module hit counts in `NspStartup.log`.
- **Off.** `bShaderCache=0`. Delete `%LOCALAPPDATA%\NspStartup\shaders` to force a cold run.

### <a id="startup-kid-cache"></a>NspStartup: KID replay cache

- **What.** Keyword Item Distributor (KID) spends seconds at DataLoaded applying `*_KID.ini` rules. Mode 1 runs
  KID normally, diffs the keyword arrays of every keyword form before and after, and stores the diff. Mode 2
  replays the stored diff instead of running KID, but only when the key matches. The key covers the load order,
  the size and time of every active plugin, every `*_KID.ini`, the KID DLL, the DLLs that listen before KID, and
  the state KID starts from. Otherwise KID runs normally and the cache is refreshed.
- **Applies to.** Lists with `po3_KeywordItemDistributor.dll`. The scan counts `*_KID.ini` files.
- **Gain.** NSP example: KID 12.8 → 0.21 s.
- **Risk.** Medium in principle (a missed invalidation input). KID's own output varies run to run in keyword order
  only (about 3.9k forms, no set differences), and the replay matched.
- **Verify.** `[KidCache] iMode=1` compares and logs MATCH/DIFF. Use the form-state hash (`verify-form-state`) for
  the whole game state.
- **Off.** `[KidCache] iMode=0`. KID is never deferred or parallelised, because that would bypass the replay.

### <a id="startup-defer-dataloaded"></a>NspStartup: UI-only DataLoaded handlers after the main menu

- **What.** Some plugins do UI-only work in their DataLoaded handler on the serial init thread. Wheeler rasterises
  SVG icons and PhotoMode resizes overlay images. NspStartup runs the listed modules' DataLoaded handlers on a
  worker once the main menu opens, and joins it before any listener sees PreLoadGame, PostLoadGame, NewGame,
  SaveGame or DeleteGame.
- **Applies to.** Lists with `wheeler.dll` and/or `po3_PhotoMode.dll`. `apply` writes only the ones present.
- **Gain.** NSP example: about -5.3 s (3.1 + 2.2 s).
- **Risk.** Low to medium: the handlers' results are only drawn later. Do not add modules that change forms.
- **Verify.** Open the wheel and photo mode after load. `deferred end` lines in the log before the first load.
- **Off.** `bDeferDataLoaded=0` or empty `sDeferModules`.

### <a id="startup-defer-parallel"></a>NspStartup: independent DataLoaded handlers on their own threads

- **What.** `sDeferParallel` starts the listed modules' DataLoaded handlers on their own thread at their turn in
  the dispatch, and the dispatch moves on. All are joined before the deferred menu work and before any load. The
  listed handlers read their own config and write their own record fields. Modex's handler, for example, builds a
  cell cache and is mostly decompression.
- **Applies to.** Lists with any of `modex.dll`, `DescriptionFramework.dll`, `cbp.dll`,
  `SoundRecordDistributor.dll`, `MusicTypeDistributor.dll`, `po3_AnimObjectSwapper.dll`. Only those were
  measured; do not add others without the form-state check.
- **Gain.** NSP example: DataLoaded dispatch 8.1 → 4.9 s. The end-to-end gain was within noise (about 1 s).
- **Risk.** Medium: concurrent writers. Each handler writes its own fields, form lookups take the game's lock, and
  the form-state hash was exact in 2+2 runs. A rare race would not show in 4 runs.
- **Verify.** `[Marks] bFormStateHash=1` in a levers-off and a levers-on run, then `modlist-optimizer
  verify-form-state off.log on.log`. Also check that the moved plugins' logs say the same thing.
- **Off.** Empty `sDeferParallel`.

### <a id="startup-large-ref-index"></a>NspStartup: index for the engine's large-reference removal

- **What.** When an exterior reference is initialised, the engine removes its form ID from the worldspace's two
  cell → form ID array maps (full and filtered large-reference data) by scanning every array of both maps. On a big
  list this is quadratic over the data load. NspStartup keeps an index from form ID to the slots whose arrays hold
  it, per worldspace, and applies the engine's in-array removal only there. A worldspace record load or init
  (vtable slots) bumps a generation. The index is trusted only at the generation it was built for, with both
  tables the same shape. Before touching a slot it checks that the slot still holds the same array; otherwise it
  falls back to the engine's scan. The hooked function is Address Library ID 18216. It was found by reading the
  engine reconstruction in [skyrim_decomp](https://github.com/Mudcrab-Team/skyrim_decomp).
- **Applies to.** Runtime 1.6.1170 only. The table layout was verified there, and other runtimes skip the lever.
  The gain grows with the number of exterior references the plugins add.
- **Gain.** NSP example: 5.9 → 0.05 s.
- **Risk.** Medium (engine data structure). A first version crashed because the maps reallocate during reference
  init; the generation check fixes that.
- **Verify.** `iLargeRefIndex=2` also scans everything afterwards and counts any form ID left behind (0 in 2 runs).
  Use the form-state hash for the whole state.
- **Off.** `iLargeRefIndex=0`.

### <a id="startup-cwd-cache"></a>NspStartup: working-directory cache

- **What.** `GetCurrentDirectoryW` goes through USVFS on every call. NspStartup caches it and drops the cache on
  `SetCurrentDirectory`.
- **Applies to.** Every MO2 list.
- **Gain.** NSP example: 45.6k calls served, about 1.1 s.
- **Risk.** Low.
- **Verify.** Form-state hash, plugin logs.
- **Off.** `bCwdCache=0`.

### <a id="startup-ini-cache"></a>NspStartup: profile-string (INI) cache until the main menu

- **What.** The game and plugins read thousands of INI settings one `GetPrivateProfileString` call at a time, and
  under USVFS each call re-resolves and re-reads the file. Until the main menu is ready, an INI given by absolute
  path is read once, parsed with the profile API's rules and answered from memory. Anything the parser cannot
  reproduce for certain goes to the real API: a byte-order mark, a repeated section or key, non-ASCII names, a
  missing file, null section or key, tiny buffers or a relative path.
- **Applies to.** Every MO2 list.
- **Gain.** NSP example: those calls 3.08 → 0.04 s, about -1.8 s to the menu.
- **Risk.** Low. A USVFS re-entry deadlock was found and fixed before it shipped.
- **Verify.** `iIniCache=2` asks the real API too and counts mismatches (0 over 34,881 calls).
- **Off.** `iIniCache=0`.

### <a id="startup-file-array-index"></a>NspStartup: index for the engine's interned plugin-list lookup

- **What.** Every form keeps the list of plugins that define or override it as a pointer to a shared, interned
  array. To intern a list, the engine walks the global list of interned arrays one by one. That uses Address
  Library 14580 (intern a list), 14569 (a list plus one file) and globals 400500/400502 (the array and its size).
  Each new override therefore scans every plugin combination seen so far, which takes seconds on a big list. A
  content-hash index returns the same answer: the first equal array in list order. A miss goes to the engine
  function, so allocation and the append stay the engine's. It was found via
  [skyrim_decomp](https://github.com/Mudcrab-Team/skyrim_decomp).
- **Applies to.** Runtime 1.6.1170 only (other runtimes skip it). The gain grows with plugin count.
- **Gain.** NSP example: 724,948 calls, 9,366 lists, 1.95 → 0.16 s. Together with the file-position cache: launch
  to playable about -7 s.
- **Risk.** Low to medium. The index follows the list by its size and last entry and rebuilds if either moves
  unexpectedly.
- **Verify.** `iFileArrayIndex=2` runs the engine function on every call and counts disagreements (0). The
  form-state log's "files" hash compares every form's plugin list.
- **Off.** `iFileArrayIndex=0`.

### <a id="startup-file-position-cache"></a>NspStartup: per-handle file position cache

- **What.** Save and cell loads query and set the kernel file position millions of times, often to where it
  already is. For each synchronous handle the position is tracked through the position query and set,
  `NtReadFile`/`NtWriteFile` and `NtClose`. Queries are answered from memory, and sets to the current position are
  skipped.
- **Applies to.** Every list. The effect shows in save loads.
- **Gain.** NSP example, through one save load: 3.07M queries (98.7 % served), 4.72M sets (68 % skipped). Save
  load 31.7 → 26.2-26.8 s together with the file-array index.
- **Risk.** Low to medium (kernel state mirror).
- **Verify.** `iFilePositionCache=2` asks the kernel too and counts mismatches (0).
- **Off.** `iFilePositionCache=0`.

### <a id="startup-dynamic-cast-cache"></a>NspStartup: dynamic_cast cache for the game's own classes

- **What.** The C++ runtime's `dynamic_cast` walks the class hierarchy and compares type names on every call, and
  form construction casts every record. The result depends only on (vtable, delta, source type, target type), so
  it is cached for classes whose vtable and type descriptors are inside the game image. Reference casts that fail
  throw and are never cached.
- **Applies to.** Every list.
- **Gain.** NSP example: 8.36M casts to the main menu, 99.96 % served from 3,628 entries. About -1 s to playable.
- **Risk.** Low.
- **Verify.** `iDynamicCastCache=2` runs the real cast every time and counts mismatches (0).
- **Off.** `iDynamicCastCache=0`.

---

## Shipped: frame time

All PerfFixes levers use Address Library IDs (AE runtimes). Before installing, each lever checks whether another
module already hooks its target and stays off if so. Turn on only one PerfFixes copy.

### <a id="perffixes-alpha-test"></a>PerfFixes M1: lock-free replacement for Engine Fixes' alpha-test wrapper

- **What.** Engine Fixes 7.0.x `bBSLightingShaderForceAlphaTest` wraps `BSBatchRenderer::SetupAndDrawPass`
  (thousands of calls per frame). Its wrapper takes a recursive mutex on every call and resolves a vtable through
  the Address Library on every call. PerfFixes turns EF's copy off through EF's documented `EngineFixesCustom.toml`
  and applies the same predicate through a plain trampoline, with the vtable resolved once. `apply` copies the
  modlist's own `EngineFixesCustom.toml`, if any, and adds the one key. EF's files stay as shipped.
- **Applies to.** Lists with `EngineFixes.dll` and the alpha-test fix on (the default).
- **Gain.** NSP example, frame generation off: +7-16 % avg fps and +8-11 % on the 1 % / 0.1 % lows. EF's wrapper
  cost 0.3-1.4 ms per frame. With frame generation on, the cap held either way. The same change was proposed
  upstream (aers/EngineFixesSkyrim64#114).
- **Risk.** Low. If the function is already hooked at load, PerfFixes logs the owner and stays off.
- **Verify.** Visual identity: same predicate, so foliage and alpha-tested meshes look the same. Check the log line
  `alpha test: installed`.
- **Off.** `bAlphaTest=0`, and remove `EngineFixesCustom.toml` from the PerfFixes mod (`revert` does both).

### <a id="perffixes-occlusion-memo"></a>PerfFixes M4: 2-way memo of occlusion-plane frustum builds

- **What.** The engine rebuilds each occlusion plane's frustum from its corners and the eye position several times
  per plane per frame, with unchanged inputs. PerfFixes refreshes the corners first, then keys a per-thread, 2-way
  cache (256 sets) on every input byte the build reads. When the key matches bit for bit it replays the stored
  output bytes; any change is a miss and runs the original. Address Library 76429 (build) and 76426 (corner
  refresh).
- **Applies to.** Every AE list. The gain appears where occluders exist (cities). Open country has none.
- **Gain.** NSP example: the build's main-thread cost 0.25 → 0.09 ms/frame (Whiterun market) and 0.34 → 0.09
  (Whiterun combat). Hit rate 99.6 %.
- **Risk.** Low.
- **Verify.** `iVerifyOcclusionEvery=N` rebuilds every Nth replay on a private copy and compares every byte:
  185,000 replays across market and combat, 0 differed.
- **Off.** `bOcclusionPlaneMemo=0`.

### <a id="perffixes-cs-bsx-key"></a>PerfFixes M5: cached Community Shaders "BSX" string key

- **What.** Community Shaders builds the same `BSFixedString("BSX")` for each object it touches, about 780 times
  per frame, and each build does a string-pool lookup. PerfFixes hooks the 8-bit `BSFixedString` constructor
  (Address Library 69161). It learns CS's literal from the first build called from `CommunityShaders.dll`, holds
  one reference, and serves later builds of that literal by bumping the pooled entry's refcount (the same
  saturating CAS the engine uses). Every other string passes through.
- **Applies to.** Lists with Community Shaders. The proper fix is for CS to cache the key once; this stands in until
  it does.
- **Gain.** NSP example: the constructor path 0.12-0.16 → 0.03 ms/frame. 74 % of all constructor calls were this
  key. That is under the noise floor of total fps, but clean in the profile.
- **Risk.** Low.
- **Verify.** Profile the constructor's inclusive time with skyrim-devtools on and off.
- **Off.** `bCachedBsxKey=0`.

### <a id="perffixes-cs-staging-dedup"></a>PerfFixes M6: per-frame constant buffer staging plus upload dedup

- **What.** Older Community Shaders copies the engine's per-frame constant buffer on every `Unmap` by reading
  through the pointer that `Map(WRITE_DISCARD)` returned. That pointer is write-combined GPU upload memory, so the
  read is uncached: 1.3-1.5 ms of main thread per frame. PerfFixes patches the immediate context's `Map`/`Unmap`
  vtable slots above any detour and hands the engine a cached, 64-byte-aligned staging block for that one buffer.
  On `Unmap` it uploads the block with plain writes, and only when its bytes differ from the last upload (dedup).
  Readers below therefore see exactly the bytes the GPU gets. Any other map of the buffer, any copy or update into
  it, and any command-list execution drop the remembered bytes.
- **Applies to.** Lists with a Community Shaders version that still reads back (NSP shipped 1.5.1; upstream CS
  fixed the readback later). The scan reports the CS version.
- **Gain.** NSP example: main thread -1.1 to -1.6 ms/frame, fps +6.8 to +14.9 %. p99 was better in idle and combat
  but 0.6-0.9 ms worse in the two scenes that became GPU-bound (100-102 % GPU). That trade was accepted; see
  [M2](#rejected-m2-staging-alone).
- **Risk.** Low to medium (rendering state).
- **Verify.** `iProbeMaps` confirms the engine rewrites every word on each map. `iVerifyDedupEvery=N` reads the
  live GPU buffer back every Nth skipped upload and compares (21,465 checks, 0 differences). Render levers are
  checked by GPU readback, not by eye.
- **Off.** `bPerFrameStaging=0` (then dedup is off too).

### <a id="perffixes-cb-bind-filter"></a>PerfFixes M10: drop repeated VS/PS constant-buffer binds

- **What.** The engine sets 34-58k pipeline bindings per frame, and 90-98 % of the vertex/pixel shader
  constant-buffer binds set a slot to the buffer already there. `iRedundantStateFilter=3` drops exactly those.
  Other bind types are not touched.
- **Applies to.** Every AE list.
- **Gain.** NSP example: small but consistent. Main thread -0.1 to -0.5 ms in CPU-bound scenes, and the draw-pass
  time fell in 9 of 10 scene pairs.
- **Risk.** Low.
- **Verify.** `iVerifyStateEvery=N` reads the live pipeline state back every Nth dropped bind and compares it with
  the filter's copy (686,155 readbacks, 0 mismatches).
- **Off.** `iRedundantStateFilter=0`.

### <a id="quiet-logs-fpinertia"></a>Quiet logs: turn off FP Inertia's main-thread debug log

- **What.** Some modlists ship `FPInertia.ini` with `bDebugLogging = true`. FP Inertia then flushes its log to disk
  on the main thread on every update, so a slow `NtWriteFile` becomes a frame spike. `apply` creates an override
  mod "MLO QuietLogs" at the top priority holding a copy of the winning `FPInertia.ini` with only that key changed.
  The original mod stays untouched.
- **Applies to.** Lists where the winning `SKSE/Plugins/FPInertia.ini` has `bDebugLogging` on. The scan also lists
  every other debug or verbose switch it finds in SKSE plugin INI/TOML files, for review by hand. Only FP Inertia's
  key is changed automatically, because a key named "debug" can also switch a feature.
- **Gain.** NSP example: removed 27, 62, 66 and 112 ms frames. Main-thread log writes went from 3-32 ms per scene to 0.
- **Risk.** None to gameplay. You lose that plugin's debug log.
- **Verify.** No `FPInertia` log growth during play. No log-write stacks on the main thread in a profile.
- **Off.** `revert --idea quiet-logs-fpinertia` (removes the override mod).

---

## Not done

These need a decision (they change the user's files, visuals, a mod version or a system setting) or a bigger build.
`apply` refuses them. An agent brings the evidence to the user and asks.

### <a id="stale-data-refresh"></a>Refresh months-old mod data (SSD stale-data slowdown)

- **What.** Some low-end DRAM-less TLC/QLC NVMe drives read data written months ago far slower than fresh data. The
  likely cause is cell voltage drift causing read retries. That is an inference: drives do not expose their retry
  counters. On NSP's drive (1 TB, 98 % full), 5-month-old mod files read at about 360 MB/s at any queue depth, and
  data written hours earlier read at 3-5 GB/s. Compression, sparse files and fragmentation were ruled out. A
  byte-identical rewrite makes the data fresh again.
- **Applies to.** The scan reports bytes older than `--old-days` (creation time on Windows, which is when the bytes
  reached this disk). That is only a hint. Confirm with a read test: time reading a few GB of old mod files against
  a freshly written file of the same size, unbuffered.
- **Gain.** NSP example, measured with fresh copies of one cell's files: Riverwood cell load 29.7 → 22.7 s (-24 %),
  IO-thread read time 14.9 → 7.2 s, texture reads 10.2 → 2.7 s. The Whiterun city load (18 s, 4.8 GB) is estimated
  at 8-10 s (GUESS). Save and cell loads were mostly disk-bound after the CPU levers.
- **Risk.** It rewrites the original install, about 180 GB on NSP: about 0.06 % of that drive's rated write
  endurance, and 15-40 min. Restore each file's timestamps after the rewrite, because Wabbajack/MO2 may treat a
  changed mtime as modified. Take a backup or make sure Wabbajack can re-verify first. The data slows again over
  months. Freeing space (15-20 %) also helps a DRAM-less drive. Moving the list to a better drive is the durable fix.
- **Verify.** Re-run the read test and a cell-load A/B.
- **Off.** Nothing to turn off (same bytes).

### <a id="cs-update"></a>Update Community Shaders

- **What.** Newer Community Shaders releases have the per-frame readback fix (making [M6](#perffixes-cs-staging-dedup)
  unnecessary), and in their newer code paths they cache editor IDs (about -0.7 s save load on NSP).
- **Applies to.** Lists whose `CommunityShaders.dll` is older than 2.0 (the scan reports the version).
- **Gain.** NSP example: M6's -1.1 to -1.6 ms/frame plus about -0.7 s per save load, estimated from profiles.
- **Risk.** It changes the modlist's mod. Feature settings and shader caches may differ, and the list author's
  presets may assume the old version. The user's decision.
- **Verify.** Visual comparison by the user, plus a frame A/B.
- **Off.** Reinstall the list's version.

### <a id="water-reflection-rate"></a>Lower the water reflection cube refresh rate

- **What.** The water system refreshes a reflection cube map around the player, 2 faces per frame, about
  0.6-0.8 ms of GPU time. Refreshing it less often saves GPU time.
- **Applies to.** GPU-bound scenes near water (most of Skyrim).
- **Gain.** NSP example: up to 0.3-0.6 ms GPU per frame (estimated from per-pass GPU timings).
- **Risk.** Visible: reflections lag behind movement. Needs the user's yes.
- **Verify.** Side-by-side screenshots and a GPU-bound scene A/B.
- **Off.** n/a (not built).

### <a id="shadow-cascades-workers"></a>Record shadow cascades on worker threads

- **What.** In CPU-bound scenes the main thread spends 0.8-1.6 ms per frame recording the directional shadow
  cascades. D3D11 deferred contexts could record them on workers.
- **Applies to.** CPU-bound scenes (low GPU load, main thread busy).
- **Gain.** NSP example: ceiling 0.5-1.6 ms CPU per frame (estimate).
- **Risk.** A large build. Driver deferred-context performance varies.
- **Verify.** GPU readback of the shadow maps, plus a frame A/B.
- **Off.** n/a (not built).

### <a id="decal-preload"></a>Preload or async-load blood decal textures

- **What.** In combat, the decal manager loads vanilla blood decal textures synchronously on the main thread on
  first use, through an archive read.
- **Applies to.** Combat-heavy play.
- **Gain.** NSP example: removes 13-57 ms combat spikes (27-272 ms of stall per 40 s combat scene).
- **Risk.** Low to medium. Preloading costs a little memory.
- **Verify.** Hitch list in combat before and after.
- **Off.** n/a (not built).

### <a id="wer-dumps"></a>Windows Error Reporting local dumps for crash diagnosis

- **What.** Turn on WER LocalDumps for `SkyrimSE.exe` (registry key
  `HKLM\SOFTWARE\Microsoft\Windows\Windows Error Reporting\LocalDumps\SkyrimSE.exe`, values `DumpType=2`,
  `DumpFolder`, `DumpCount`). Crashes that CrashLogger cannot catch then leave a dump. On NSP an Engine Fixes fault
  during save load was seen twice with no dump.
- **Applies to.** Any list with unexplained crashes. The scan reports whether the key exists (Windows only).
- **Gain.** Diagnosis, not speed.
- **Risk.** A system setting, and full dumps are GB-sized. Needs the user's yes. Keep dumps local; they contain
  memory of your game.
- **Verify.** A dump appears after the next crash.
- **Off.** Delete the registry key.

### <a id="dialogue-menu-warm"></a>Keep a warm DialogueMenu instance

- **What.** Opening dialogue costs a 27-37 ms frame. 50-66 % of that is Scaleform instance creation and the first
  ActionScript advance, and about a third is loading the movie definition. File reads are not involved, so
  pre-reading does not help. Only keeping a built instance would.
- **Gain.** One 30 ms hitch per conversation start.
- **Risk.** A deep engine hook. Parked.
- **Off.** n/a.

### <a id="frame-gen-small-cpu"></a>Frame generation off on 4-core CPUs

- **What.** With the game restricted to 4 cores (no SMT), FidelityFX frame generation lost its 72 fps cap: 57-65
  rendered fps and 8-19 frames over 33 ms per minute. Without frame generation it rendered 103-117 real fps. The
  loss is handoff latency, not saturation: 1.4-2.4 cores busy. Raising thread priority did not help.
- **Applies to.** Lists with frame generation on CPUs with few cores.
- **Risk.** A visual and latency trade-off. The user's choice.
- **Off.** Turn frame generation back on.

---

## Rejected

Tried and measured. Do not repeat them without a new reason.

### <a id="rejected-m2-staging-alone"></a>PerfFixes M2: per-frame staging alone

Gave +5-12 % avg fps and 0.6-1.1 ms lower p50, but p99 was 0.8-1.1 ms worse in walk and market in two pairs. The
cause was found later: the CPU saving made those scenes GPU-bound (GPU load about 90 → 105-119 %), and p99 then
followed GPU frame-cost variance. Staging came back as part of [M6](#perffixes-cs-staging-dedup), with upload dedup
and a larger main-thread saving. The p99 caveat stays.

### <a id="rejected-m7-dedup-all-cbs"></a>PerfFixes M7: upload dedup for every dynamic constant buffer

Exact (737,946 verified skips, 0 differences), but the main thread rose 0.9-4.9 ms and fps fell 6-34 %. A locked
hash lookup on about 34k Map/Unmap calls per frame and full-buffer compares cost more than the skipped uploads.
`bConstantBufferDedup` stays 0.

### <a id="rejected-m8-unseen-water"></a>PerfFixes M8: skip the reflection refresh when no water is visible

The gate fired on 0.8 % of updates: the engine sees water in almost every scene, Whiterun market included. fps
change was within noise. `iUnseenWaterReflections` stays 0.

### <a id="rejected-m9-full-bind-filter"></a>PerfFixes M9: drop every redundant bind

Exact (686,155 state readbacks), but no main-thread gain once all bind types were filtered. Only the constant-buffer
subset ([M10](#perffixes-cb-bind-filter)) paid off.

### <a id="rejected-attr-cache"></a>NspStartup: file attribute cache (`iAttrCache`)

Exact after fixes (NT-prefixed names excluded, last-error values preserved), but no measurable menu gain on top of
NspPerf.

### <a id="rejected-tail-deferral"></a>NspStartup: defer the DataLoaded tail past the menu

Running every handler from a given plugin on (`sDeferFrom`, `sDeferMain`) after the menu opens made the menu appear
4-7 s sooner. The menu then stayed busy until the moved work finished, so a usable menu came 2-6 s later and launch
to playable did not improve. A worker-thread variant crashed: Open Animation Replacer builds 3D, which needs the game
threads' Havok state. Exact (form-state hash) but useless. A menu that shows sooner is not a faster start.

### <a id="rejected-archive-file-cache"></a>NspStartup: archives through the file cache (`iBsaBuffered=2`)

The game already opens archives buffered. Null.

### <a id="rejected-file-position-mode3"></a>NspStartup: `iFilePositionCache=3` positioned reads

Carrying a pending seek into the next read as its explicit offset (1.5M positioned reads) was exact, but gave no
gain over mode 1: save load 26.6 vs 26.5 s.

### <a id="rejected-nspperf-extras"></a>NspPerf: ServeOpens, PumpYield, SleepFix, SleepCap

- ServeOpens (open existing files straight from the winning mod): menu and cell load within noise.
- PumpYield (block the idle message pump): the main-loop spin is idle time, not lost work.
- SleepFix (high-resolution sleeps): the timer resolution was already 0.5 ms.
- SleepCap (cap main-thread sleeps during loads): the load wait polls for job completion, so it is bounded by the
  jobs, not by the sleep length.

All are kept in the code, off.

### <a id="rejected-read-ahead"></a>Read-ahead, queue depth and hardlink-flattened Data

- The cell-load IO thread is throughput-bound, not latency-bound: queue depth 1 → 32 changed nothing (about
  360 MB/s), so parallel read-ahead gains at most 10-15 % of IO time. The real lever was
  [stale data](#stale-data-refresh).
- Startup read-ahead of plugins and archives: under 1 s, since they are already warm.
- A hardlink-flattened Data folder to bypass USVFS: estimated small after NspPerf and risky, because a tool writing
  into the flat tree writes the mod file. Not built.

### <a id="rejected-thread-priority"></a>Raise main and job thread priority

On 4 cores, main thread and job threads at AboveNormal (in-process only): no gain beyond noise.
