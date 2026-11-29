"""modlist-optimizer: scan, clone, apply/revert and measure performance levers for an MO2-managed Skyrim SE/AE list."""
from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

from . import __version__, apply, catalog, clone, contribute, formstate, measure, report, scan, stats
from .mo2 import Instance


def _profile(args):
    inst = Instance.open(args.instance)
    return inst, inst.profile(args.profile)


def cmd_ideas(args) -> int:
    for status in (catalog.SHIPPED, catalog.TODO, catalog.REJECTED):
        if args.status and args.status != status:
            continue
        print(f"## {status}")
        for idea in catalog.IDEAS:
            if idea.status == status:
                print(f"  {idea.id:32} {idea.title}")
    return 0


def cmd_scan(args) -> int:
    inst, prof = _profile(args)
    result = scan.scan(inst, prof, old_days=args.old_days, walk=not args.no_walk)
    md = scan.render_markdown(result)
    if args.json:
        Path(args.json).write_text(result.to_json() + "\n")
    if args.md:
        Path(args.md).write_text(md)
    if not args.md:
        print(md)
    return 0


def cmd_clone(args) -> int:
    inst = Instance.open(args.instance)
    if apply.mo2_running():
        print("Mod Organizer is running; close it first.", file=sys.stderr)
        return 2
    dst = clone.clone_profile(inst, args.source, args.target, saves=args.saves, devtools_marker=not args.no_devtools_marker)
    print(f"cloned {args.source!r} -> {dst}")
    print("The source profile was not changed. Select the clone in MO2 (or pass -p to ModOrganizer.exe) to use it.")
    return 0


def cmd_apply(args) -> int:
    inst, prof = _profile(args)
    ids = list(args.idea or [])
    # The full walk is needed for --all-applicable: NspPerf only pays off above a loose-file count.
    result = scan.scan(inst, prof, walk=args.all_applicable)
    if args.all_applicable:
        ids += [f.id for f in result.findings if f.status == catalog.SHIPPED and f.applies and f.id not in ids]
    if not ids:
        print("nothing to apply: pass --idea <id> (see `modlist-optimizer ideas`) or --all-applicable", file=sys.stderr)
        return 2
    facts = result.facts
    done = apply.apply(inst, prof, ids, Path(args.plugin_dir) if args.plugin_dir else None, facts,
                       allow_missing_dll=args.no_dll)
    print("applied: " + (", ".join(done) or "nothing new"))
    return 0


def cmd_revert(args) -> int:
    inst, prof = _profile(args)
    undone = apply.revert(inst, prof, None if args.all else (args.idea or []))
    print("reverted: " + (", ".join(undone) or "nothing"))
    return 0


def cmd_status(args) -> int:
    _, prof = _profile(args)
    print(json.dumps(apply.status(prof), indent=2))
    return 0


def cmd_report(args) -> int:
    inst, prof = _profile(args)
    out = report.write(inst, prof, Path(args.out), Path(args.results) if args.results else None,
                       Path(args.scan) if args.scan else None, args.base, args.opt, open_browser=not args.no_open, share=args.share)
    print(f"report: {out.resolve()}")
    return 0


def cmd_measure(args) -> int:
    if args.measure == "plan":
        print(measure.PROTOCOL)
        print("skyrim-devtools installed:", "yes" if measure.devtools_available() else f"no ({measure.DEVTOOLS_URL})")
        return 0
    if args.measure == "compare":
        print(stats.compare(stats.read_results(Path(args.results)), args.base, args.opt))
        return 0
    if args.measure == "frames":
        times = [float(x) for x in Path(args.file).read_text().split()]
        print(json.dumps(stats.summarize(times), indent=2))
        return 0
    if args.measure == "startup":
        out = measure.run(measure.startup_command(Path(args.config)), args.launch)
        if out is not None:
            row = {"kind": "startup", "scene": "startup", "arm": args.arm, **measure.parse_startup(out)}
            measure.record(Path(args.results), row)
            print(json.dumps(row))
        return 0
    if args.measure == "scene":
        out_dir = Path(args.out) / f"{args.scene}-{args.arm}"
        cmd = measure.scene_command(Path(args.config), out_dir, args.seconds, args.phase, args.save, args.cell, args.threads)
        if measure.run(cmd, args.launch) is not None:
            row = {"kind": "scene", "scene": args.scene, "arm": args.arm, **measure.parse_scene(out_dir)}
            measure.record(Path(args.results), row)
            print(json.dumps(row))
        return 0
    return 2


def cmd_verify(args) -> int:
    ref = formstate.read_log(Path(args.reference))
    worst = 0
    for other in args.other:
        result = formstate.compare(ref, formstate.read_log(Path(other)))
        print(f"{other}: {result['verdict']}; plugin lists {result.get('files', 'n/a')}")
        for line in result["details"]:
            print("   " + line)
        worst = max(worst, 0 if result["verdict"] in ("MATCH", "EXACT") else 1)
    return worst


