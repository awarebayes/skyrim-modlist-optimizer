#!/usr/bin/env python3
"""Writes the README charts as static SVGs under docs/img/ (stdlib only, data inline, rerunnable).

Each SVG carries its own light and dark styles (prefers-color-scheme), because GitHub renders README SVGs through
<img>, where scripts and page CSS do not reach. `--preview DIR` also writes copies with a solid background and the
light or dark styles forced, for rendering to PNG and checking the layout.

All numbers are from one modlist (Nordic Souls 3 PBR) on one PC; see docs/case-study-nsp.md."""
from __future__ import annotations

import argparse
from pathlib import Path
from xml.sax.saxutils import escape

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "docs" / "img"
WIDTH = 760
FONT = 'system-ui,-apple-system,"Segoe UI",Roboto,Helvetica,Arial,sans-serif'

LIGHT = {"ink": "#1f2328", "muted": "#59636e", "grid": "#e4e7eb", "axis": "#afb8c1", "opt": "#2a78d6",
         "orig": "#a3a29b", "misc": "#d4760f", "bg": "#ffffff"}
DARK = {"ink": "#e6edf3", "muted": "#9198a1", "grid": "#2a2f36", "axis": "#4a525c", "opt": "#3987e5",
        "orig": "#6b6a64", "misc": "#d18245", "bg": "#0d1117"}


def rules(c: dict) -> str:
    return (f".t{{fill:{c['ink']}}}.m{{fill:{c['muted']}}}.g{{stroke:{c['grid']}}}.ax{{stroke:{c['axis']}}}"
            f".opt{{fill:{c['opt']}}}.orig{{fill:{c['orig']}}}.misc{{fill:{c['misc']}}}"
            f".lopt{{stroke:{c['opt']}}}.hole{{fill:{c['bg']}}}.conn{{stroke:{c['axis']}}}")


def style(mode: str) -> str:
    base = f"text{{font-family:{FONT};font-size:12px}}.h{{font-size:15px;font-weight:600}}.b{{font-weight:600}}"
    if mode == "auto":
        return base + rules(LIGHT) + "@media (prefers-color-scheme: dark){" + rules(DARK) + "}"
    return base + rules(LIGHT if mode == "light" else DARK)


def text(x, y, s, cls="t", anchor="start", extra=""):
    return f'<text x="{x:.1f}" y="{y:.1f}" class="{cls}" text-anchor="{anchor}"{extra}>{escape(s)}</text>'


def hbar(x0, x1, y, h, cls, round_end="right", r=4):
    """Horizontal bar with only its data end rounded."""
    x0, x1 = min(x0, x1), max(x0, x1)
    w = x1 - x0
    r = min(r, w / 2, h / 2)
    if round_end == "right":
        d = (f"M{x0:.1f},{y:.1f}H{x1 - r:.1f}Q{x1:.1f},{y:.1f} {x1:.1f},{y + r:.1f}V{y + h - r:.1f}"
             f"Q{x1:.1f},{y + h:.1f} {x1 - r:.1f},{y + h:.1f}H{x0:.1f}Z")
    else:
        d = (f"M{x1:.1f},{y:.1f}H{x0 + r:.1f}Q{x0:.1f},{y:.1f} {x0:.1f},{y + r:.1f}V{y + h - r:.1f}"
             f"Q{x0:.1f},{y + h:.1f} {x0 + r:.1f},{y + h:.1f}H{x1:.1f}Z")
    return f'<path d="{d}" class="{cls}"/>'


def legend(items, x, y):
    out = []
    for label, cls in items:
        out.append(f'<rect x="{x}" y="{y - 9}" width="12" height="10" rx="2" class="{cls}"/>')
        out.append(text(x + 17, y, label, "m"))
        x += 17 + 6.6 * len(label) + 22
    return "".join(out)


def document(height, body, title, desc, mode):
    bg = "" if mode == "auto" else f'<rect width="100%" height="100%" fill="{(LIGHT if mode == "light" else DARK)["bg"]}"/>'
    return (f'<svg xmlns="http://www.w3.org/2000/svg" width="{WIDTH}" height="{height}" viewBox="0 0 {WIDTH} {height}" '
            f'role="img" aria-labelledby="title desc"><title id="title">{escape(title)}</title>'
            f'<desc id="desc">{escape(desc)}</desc><style>{style(mode)}</style>{bg}{body}</svg>\n')


