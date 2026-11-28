"""Frame-time statistics and arm comparisons.

Average fps alone hides stutter: a scene can gain fps and still feel worse. Read three numbers together: average
fps (throughput), p99 frame time (the slow tail you feel) and hitches per minute (frames over 2x the median and over
33 ms). A change that raises fps but worsens p99 usually means the scene went GPU-bound (see SKILL.md)."""
from __future__ import annotations

import json
import math
import statistics
from collections import defaultdict
from pathlib import Path


def percentile(sorted_ms: list[float], q: float) -> float:
    """Nearest-rank percentile."""
    if not sorted_ms:
        raise ValueError("no frames")
    rank = max(1, min(len(sorted_ms), math.ceil(q * len(sorted_ms) - 1e-9)))
    return sorted_ms[rank - 1]


def summarize(frame_ms: list[float]) -> dict:
    if not frame_ms:
        raise ValueError("no frames")
    times = sorted(frame_ms)
    total_s = sum(frame_ms) / 1000.0
    median = statistics.median(times)
    per_min = lambda n: round(n / total_s * 60.0, 1) if total_s else 0.0  # noqa: E731
    return {
        "frames": len(times),
        "seconds": round(total_s, 2),
        "fps": round(len(times) / total_s, 1),
        "meanMs": round(total_s * 1000.0 / len(times), 2),
        "p50Ms": round(percentile(times, 0.50), 2),
        "p99Ms": round(percentile(times, 0.99), 2),
        "p999Ms": round(percentile(times, 0.999), 2),
        "maxMs": round(times[-1], 2),
        "over2xMedianPerMin": per_min(sum(1 for t in times if t > 2 * median)),
        "over33PerMin": per_min(sum(1 for t in times if t > 33.0)),
        "over100PerMin": per_min(sum(1 for t in times if t > 100.0)),
    }


def read_results(path: Path) -> list[dict]:
    rows = []
    for line in path.read_text().splitlines():
        line = line.strip()
        if line:
            rows.append(json.loads(line))
    return rows


METRICS = (
    ("fps", "avg fps", True),
    ("p99Ms", "p99 ms", False),
    ("maxMs", "worst frame ms", False),
    ("mainMenuSeconds", "to main menu s", False),
    ("loadSeconds", "save load s", False),
)


def compare(rows: list[dict], base: str, opt: str) -> str:
    """Markdown table, one row per (kind, scene), mean of the runs in each arm. With one run per arm the change
    must exceed the scene's known run-to-run spread before it means anything."""
    grouped: dict[tuple[str, str], dict[str, list[dict]]] = defaultdict(lambda: defaultdict(list))
    for r in rows:
        grouped[(r.get("kind", "scene"), r.get("scene", "-"))][r["arm"]].append(r)
    header = "| kind | scene | metric | " + f"{base} | {opt} | change | runs |"
    lines = [header, "|---|---|---|---|---|---|---|"]
    for (kind, scene), arms in sorted(grouped.items()):
        a, b = arms.get(base, []), arms.get(opt, [])
        for key, label, _higher_better in METRICS:
            va = [r[key] for r in a if r.get(key) is not None]
            vb = [r[key] for r in b if r.get(key) is not None]
            if not va or not vb:
                continue
            ma, mb = statistics.fmean(va), statistics.fmean(vb)
            change = f"{(mb - ma) / ma * 100:+.1f}%" if ma else "n/a"
            lines.append(f"| {kind} | {scene} | {label} | {ma:.2f} | {mb:.2f} | {change} | {len(va)}/{len(vb)} |")
    return "\n".join(lines) + "\n"
