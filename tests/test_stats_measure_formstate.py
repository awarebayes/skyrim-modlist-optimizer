import gzip
import json
from pathlib import Path

import pytest

from modlist_optimizer import cli, formstate, measure, stats


def test_summarize():
    times = [10.0] * 980 + [40.0] * 19 + [120.0]
    s = stats.summarize(times)
    assert s["frames"] == 1000
    assert s["p50Ms"] == 10.0
    assert s["p99Ms"] == 40.0
    assert s["maxMs"] == 120.0
    total_min = sum(times) / 60000.0
    assert s["over33PerMin"] == round(20 / total_min, 1)
    assert s["over100PerMin"] == round(1 / total_min, 1)


def test_compare_table(tmp_path: Path):
    rows = [
        {"arm": "off", "kind": "scene", "scene": "idle", "fps": 100.0, "p99Ms": 15.0},
        {"arm": "on", "kind": "scene", "scene": "idle", "fps": 120.0, "p99Ms": 12.0},
        {"arm": "off", "kind": "startup", "scene": "startup", "mainMenuSeconds": 130.0},
        {"arm": "on", "kind": "startup", "scene": "startup", "mainMenuSeconds": 39.0},
    ]
    p = tmp_path / "r.jsonl"
    p.write_text("\n".join(json.dumps(r) for r in rows) + "\n")
    table = stats.compare(stats.read_results(p), "off", "on")
    assert "| scene | idle | avg fps | 100.00 | 120.00 | +20.0% | 1/1 |" in table
    assert "| startup | startup | to main menu s | 130.00 | 39.00 | -70.0% | 1/1 |" in table


def test_parse_startup_output():
    out = 'noise\n{"clean_stops": 1}\n{"frameStats": {"fps": 99.5, "p99Ms": 14.2}, "loadSeconds": 26.1, "mainMenuSeconds": 38.3}\n'
    assert measure.parse_startup(out) == {"mainMenuSeconds": 38.3, "loadSeconds": 26.1, "fps": 99.5, "p99Ms": 14.2}
    with pytest.raises(measure.MeasureError):
        measure.parse_startup("FAIL nothing")


def test_parse_scene(tmp_path: Path):
    with gzip.open(tmp_path / "raw.json.gz", "wt") as f:
        json.dump({"context": {"phase": "walk", "fps": 120.1, "p50Ms": 8.1, "p99Ms": 13.9, "frames": 7000}}, f)
    assert measure.parse_scene(tmp_path) == {"fps": 120.1, "p50Ms": 8.1, "p99Ms": 13.9, "frames": 7000}


def test_measure_is_dry_by_default(tmp_path: Path, capsys):
    cfg = tmp_path / "host.json"
    assert cli.main(["measure", "startup", "--config", str(cfg), "--arm", "off",
                     "--results", str(tmp_path / "r.jsonl")]) == 0
    out = capsys.readouterr().out
    assert "skyrim-devtools-smoke" in out and "dry run" in out
    assert not (tmp_path / "r.jsonl").exists()
    assert cli.main(["measure", "scene", "--config", str(cfg), "--arm", "on", "--scene", "market",
                     "--save", "test save", "--out", str(tmp_path / "runs")]) == 0
    assert '"test save"' in capsys.readouterr().out


def log(path: Path, total: str, npc_part: str, files: str = "f1") -> Path:
    lines = [
        f"1.0\t2.0\t3\tform state\tfirst load\t{total}\tforms 605000\t110 ms",
        f"1.0\t2.0\t3\tform state files\tfirst load\t{files}",
        "1.0\t2.0\t3\tform state type\t4\t100\taaaa",
        "1.0\t2.0\t3\tform state type\t43\t500\tbbbb" + total[-1],
        f"1.0\t2.0\t3\tform state npc part\t0\t{npc_part}\tcccc",
    ]
    path.write_text("\n".join(lines) + "\n")
    return path


def test_form_state(tmp_path: Path):
    ref = formstate.read_log(log(tmp_path / "a.log", "t1", "p1"))
    assert formstate.compare(ref, formstate.read_log(log(tmp_path / "b.log", "t1", "p1")))["verdict"] == "MATCH"
    assert formstate.compare(ref, formstate.read_log(log(tmp_path / "c.log", "t2", "p1")))["verdict"] == "EXACT"
    assert formstate.compare(ref, formstate.read_log(log(tmp_path / "d.log", "t2", "p9")))["verdict"] == "DIFFERENT"
    assert formstate.compare(ref, formstate.read_log(log(tmp_path / "e.log", "t1", "p1", "f2")))["verdict"] == "DIFFERENT"
    assert cli.main(["verify-form-state", str(tmp_path / "a.log"), str(tmp_path / "b.log")]) == 0
    assert cli.main(["verify-form-state", str(tmp_path / "a.log"), str(tmp_path / "d.log")]) == 1