def waterfall(title, subtitle, steps, unit, ticks, note, mode):
    """steps: (label, value, kind) with kind total | lever | misc; a lever/misc value is a (negative) change."""
    left, right, top, row = 300, WIDTH - 70, 92, 27
    vmax = ticks[-1]
    sx = lambda v: left + (right - left) * v / vmax  # noqa: E731
    height = top + row * len(steps) + 56 + (18 if note else 0)
    out = [text(24, 30, title, "t h"), text(24, 50, subtitle, "m"),
           legend([("Total", "orig"), ("Saving from a lever", "opt"), ("Not tied to one change", "misc")], 24, 74)]
    plot_bottom = top + row * len(steps) - 4
    for t in ticks:
        x = sx(t)
        out.append(f'<line x1="{x:.1f}" y1="{top - 8}" x2="{x:.1f}" y2="{plot_bottom}" class="g"/>')
        out.append(text(x, plot_bottom + 16, f"{t:g}", "m", "middle"))
    out.append(text(right, plot_bottom + 32, unit, "m", "end"))
    level = 0.0
    prev_y = None
    for i, (label, value, kind) in enumerate(steps):
        y = top + i * row
        bh = 14
        by = y + (row - bh) / 2 - 4
        out.append(text(left - 12, by + 11, label, "t" if kind == "total" else "m", "end"))
        if kind == "total":
            level = value
            out.append(hbar(sx(0), sx(value), by, bh, "orig", "right"))
            out.append(text(sx(value) + 6, by + 11, f"{value:g} {unit}", "t b"))
        else:
            start, end = level, level + value
            cls = "opt" if kind == "lever" else "misc"
            out.append(hbar(sx(end), sx(start), by, bh, cls, "left"))
            out.append(text(sx(end) - 6, by + 11, f"{value:+g}".replace("-", "−"), "t", "end"))
            level = end
        if prev_y is not None:
            out.append(f'<line x1="{sx(prev_level):.1f}" y1="{prev_y + bh:.1f}" x2="{sx(prev_level):.1f}" '
                       f'y2="{by:.1f}" class="conn" stroke-width="1" stroke-dasharray="2 2"/>')
        prev_y, prev_level = by, level
    if note:
        out.append(text(24, height - 14, note, "m"))
    return document(height, "".join(out), title, subtitle, mode)


def paired(title, subtitle, rows, unit, ticks, better, notes, mode):
    """rows: (label, original, optimized, note) as two thin bars per row, value labels and % change."""
    left, right, top, group = 170, WIDTH - 150, 92, 46
    vmax = ticks[-1]
    sx = lambda v: left + (right - left) * v / vmax  # noqa: E731
    height = top + group * len(rows) + 40 + 18 * len(notes)
    out = [text(24, 30, title, "t h"), text(24, 50, subtitle, "m"),
           legend([("Original", "orig"), ("Optimized", "opt")], 24, 74),
           text(WIDTH - 24, 74, "change", "m", "end")]
    plot_bottom = top + group * len(rows) - 6
    for t in ticks:
        x = sx(t)
        out.append(f'<line x1="{x:.1f}" y1="{top - 8}" x2="{x:.1f}" y2="{plot_bottom}" class="g"/>')
        out.append(text(x, plot_bottom + 16, f"{t:g}", "m", "middle"))
    out.append(text(right, plot_bottom + 32, unit, "m", "end"))
    for i, (label, a, b, note) in enumerate(rows):
        y = top + i * group
        bh = 12
        out.append(text(left - 12, y + 19, label, "t b" if label.startswith("All") else "t", "end"))
        out.append(hbar(sx(0), sx(a), y + 2, bh, "orig"))
        out.append(text(sx(a) + 6, y + 12, f"{a:g}", "m"))
        out.append(hbar(sx(0), sx(b), y + 2 + bh + 2, bh, "opt"))
        out.append(text(sx(b) + 6, y + 12 + bh + 2, f"{b:g}", "t b"))
        change = (b - a) / a * 100
        good = change > 0 if better == "higher" else change < 0
        label_change = f"{change:+.1f}%".replace("-", "−")
        out.append(text(WIDTH - 24, y + 19, label_change, "t b" if good else "t", "end"))
        if note:
            out.append(text(WIDTH - 24, y + 33, note, "m", "end"))
    for k, n in enumerate(notes):
        out.append(text(24, height - 14 - 18 * (len(notes) - 1 - k), n, "m"))
    return document(height, "".join(out), title, subtitle, mode)


