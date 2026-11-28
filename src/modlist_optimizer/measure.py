"""Live A/B measurement through skyrim-devtools (https://github.com/Mudcrab-Team/skyrim-devtools).

This module only builds and runs skyrim-devtools commands and records their numbers; the game launch, scripted
scenes, frame statistics and profiler all live in skyrim-devtools. Every command prints what it would run and
launches the game only with --launch, so an agent can show the plan to the user first."""
from __future__ import annotations

import gzip
import json
import shutil
import subprocess
from pathlib import Path

DEVTOOLS_URL = "https://github.com/Mudcrab-Team/skyrim-devtools"


class MeasureError(RuntimeError):
    pass


def devtools_available() -> bool:
    return shutil.which("skyrim-devtools-smoke") is not None and shutil.which("skyrim-devtools-profile") is not None


def startup_command(config: Path) -> list[str]:
    # One launch -> main menu -> save load -> clean stop; the last JSON line holds mainMenuSeconds and loadSeconds.
    return ["skyrim-devtools-smoke", "--config", str(config), "--mode", "windowed", "--cycles", "1"]


def scene_command(config: Path, out: Path, seconds: int, phase: str, save: str | None, cell: str | None,
                  threads: str) -> list[str]:
    cmd = ["skyrim-devtools-profile", "record", "--config", str(config), "--seconds", str(seconds), "--phase", phase,
           "--threads", threads, "--out", str(out)]
    if save:
        cmd += ["--save", save]
    if cell:
        cmd += ["--cell", cell]
    return cmd


def parse_startup(stdout: str) -> dict:
    timings = None
    for line in stdout.splitlines():
        line = line.strip()
        if line.startswith("{") and "mainMenuSeconds" in line:
            timings = json.loads(line)
    if timings is None:
        raise MeasureError("skyrim-devtools-smoke printed no timings line")
    out = {"mainMenuSeconds": timings.get("mainMenuSeconds"), "loadSeconds": timings.get("loadSeconds")}
    stats = timings.get("frameStats") or {}
    for key in ("fps", "p50Ms", "p99Ms", "maxMs"):
        if stats.get(key) is not None:
            out[key] = stats[key]
    return out


def parse_scene(out_dir: Path) -> dict:
    raw = out_dir / "raw.json.gz"
    if not raw.exists():
        raise MeasureError(f"{raw} not found; did the profile record finish?")
    with gzip.open(raw, "rt") as f:
        context = json.load(f).get("context", {})
    return {k: context.get(k) for k in ("fps", "p50Ms", "p99Ms", "frames") if context.get(k) is not None}


def run(cmd: list[str], launch: bool) -> str | None:
    print("$ " + " ".join(f'"{c}"' if " " in c else c for c in cmd))
    if not launch:
        print("(dry run: add --launch to start the game)")
        return None
    if not devtools_available():
        raise MeasureError(f"skyrim-devtools is not installed; see {DEVTOOLS_URL} (pip install it next to this tool)")
    done = subprocess.run(cmd, capture_output=True, text=True)
    if done.returncode != 0:
        raise MeasureError(f"{cmd[0]} failed ({done.returncode}):\n{done.stdout[-2000:]}\n{done.stderr[-2000:]}")
    return done.stdout


def record(results: Path, row: dict) -> None:
    results.parent.mkdir(parents=True, exist_ok=True)
    with results.open("a") as f:
        f.write(json.dumps(row, sort_keys=True) + "\n")


PROTOCOL = """\
A/B protocol (see skills/modlist-optimizer/SKILL.md):
  1. modlist-optimizer clone-profile <instance> --from <played profile> --to <name>-devtools
  2. Point the skyrim-devtools host config at MO2 with that profile (skyrim-devtools docs/profiling.md,
     "Profiling a mod manager setup"), with MO2 closed beforehand.
  3. Warm up once: launch with every candidate on, so shader/KID caches are built; discard that run.
  4. Arm "off": modlist-optimizer revert ... ; measure startup/scene --arm off
     Arm "on":  modlist-optimizer apply ... <all candidates> ; measure startup/scene --arm on
     One run per arm. Repeat a pair only when the difference is inside the scene's run-to-run noise.
  5. modlist-optimizer measure compare results.jsonl --base off --opt on
  6. If "on" is worse or crashes, bisect: halve the candidate set and measure again.
"""
