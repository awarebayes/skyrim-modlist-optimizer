# Case study: Nordic Souls (NSP)

**One modlist, one PC.** These numbers come from two nights of work on one Wabbajack list on one desktop PC. The
list is Nordic Souls ("NSP"): about 1,600 mods, about 1,250 plugin files, Community Shaders 1.5.1, Engine Fixes
7.0.20, Skyrim SE runtime 1.6.1170 under MO2. The PC had frame generation available and a 1 TB DRAM-less NVMe drive
that was 98 % full. Your modlist and PC will give different numbers. Use this page as a worked example of the
method in [the skill](../skills/modlist-optimizer/SKILL.md), not as a promise.

All work ran in a cloned profile. The original profile, the mods and the game files were never changed, and
autosave stayed on. Every lever turns off with one ini key ([ideas catalog](ideas.md)).

## Summary

| | Original | Optimized | Change |
|---|---|---|---|
| Startup to a usable main menu | 128-134 s (131 s typical) | about 38 s | about -70 % |
| Average fps (frame generation off, 5 scenes) | 101.0 | 123.0 | +21.7 % |
| p99 frame time (same scenes) | 15.76 ms | 14.04 ms | -10.9 % |
| Save load | 33-36 s (34.5 s typical) | 24-28 s (26 s typical) | about -25 % |
| Launch to playable (save loaded) | about 165 s (estimate) | about 64 s | about -60 % |

The launch-to-playable "before" is an estimate summed from the phases: no single end-to-end run of the original
went from launch to a loaded save with the same stepping load. The fps and p99 rows come from one end-to-end
pair, one run per arm (below), taken before the last two frame-time levers (M10, quiet logs) were added.

## End-to-end pair (one unprofiled run per arm)

Base is the original profile plus the measuring harness. Opt is NspPerf, PerfFixes M6 and NspStartup. Frame
generation was off and the same stepping load and the same five scripted scenes ran in both arms.

| scene | avg fps base → opt | change | p99 ms | change | worst frame ms | change |
|---|---|---|---|---|---|---|
| 0-idle-riverwood | 78.4 → 100.9 | +28.7 % | 18.70 → 13.66 | -27.0 % | 27.2 → 16.8 | -38.4 % |
| 1-riverwood-walk | 107.5 → 123.5 | +14.8 % | 14.62 → 14.17 | -3.1 % | 21.1 → 17.7 | -16.2 % |
| 2-combat | 91.4 → 127.0 | +38.9 % | 17.73 → 12.80 | -27.8 % | 27.8 → 63.2 | +127.4 % |
| 3-whiterun-market | 110.3 → 127.1 | +15.2 % | 14.53 → 14.88 | +2.4 % | 22.9 → 26.7 | +16.8 % |
| 4-whiterun-combat | 93.9 → 118.7 | +26.4 % | 17.15 → 13.79 | -19.6 % | 47.6 → 26.7 | -44.0 % |
| overall | 101.0 → 123.0 | +21.7 % | 15.76 → 14.04 | -10.9 % | 47.6 → 63.2 | +32.9 % |
| startup to main menu s | 134.1 → 49.0 | -63.5 % | | | | |
| Riverwood save load s | 33.3 → 29.9 | -10.2 % | | | | |