def playable(mode):
    title = "Launch to playable (save loaded), seconds"
    subtitle = "Lower is better. The original value is an estimate summed from phases, not one measured run."
    points = [("Original", "", 165.0, True), ("+ Modex handler", "on its own thread", 77.9, False),
              ("+ five more", "handlers parallel", 72.5, False), ("+ file-array and", "position caches", 66.8, False),
              ("Now", "+ dynamic_cast cache", 64.1, False)]
    left, right, top, bottom = 70, WIDTH - 110, 70, 300
    vmax = 180
    sy = lambda v: bottom - (bottom - top) * v / vmax  # noqa: E731
    xs = [left + (right - left) * i / (len(points) - 1) for i in range(len(points))]
    out = [text(24, 30, title, "t h"), text(24, 50, subtitle, "m")]
    for t in range(0, 181, 30):
        out.append(f'<line x1="{left}" y1="{sy(t):.1f}" x2="{right}" y2="{sy(t):.1f}" class="g"/>')
        out.append(text(left - 10, sy(t) + 4, f"{t}", "m", "end"))
    out.append(f'<path d="M{xs[0]:.1f},{sy(points[0][2]):.1f}L{xs[1]:.1f},{sy(points[1][2]):.1f}" fill="none" '
               f'class="lopt" stroke-width="2" stroke-dasharray="5 4"/>')
    line = "".join(f"{'M' if i == 1 else 'L'}{xs[i]:.1f},{sy(p[2]):.1f}" for i, p in enumerate(points) if i >= 1)
    out.append(f'<path d="{line}" fill="none" class="lopt" stroke-width="2"/>')
    for i, (l1, l2, v, estimate) in enumerate(points):
        x, y = xs[i], sy(v)
        if estimate:
            out.append(f'<circle cx="{x:.1f}" cy="{y:.1f}" r="5" class="hole lopt" stroke-width="2"/>')
            out.append(text(x + 10, y + 4, "165 (estimate)", "t b"))
        else:
            out.append(f'<circle cx="{x:.1f}" cy="{y:.1f}" r="5" class="opt hole-ring"/>')
            out.append(text(x, y - 12, f"{v:g}", "t b", "middle"))
        anchor = "start" if i == 0 else "middle"
        tx = x - 4 if i == 0 else x
        out.append(text(tx, bottom + 20, l1, "t", anchor))
        if l2:
            out.append(text(tx, bottom + 36, l2, "m", anchor))
    height = bottom + 56
    return document(height, "".join(out), title, subtitle, mode)


STARTUP = [
    ("Original", 131.0, "total"),
    ("NspPerf (merged loose-file tree)", -50.0, "lever"),
    ("CNO sleep, shader cache, KID, UI defer", -20.9, "lever"),
    ("Hook batching + unpaired runs", -6.7, "misc"),
    ("Large-ref index + cwd cache", -7.9, "lever"),
    ("INI cache", -1.8, "lever"),
    ("Modex handler parallel", -0.9, "lever"),
    ("Five more handlers parallel", -0.35, "lever"),
    ("File-array index + position cache", -2.45, "lever"),
    ("dynamic_cast cache", -0.98, "lever"),
    ("Run-to-run drift", -0.72, "misc"),
    ("Now", 38.3, "total"),
]

SAVE = [
    ("Original", 34.5, "total"),
    ("Earlier fixes + drift", -2.8, "misc"),
    ("File-array index + position cache", -5.2, "lever"),
    ("Run-to-run", -0.5, "misc"),
    ("Now", 26.0, "total"),
]

FPS = [
    ("Riverwood idle", 78.4, 100.9, ""), ("Riverwood walk", 107.5, 123.5, ""),
    ("Riverwood combat", 91.4, 127.0, ""), ("Whiterun market", 110.3, 127.1, ""),
    ("Whiterun combat", 93.9, 118.7, ""), ("All scenes", 101.0, 123.0, ""),
]

E2E_NOTE = "One run per arm, frame generation off. This run predates PerfFixes M10 and the quiet-log fix."


def charts(mode: str) -> dict[str, str]:
    return {
        "startup-waterfall.svg": waterfall(
            "Startup to a usable main menu, seconds",
            "Each step is one stacked all-on vs all-off comparison; spread between runs was 2-3 s.",
            STARTUP, "s", [0, 20, 40, 60, 80, 100, 120, 140], "", mode),
        "launch-to-playable.svg": playable(mode),
        "save-load-waterfall.svg": waterfall(
            "Save load, seconds",
            "The final value alternates between about 24.4 and 28.7 s from run to run; 26 s is typical.",
            SAVE, "s", [0, 10, 20, 30, 40], "", mode),
        "fps-by-scene.svg": paired(
            "Average fps by scene", "Higher is better.", FPS, "fps", [0, 25, 50, 75, 100, 125, 150], "higher",
            [E2E_NOTE], mode),
    }


def main() -> None:
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--out", type=Path, default=OUT)
    p.add_argument("--preview", type=Path, help="also write forced light/dark copies here for PNG review")
    args = p.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    for name, svg in charts("auto").items():
        (args.out / name).write_text(svg, encoding="utf-8")
        print(args.out / name)
    if args.preview:
        args.preview.mkdir(parents=True, exist_ok=True)
        for mode in ("light", "dark"):
            for name, svg in charts(mode).items():
                (args.preview / name.replace(".svg", f"-{mode}.svg")).write_text(svg, encoding="utf-8")


if __name__ == "__main__":
    main()
