---
name: modlist-optimizer
description: Profile and optimize a Skyrim SE/AE modlist managed by Mod Organizer 2 (Wabbajack lists included) for startup time, save/cell load time and frame time. Use when someone wants their modlist to start, load or run faster, asks why it stutters, wants to A/B a performance mod or SKSE plugin, or wants to know which of the known levers (NspStartup, NspPerf, PerfFixes, quiet logs, stale-data refresh, ...) apply to their list. Measure first, change only a cloned profile, verify exactness.
---

# Modlist optimizer

You optimize a user's MO2-managed Skyrim SE/AE modlist. The repository gives you:

- `modlist-optimizer` (Python CLI, `pip install -e .`): `scan`, `clone-profile`, `apply` / `revert` / `status`,
  `measure ...`, `report`, `verify-form-state`, `contribute --dry-run`, `ideas`.
- `docs/ideas.md`: every known lever with detection hint, measured example gain, risk, verification and off switch,
  plus the rejected ones. Read the entry before you propose an idea.
- `plugins/`: source of three optional SKSE plugins (NspStartup, NspPerf, PerfFixes). The user builds them on
  Windows (`plugins/README.md`); `apply --plugin-dir` installs the DLLs into the clone.
- `docs/case-study-nsp.md`: one full worked example with numbers.
- Live measurement uses [skyrim-devtools](https://github.com/Mudcrab-Team/skyrim-devtools) (game launch, scripted
  scenes, frame stats, sampling profiler, I/O trace). `docs/measuring.md` says how to wire it to an MO2 profile.

## Safety rules (never break these)

1. **Only ever touch a cloned profile.** Start with `modlist-optimizer clone-profile <instance> --from <played>
   --to <played>-devtools`. `apply`/`revert` refuse any profile that `clone-profile` did not make. Never edit the
   played profile, another mod's files, the game folder or the user's saves. Override mods (a copy of an INI with
   one key changed, at top priority) are how settings change.
2. **Close MO2 before `clone-profile`, `apply` and `revert`**: it rewrites modlist.txt from memory on exit.
3. **Never disable gameplay features** to win time: no turning off mods, scripts, autosave, NPC AI, effects or
   quality settings as an "optimization". A lever must keep the game's behaviour identical (or be verified exact).
4. **Visual changes need the user's explicit yes** (reflection rate, shadow settings, texture resolution, a mod
   update). So do changes to original files (stale-data refresh), mod versions and system settings (WER dumps).
   Bring the evidence and the trade-off, then ask. Everything marked "needs your yes" in the scan is in this group.
5. **Every lever is one ini key** and its off value restores the original behaviour. Keep it that way for anything
   you add.
6. Do not launch the game unless the user asked for live measurement; `measure` is a dry run without `--launch`.
7. Profiles, I/O traces and logs contain the user's paths and game addresses: keep them on the user's machine;
   never upload them or paste them into issues.

## Method: measure first, then optimize

### 1. Static scan (no launch)

```
modlist-optimizer scan "<MO2 instance>" --profile "<played profile>" --md scan.md --json scan.json
```

It reads modlist.txt, plugins.txt, profile INIs and the mods' winning files, and reports: runtime version,
Community Shaders and Engine Fixes state, KID / CNO / Wheeler / Modex etc. presence, loose vs BSA counts and
bytes, data age (hint for the SSD stale-data idea), debug/verbose switches in SKSE plugin INIs, and for each
catalog idea "yes / no / maybe" with the evidence. Show the user the table; it is the candidate list, not a result.

### 2. Baseline

Clone the profile, warm it up once, then measure the original state (all levers off) in the clone:
- startup: launch to main menu, and launch to playable (save loaded);
- save load and one cell load;
- 3-5 scenes of 40-80 s with scripted movement: idle in a town, a walk, a fight, a busy city market, a city fight.
  Ground movement only (no noclip, no `setpos` mid-scene); smooth camera turns; the same route in every arm.

**First-launch cache warmup.** The shader cache, KID cache and the OS file cache fill on the first launch after a
change. Run one warm-up launch with every candidate on and discard it, or the "on" arm is penalised and the "off"
arm (run second) flattered. After that, alternate or at least note which arm launched cold.

**Stepping-load trick for crashy saves.** Some saves crash intermittently when loaded straight from the main menu
(on NSP about 7 in 33 main-menu loads of one save, 0 in 7 when loaded from inside a running game). If a test save
crashes on load, load a small, stable save first, then load the test save from inside the game. Record the load
time of the second step, and do not compare it with direct main-menu loads.