Reading it:
- Worst frames got worse in Riverwood combat (one 63 ms frame) and the market. The follow-up stutter hunt found
  that the biggest fixable spikes came from the list's own FP Inertia debug log, flushed on the main thread. The
  [quiet logs](ideas.md#quiet-logs-fpinertia) override removed them. The other spike classes were content
  (UI/quest jobs in combat, synchronous decal texture loads, animation job waits).
- The market p99 rose because the CPU saving made that scene GPU-bound (see the
  [M2/M6 note](ideas.md#rejected-m2-staging-alone)).
- Combat scenes vary up to about 15 % between runs, so the combat rows are the least certain.
- Startup in this pair was 49 s. Later startup levers (file-array index, file-position cache, dynamic_cast cache,
  more parallel handlers) brought the usable menu to about 38 s.

## How startup came down (launch to main menu)

Each step was one stacked all-on vs all-off comparison. Run-to-run spread was 2-3 s.

| step | lever(s) | to main menu |
|---|---|---|
| original | | 126-134 s |
| 1 | [NspPerf](ideas.md#nspperf-merged-tree) (USVFS listings and stats from a merged tree) | 80 s |
| 2 | [CNO sleep skip](ideas.md#startup-cno-sleep-skip) (-4.1), [shader cache](ideas.md#startup-shader-cache) (6.0 → 0.25 s), [UI handlers after the menu](ideas.md#startup-defer-dataloaded) (-5.3), [KID replay](ideas.md#startup-kid-cache) (12.8 → 0.21 s), [hook batching](ideas.md#startup-hook-batching) (550 → 50 ms) | 81 → 60 s |
| 3 | [large-reference index](ideas.md#startup-large-ref-index) (5.9 → 0.05 s), [cwd cache](ideas.md#startup-cwd-cache) | 53 → 45.5 s |
| 4 | [INI cache](ideas.md#startup-ini-cache) (3.08 → 0.04 s) | 45.5 → 43.7 s |
| 5 | [parallel DataLoaded handlers](ideas.md#startup-defer-parallel) (dispatch 8.1 → 4.9 s) | about -1 s, within noise |
| 6 | [file-array index](ideas.md#startup-file-array-index) (1.95 → 0.16 s), [file-position cache](ideas.md#startup-file-position-cache) | 42.75 → 40.3 s; save load 31.7 → 26.5 s |
| 7 | [dynamic_cast cache](ideas.md#startup-dynamic-cast-cache) | 39.25 → 38.3 s |

"Usable menu" means the harness could act on the main menu. A menu that only appears sooner but is still busy does
not count; that is why the [tail deferral](ideas.md#rejected-tail-deferral) was rejected.

## How frame time came down

| step | lever | main-thread effect | verified by |
|---|---|---|---|
| M1 | [lock-free alpha-test wrapper](ideas.md#perffixes-alpha-test) | EF wrapper 0.3-1.4 ms/frame gone; +7-16 % fps (frame generation off) | same predicate; upstream PR |
| M4 | [occlusion-plane memo](ideas.md#perffixes-occlusion-memo) | 0.25-0.34 → 0.09 ms in Whiterun | 185k replays rebuilt, 0 differed |
| M5 | [cached CS "BSX" key](ideas.md#perffixes-cs-bsx-key) | 0.12-0.16 → 0.03 ms | profile |
| M6 | [staging + upload dedup](ideas.md#perffixes-cs-staging-dedup) | -1.1 to -1.6 ms; fps +7-15 % | 21k GPU readbacks, 0 differed |
| M10 | [repeated constant-buffer binds dropped](ideas.md#perffixes-cb-bind-filter) | -0.1 to -0.5 ms in CPU-bound scenes | 686k pipeline-state readbacks |
| logs | [FP Inertia debug log off](ideas.md#quiet-logs-fpinertia) | 27-112 ms spikes gone | no main-thread log writes |

Tried and dropped along the way: M2 alone, M7, M8, M9 and thread priority. See [Rejected](ideas.md#rejected).

## Loads and the disk

After the CPU levers, save and cell loads were mostly disk-bound: the game's single IO thread spent 10-17 s in reads
per load. A queue-depth test showed the drive at about 360 MB/s for the list's files at any depth, while freshly
written data read at 3-5 GB/s. Fresh byte-identical copies of one cell's files cut that cell load from 29.7 to
22.7 s. The [stale-data refresh](ideas.md#stale-data-refresh) is the largest load lever found. It rewrites the
original install, so it waits for the user's decision.

## Lessons that generalise

- Measure before building. Several plausible levers (read-ahead, sleep tweaks, a flattened Data folder, priority)
  measured as zero.
- Stack and compare all-on vs all-off. Repeat only inside the noise, and bisect only on a failure.
- Check exactness for every lever (form-state hash, verify modes, GPU readback) before it becomes the default.
- Keep a tooling-off control. One "stutter" was the measuring harness's own hung action and polling.
- Some saves crash on direct main-menu loads. A stepping load through a small save avoided it, with 0 crashes in 7
  loads.
- Frame generation on a 4-core CPU did worse than no frame generation
  ([note](ideas.md#frame-gen-small-cpu)).
