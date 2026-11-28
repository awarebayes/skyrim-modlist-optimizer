# skyrim-modlist-optimizer

An agent skill and a small Python tool for **profiling and optimizing any Skyrim SE/AE modlist managed by Mod
Organizer 2**, Wabbajack lists included. The method is to measure first and then change. Changes are made only in a
cloned profile, every lever is one ini key, and every lever is verified to leave the game's behaviour unchanged.

It generalizes two nights of performance work on one large Wabbajack list (Nordic Souls). On that list and that PC:
startup to a usable menu went from about 131 s to 38 s, average fps from 101 to 123, p99 frame time from 15.76 to
14.04 ms, save load from about 34.5 to 26 s, and launch to playable from about 165 s (estimate) to 64 s. Those
numbers come from one modlist on one PC; yours will differ. Details: [docs/case-study-nsp.md](docs/case-study-nsp.md).

## What is in it

| | |
|---|---|
| [skills/modlist-optimizer/SKILL.md](skills/modlist-optimizer/SKILL.md) | The method for an agent (Claude Code, or any agent via [AGENTS.md](AGENTS.md)): scan, baseline, rank by gain per effort, stack all-on vs all-off, verify exactness, report. Also covers how to read frame-time stats, the cache warmup, the stepping load for crashy saves, and the safety rules. |
| [docs/ideas.md](docs/ideas.md) | The catalog: every lever that shipped, the ideas not done yet, and the rejected ones with the reason. Each entry gives detection hints, an example gain, risk, verification and the off switch. |
| `modlist-optimizer` (Python ≥ 3.11, no dependencies) | `scan`, `clone-profile`, `apply` / `revert` / `status`, `measure ...`, `verify-form-state`, `ideas`. |
| [plugins/](plugins/README.md) | Sources of the optional SKSE plugins NspStartup (startup and load levers), NspPerf (USVFS metadata from a merged tree) and PerfFixes (frame-time levers), with ini files and CMake builds. |
| [docs/measuring.md](docs/measuring.md) | How live A/B runs use [skyrim-devtools](https://github.com/Mudcrab-Team/skyrim-devtools). |

## Quick start

```sh
git clone https://github.com/awarebayes/skyrim-modlist-optimizer
cd skyrim-modlist-optimizer
python -m pip install -e .            # Python 3.11+

# 1. Static scan: which ideas apply (reads files only, writes nothing)
modlist-optimizer scan "<MO2 instance>" --profile "<your profile>" --md scan.md --json scan.json

# 2. Clone the profile; everything else happens in the clone (close MO2 first)
modlist-optimizer clone-profile "<MO2 instance>" --from "<your profile>" --to "<your profile>-devtools"

# 3. Turn levers on in the clone (DLLs built from plugins/, see plugins/README.md)
modlist-optimizer apply "<MO2 instance>" --profile "<your profile>-devtools" --all-applicable --plugin-dir <built DLLs>
modlist-optimizer status "<MO2 instance>" --profile "<your profile>-devtools"

# 4. Measure off vs on (see docs/measuring.md); dry run unless --launch
modlist-optimizer measure plan

# 5. Undo exactly what apply did
modlist-optimizer revert "<MO2 instance>" --profile "<your profile>-devtools" --all
```

To use the skill with Claude Code, open this repository (the skill is linked under `.claude/skills/`), or copy
`skills/modlist-optimizer` to `~/.claude/skills/`. Then ask, for example: "my modlist takes two minutes to start,
find out why and fix what is safe to fix".

## Safety rules

- **Only a cloned profile is ever changed.** `apply` and `revert` refuse any profile that `clone-profile` did not
  make. The played profile, other mods' files, the game folder and saves are never written. Settings change through
  override mods: copies of an INI with one key changed, at top priority. Each change is recorded in a manifest in
  the clone, so `revert` is exact.
- `clone-profile` never modifies the source and refuses to overwrite an existing profile. It skips local saves by
  default because they can be gigabytes, and a measuring profile needs one known save. Use `--saves <name>` or
  `--saves all` to copy saves.
- No lever disables a gameplay feature. Visual changes, mod updates, rewrites of original files and system
  settings are catalog ideas that need the user's yes. `apply` refuses them.
- Close MO2 before `clone-profile`, `apply` and `revert`, because it rewrites modlist.txt on exit.
- Profiles, I/O traces and logs contain your paths and game addresses. Keep them local.

## Dependency: skyrim-devtools (live measurement)

Static work needs nothing else. Live A/B measurement (game launch, scripted scenes, frame stats, sampling profiler,
I/O trace, and sharing one test PC between agents) comes from
[Mudcrab-Team/skyrim-devtools](https://github.com/Mudcrab-Team/skyrim-devtools). Install it next to this tool:

```sh
python3.13 -m pip install -e '.[measure]'   # pulls skyrim-devtools from GitHub (it needs Python 3.13)
```

Then follow its setup (plugin build, Windows host) and [docs/measuring.md](docs/measuring.md) to point it at the
cloned MO2 profile.

## Contribute your optimizations

Measured something on your list? A new lever, a result on another modlist or PC, a rejected idea with numbers, a
detection rule or a fix are all welcome. [CONTRIBUTING.md](CONTRIBUTING.md) has the catalog and case-study
templates, the evidence expected and the privacy rules. The skill's agent offers this once at the end of a session,
shows you exactly what would be published, and only opens a pull request if you say yes.
`modlist-optimizer contribute --dry-run` shows what would be published and flags anything that looks private. You
can also open an issue (idea, result or bug form).

## Development

```sh
python -m pip install -e '.[test]'
python -m pytest
```

The tests build a small synthetic MO2 instance (no game files). Version blocks in fake DLLs and EXEs stand in for
the real files. The plugins are Windows-only and were not built for the first release; see
[plugins/README.md](plugins/README.md).

## Licence

MIT ([LICENSE](LICENSE)), except `plugins/NspStartup` and `plugins/PerfFixes`, which link CommonLibSSE-NG and are
GPL-3.0-or-later ([plugins/LICENSE-GPL-3.0.txt](plugins/LICENSE-GPL-3.0.txt)). This repository contains no game files,
binaries or dumps. Skyrim and related trademarks belong to their owners.

Two levers (the large-reference index and the interned plugin-list index) were found by reading the engine
reconstruction in [skyrim_decomp](https://github.com/Mudcrab-Team/skyrim_decomp). The code here hooks them through
Address Library IDs and describes them by behaviour.
