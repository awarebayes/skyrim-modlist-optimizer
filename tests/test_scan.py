import json
import time
from pathlib import Path

from conftest import snapshot
from modlist_optimizer import cli, scan
from modlist_optimizer.mo2 import Instance, Vfs


def findings(instance: Path):
    inst = Instance.open(instance)
    return scan.scan(inst, inst.profile("Main"), old_days=60)


def test_scan_detects_ideas(instance: Path):
    result = findings(instance)
    by = {f.id: f for f in result.findings}
    assert result.facts["runtime"] == "1.6.1170.0"
    assert result.facts["communityShaders"] == "1.5.1.0"
    assert result.facts["fpInertiaDebugLogging"] is True
    assert result.facts["deferModules"] == ["wheeler.dll"]
    assert result.facts["parallelModules"] == ["modex.dll"]
    assert result.facts["kidInis"] == 1
    assert by["quiet-logs-fpinertia"].applies is True
    assert by["perffixes-alpha-test"].applies is True
    assert by["startup-kid-cache"].applies is True
    assert by["startup-cno-sleep-skip"].applies is True
    assert by["startup-large-ref-index"].applies is True
    assert by["cs-update"].applies is True
    assert by["nspperf-merged-tree"].applies is False  # 5 loose files, far below where it pays off


def test_loose_stats_and_old_data(instance: Path):
    loose = findings(instance).facts["loose"]
    assert loose["looseFiles"] == 17  # textures plus SKSE DLL/INI/TOML files
    assert loose["bsaFiles"] == 2
    assert loose["pluginFiles"] == 1
    # The scan dates a file by when it was written to this disk (creation time where the OS has one), which a
    # test cannot backdate on every OS; look from the future instead.
    inst = Instance.open(instance)
    later = scan.loose_stats(Vfs(inst.profile("Main")), 60.0, now=time.time() + 300 * 86400)
    assert later["oldBytes"] >= 5000


def test_debug_flags_only_from_enabled_winners(instance: Path):
    flags = findings(instance).debug_flags
    keys = {(d["file"], d["key"]) for d in flags}
    assert ("skse/plugins/fpinertia.ini", "bdebuglogging") in keys
    assert ("skse/plugins/someplugin.ini", "bverbose") in keys
    assert not any(d["file"] == "skse/plugins/disabled.ini" for d in flags)


def test_alpha_test_off_in_engine_fixes_custom(instance: Path):
    custom = instance / "mods" / "Engine Fixes" / "SKSE" / "Plugins" / "EngineFixesCustom.toml"
    custom.write_text("[Fixes]\nbBSLightingShaderForceAlphaTest = false\n")
    by = {f.id: f for f in findings(instance).findings}
    assert by["perffixes-alpha-test"].applies is False


def test_scan_cli_writes_json_and_changes_nothing(instance: Path, tmp_path: Path):
    before = snapshot(instance)
    out = tmp_path / "scan.json"
    md = tmp_path / "scan.md"
    assert cli.main(["scan", str(instance), "--profile", "Main", "--json", str(out), "--md", str(md)]) == 0
    data = json.loads(out.read_text())
    assert data["profile"] == "Main"
    assert "| `quiet-logs-fpinertia` | yes |" in md.read_text()
    assert snapshot(instance) == before