### 3. Rank candidates by measured gain per effort

Use a profile, not a guess. On the measured list:
- Startup was dominated by a few serial items: USVFS file metadata (NspPerf), one plugin's fixed sleep, shader
  compiles, KID, a few DataLoaded handlers, two quadratic engine lookups. The `NspStartup.log` phase marks give
  per-plugin load and per-listener handler times directly.
- Frame time was main-thread bound; Community Shaders' readback and Engine Fixes' locked wrapper were the largest
  plugin costs; every other plugin was under 0.22 ms per frame.
- Loads were disk-bound once the CPU levers were in (see the stale-data idea).

Prefer a lever with a big measured ceiling and a small, exact implementation. Size before you build: a lever whose
ceiling is under the scene's noise floor (on NSP about 0.15 ms per function, about 1-2 s of startup) will not be
confirmable.

### 4. Stack fixes: all-on vs all-off

- Apply every candidate that passed its own exactness check, and compare **all-on vs all-off**, one run per arm.
- **Reps only within noise**: repeat a pair only when the difference is inside the scene's known run-to-run spread
  (on NSP: startup about 2-3 s, cell load about 3 s, fps in combat up to 15 %). Outside it, one pair decides.
- **Bisect on failure**: if all-on is worse, crashes or misbehaves, halve the set and measure again; do not
  serialise every lever into its own A/B up front.
- Then `modlist-optimizer measure compare results.jsonl --base off --opt on`.

```
modlist-optimizer measure plan                                # the protocol
modlist-optimizer revert  "<MO2 instance>" --profile <clone> --all
modlist-optimizer measure startup --config host.json --arm off --launch
modlist-optimizer measure scene   --config host.json --arm off --scene market --phase walk --save <save> --cell WhiterunOrigin --launch
modlist-optimizer apply   "<MO2 instance>" --profile <clone> --all-applicable --plugin-dir <built DLLs>
modlist-optimizer measure startup --config host.json --arm on --launch
modlist-optimizer measure scene   --config host.json --arm on  --scene market ...
modlist-optimizer measure compare results.jsonl
```

### 5. Verify exactness (a faster game that behaves differently is a bug)

- **Load levers: form-state hash.** Set `[Marks] bFormStateHash=1` in the clone's NspStartup.ini (the file in the
  "MLO NspStartup" mod), take one levers-off and one levers-on launch to the first load, then
  `modlist-optimizer verify-form-state off/NspStartup.log on/NspStartup.log`. MATCH or EXACT (only runtime-created
  leveled NPC bases differ, which they also do between two levers-off runs) passes; DIFFERENT fails the lever.
  The "plugin lists" line compares every form's list of defining plugins.
- **Levers with a verify mode** (`iIniCache=2`, `iFileArrayIndex=2`, `iFilePositionCache=2`, `iDynamicCastCache=2`,
  `iLargeRefIndex=2`, `[KidCache] iMode=1`, NspPerf `Verify=N`): run once in verify mode and require 0 mismatches.
- **Render levers: GPU readback.** PerfFixes' `iVerifyDedupEvery`, `iVerifyStateEvery`, `iVerifyOcclusionEvery`
  compare the live GPU/pipeline state or a private rebuild with what the fast path produced. Require tens of
  thousands of checks with 0 differences, spread over several scenes (sample every Nth, not the first N).
- Also diff the SKSE log folder between arms (asset counts, missing-asset or error lines) and look at the scene.

### 6. Report

Always finish with the browser report, also when nothing was measured. Also run it whenever the user asks to see
the report or what changed, at any point in the session (it only reads files):

```
modlist-optimizer report "<MO2 instance>" --profile <clone> --results results.jsonl --scan scan.json
```

It writes `modlist-optimizer-report.html` and opens it in the user's browser. The page shows:
- the before/after table, with run counts;
- every optimization that is on, with what it does and why (from `docs/ideas.md`), its risk and how it was checked,
  each setting's old and new value, and the command that undoes just that one;
- a diff of every file the optimizer wrote: the clone's `modlist.txt` against the played profile, each plugin INI
  against all-off, each override against the copy the game read before;
- the ideas still waiting for the user's decision.