def cmd_contribute(args) -> int:
    repo = Path(args.repo)
    files = [Path(f) for f in args.files] if args.files else contribute.changed_files(repo)
    print("Would be published:" if files else "Nothing changed in the checkout.")
    for f in files:
        # Relative and with forward slashes, so the list reads the same on every OS and shows no home folder.
        print(f"  {f.relative_to(repo).as_posix() if f.is_relative_to(repo) else f}")
    findings = contribute.check(files)
    for x in findings:
        print(f"SCRUB {x['rule']}: {x['file']}:{x['line']}: {x['text']}")
    print("scrub check: " + ("clean" if not findings else f"{len(findings)} finding(s); fix or justify before publishing"))
    return 1 if findings else 0


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(prog="modlist-optimizer", description=__doc__)
    p.add_argument("--version", action="version", version=__version__)
    sub = p.add_subparsers(dest="command", required=True)

    s = sub.add_parser("ideas", help="list the catalog")
    s.add_argument("--status", choices=[catalog.SHIPPED, catalog.TODO, catalog.REJECTED])
    s.set_defaults(func=cmd_ideas)

    s = sub.add_parser("scan", help="static scan: which ideas apply (no launch, no writes)")
    s.add_argument("instance")
    s.add_argument("--profile", required=True)
    s.add_argument("--json", help="also write the result as JSON here")
    s.add_argument("--md", help="write the markdown report here instead of printing it")
    s.add_argument("--old-days", type=float, default=60.0, help="age that counts as old data (default 60)")
    s.add_argument("--no-walk", action="store_true", help="skip the full file walk (loose/BSA counts, data age)")
    s.set_defaults(func=cmd_scan)

    s = sub.add_parser("clone-profile", help="copy a profile; never modifies the source, never overwrites")
    s.add_argument("instance")
    s.add_argument("--from", dest="source", required=True)
    s.add_argument("--to", dest="target", required=True, help="new profile name, e.g. '<modlist>-devtools'")
    s.add_argument("--saves", default="none", help="local saves to copy: none (default), all, or one save name")
    s.add_argument("--no-devtools-marker", action="store_true",
                   help="do not mark the clone as a skyrim-devtools test profile")
    s.set_defaults(func=cmd_clone)

    for name, func, text in (("apply", cmd_apply, "turn ideas on in a cloned profile"),
                             ("revert", cmd_revert, "turn ideas off again, exactly")):
        s = sub.add_parser(name, help=text)
        s.add_argument("instance")
        s.add_argument("--profile", required=True, help="a profile made by clone-profile")
        s.add_argument("--idea", action="append", help="idea id; repeatable")
        if name == "apply":
            s.add_argument("--all-applicable", action="store_true", help="every shipped idea the scan marks 'yes'")
            s.add_argument("--plugin-dir", help="folder with the built NspStartup/NspPerf/PerfFixes DLLs")
            s.add_argument("--no-dll", action="store_true", help="set up the mods without DLLs (add them later)")
        else:
            s.add_argument("--all", action="store_true", help="revert everything this tool applied")
        s.set_defaults(func=func)

    s = sub.add_parser("status", help="show what is applied in a cloned profile")
    s.add_argument("instance")
    s.add_argument("--profile", required=True)
    s.set_defaults(func=cmd_status)

    s = sub.add_parser("report", help="write the final HTML breakdown (changes, why, diffs, results) and open it")
    s.add_argument("instance")
    s.add_argument("--profile", required=True, help="the cloned profile")
    s.add_argument("--results", help="results.jsonl from `measure` for the before/after table")
    s.add_argument("--scan", help="scan.json from `scan --json` for the ideas waiting for a decision")
    s.add_argument("--base", default="off", help="arm label of the original state (default off)")
    s.add_argument("--opt", default="on", help="arm label of the optimized state (default on)")
    s.add_argument("--out", default="modlist-optimizer-report.html", help="ends in .md: Markdown (for a gist or issue)")
    s.add_argument("--share", action="store_true", help="replace local paths and user names with placeholders")
    s.add_argument("--no-open", action="store_true", help="write the file without opening the browser")
    s.set_defaults(func=cmd_report)

    m = sub.add_parser("measure", help="live A/B through skyrim-devtools (dry run unless --launch)")
    msub = m.add_subparsers(dest="measure", required=True)
    msub.add_parser("plan", help="print the A/B protocol")
    c = msub.add_parser("compare", help="compare two arms from a results file")
    c.add_argument("results")
    c.add_argument("--base", default="off")
    c.add_argument("--opt", default="on")
    f = msub.add_parser("frames", help="summarise a file of frame times in ms (whitespace separated)")
    f.add_argument("file")
    for name in ("startup", "scene"):
        x = msub.add_parser(name)
        x.add_argument("--config", required=True, help="skyrim-devtools host config (JSON)")
        x.add_argument("--arm", required=True, help="label, e.g. off / on")
        x.add_argument("--results", default="results.jsonl")
        x.add_argument("--launch", action="store_true", help="actually start the game")
        if name == "scene":
            x.add_argument("--scene", required=True, help="label for this scene")
            x.add_argument("--phase", default="walk", help="idle | walk | coc:<cell>[,<back>]")
            x.add_argument("--seconds", type=int, default=60)
            x.add_argument("--save")
            x.add_argument("--cell")
            x.add_argument("--threads", default="main")
            x.add_argument("--out", default="measure-runs")
    m.set_defaults(func=cmd_measure)

    k = sub.add_parser("contribute", help="list what a contribution would publish and scrub-check it (no network)")
    k.add_argument("--dry-run", action="store_true", required=True, help="required: this command never publishes")
    k.add_argument("--repo", default=".", help="the checkout holding the changes (default: current folder)")
    k.add_argument("files", nargs="*", help="files to check instead of git's changed files")
    k.set_defaults(func=cmd_contribute)

    v = sub.add_parser("verify-form-state", help="compare NspStartup form-state hashes (exactness of load levers)")
    v.add_argument("reference", help="NspStartup.log of the levers-off run")
    v.add_argument("other", nargs="+", help="NspStartup.log of runs to check")
    v.set_defaults(func=cmd_verify)
    return p


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    try:
        return args.func(args)
    except (apply.ApplyError, clone.CloneError, measure.MeasureError, FileNotFoundError) as error:
        print(f"error: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
