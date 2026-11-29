import json
from pathlib import Path

from conftest import snapshot
from modlist_optimizer import apply, cli, report, scan
from test_clone_apply import facts, make_clone
from modlist_optimizer.mo2 import Instance


def test_report_lists_changes_reasons_and_diffs(instance: Path, plugin_dir: Path, tmp_path: Path):
    make_clone(instance)
    inst = Instance.open(instance)
    prof = inst.profile("Main-devtools")
    apply.apply(inst, prof, ["quiet-logs-fpinertia", "startup-ini-cache", "perffixes-alpha-test"], plugin_dir,
                facts(inst, prof))
    results = tmp_path / "results.jsonl"
    results.write_text("\n".join(json.dumps(r) for r in (
        {"kind": "startup", "scene": "startup", "arm": "off", "mainMenuSeconds": 100.0},
        {"kind": "startup", "scene": "startup", "arm": "on", "mainMenuSeconds": 60.0},
    )) + "\n")
    scan_json = tmp_path / "scan.json"
    scan_json.write_text(scan.scan(inst, prof, walk=False).to_json())
    before = snapshot(instance)
    out = tmp_path / "r.html"
    assert cli.main(["report", str(instance), "--profile", "Main-devtools", "--results", str(results),
                     "--scan", str(scan_json), "--out", str(out), "--no-open"]) == 0
    assert snapshot(instance) == before  # the report only reads
    page = out.read_text()
    assert "startup-ini-cache" in page and "perffixes-alpha-test" in page
    assert "What and why" in page  # explanation pulled from docs/ideas.md
    assert '<span class="add">+iIniCache=1</span>' in page
    assert '<span class="del">-iIniCache=0</span>' in page
    assert '<span class="add">+bDebugLogging = false</span>' in page or "bDebugLogging=false" in page
    assert "+MLO NspStartup" in page  # modlist.txt diff against the played profile
    assert "-40.0%" in page and "class='num good'" in page
    assert "needs your yes" in page


def test_idea_texts_cover_every_shipped_idea():
    texts = report.idea_texts()
    for idea_id in ("nspperf-merged-tree", "startup-cno-sleep-skip", "quiet-logs-fpinertia"):
        assert texts[idea_id]["What"] and texts[idea_id]["Off"]


def test_inline_escapes_html():
    assert report._inline("a <b> `x<y>`") == "a &lt;b&gt; <code>x&lt;y&gt;</code>"


def test_markdown_share_strips_paths(instance: Path, plugin_dir: Path, tmp_path: Path):
    make_clone(instance)
    inst = Instance.open(instance)
    prof = inst.profile("Main-devtools")
    apply.apply(inst, prof, ["nspperf-merged-tree", "quiet-logs-fpinertia"], plugin_dir, facts(inst, prof))
    out = tmp_path / "r.md"
    assert cli.main(["report", str(instance), "--profile", "Main-devtools", "--out", str(out), "--share"]) == 0
    md = out.read_text()
    assert str(instance) not in md and "<MO2 instance>" in md  # NspPerf.ini holds the instance path
    assert "```diff" in md and "+Enabled=1" in md and "### NspPerf" in md


def test_redact_user_folders(instance: Path):
    inst = Instance.open(instance)
    text = r"C:\Users\someone\.local\x and /Users/someone/x"
    assert report.redact(text, inst) == r"C:\Users\<user>\.local\x and /Users/<user>/x"