Leave out `--results` or `--scan` if that step was not run. In chat, add only what the page cannot know: which
numbers are inside the noise, which levers you rejected or did not retry and why, and the decisions you need.
The page holds the user's paths, so it stays on their machine. If the user wants to share it, write
`--out report.md --share` (paths and user names replaced with placeholders), check it once more by hand, and show
it to them before it is published anywhere.

### 7. Offer to contribute (once)

Do this step only when the session produced something new: a new idea, a measured result for an existing idea on
a different modlist or PC, a rejected idea with numbers, a detection rule, or a bug fix in the CLI or plugins.

1. Run `gh auth status`. If no GitHub account is logged in, tell the user in one sentence that they can open an
   issue at https://github.com/awarebayes/skyrim-modlist-optimizer/issues (idea, result or bug form), and stop.
2. Otherwise ask the user **once**, in plain words, whether they want to contribute it to
   awarebayes/skyrim-modlist-optimizer. Show exactly what would be published: the catalog entry or case-study text,
   or the code diff. Ask separately whether to include a coarse hardware line (for example "8-core CPU, 32 GB,
   NVMe"); leave it out unless they say yes.
3. Never contribute without an explicit yes. A no, or no answer, is final for the session: do not ask again.
4. On yes:
   - `gh repo fork awarebayes/skyrim-modlist-optimizer --clone`, then make a branch in the fork's clone.
   - Put the change in the right place, following [CONTRIBUTING.md](../../CONTRIBUTING.md):
     - a `docs/ideas.md` entry using the catalog template (plus `catalog.py` if `apply` can turn it on);
     - or a new `docs/case-studies/<modlist>.md` using the case-study template;
     - or code plus tests.
   - Run `python -m pytest`.
   - Scrub before committing. Run `modlist-optimizer contribute --dry-run` in the clone and fix every finding. Check
     by hand too:
     - no user names, paths, IPs, host names or e-mail addresses;
     - no game files, bytes, disassembly or raw addresses, and no saves;
     - every number labelled "measured on one modlist/PC; yours will differ", with run counts.
     Modlist names and public mod names are fine.
   - Show the user the final `git diff` and get their go-ahead. Then commit, push to the fork, and open the PR with
     `gh pr create --repo awarebayes/skyrim-modlist-optimizer`, filling in `.github/PULL_REQUEST_TEMPLATE.md`.
   - Give the user the PR link.

## Reading frame-time stats

- **Average fps** is throughput. **p99 frame time** is the slow tail you feel. **Hitches per minute** (frames
  over 2x the median, over 33 ms, over 100 ms) are the stutter. Read all three; `measure frames <file>` prints
  them from a list of frame times.
- A lever that raises fps but worsens p99 in some scenes usually made those scenes **GPU-bound**: the CPU saving
  moved the bottleneck, and p99 now follows GPU frame-cost variance (NSP's M2/M6 case). That is not a regression
  in the lever; check GPU load in those scenes before rejecting it, and say so to the user.
- **Main-thread vs GPU bound.** In a skyrim-devtools profile, a CPU-bound frame shows the main thread on-CPU most of
  the frame (render setup, culling, job waits); a GPU-bound frame shows the main thread waiting in present/driver
  calls. With frame generation on, a QueryPerformanceCounter spin under the frame-generation swapchain's present is
  its own pacing, not lost work. Windows' "GPU Engine 3D" counter can read above 100 % at 1 s resolution on some
  drivers, so do not use it as a busy fraction.
- Frames inside loading screens and fades are not play: drop them (door autosaves sit inside the fade).
- Your own tooling can be the stutter: a hung scripted action or heavy polling made a 64 MiB page-fault train on
  NSP that vanished with the tooling off. Keep a "tooling off" control arm when a stutter looks odd.

## When a run crashes

- A crash in a levers-off arm is not evidence against the levers; keep a tally per arm.
- Note the signature (CrashLogger log), the save, the load path (main menu vs stepping load) and the arm.
- For crashes without a CrashLogger log, propose the WER LocalDumps idea (needs the user's yes).

## Writing a new lever

Follow the existing pattern: one ini key with an off value that restores the original, a verify mode that runs the
original too and counts mismatches, Address Library IDs (never raw addresses or byte signatures of the game
executable), a check that nothing else already hooks the target, and a log line saying it installed. Add an entry
to `docs/ideas.md` and `catalog.py` (tests check they match), including a rejected entry if it does not pay off.
