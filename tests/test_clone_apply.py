import json
from pathlib import Path

import pytest

from conftest import snapshot
from modlist_optimizer import apply, catalog, cli, clone, inifile, scan
from modlist_optimizer.mo2 import Instance


def make_clone(instance: Path, **kw) -> Path:
    return clone.clone_profile(Instance.open(instance), "Main", "Main-devtools", **kw)


def test_clone_copies_profile_without_saves(instance: Path):
    src = instance / "profiles" / "Main"
    before = snapshot(src)
    dst = make_clone(instance)
    assert snapshot(src) == before
    for name in ("modlist.txt", "plugins.txt", "loadorder.txt", "settings.ini", "Skyrim.ini"):
        assert (dst / name).read_bytes() == (src / name).read_bytes()
    assert (dst / "saves").is_dir() and not any((dst / "saves").iterdir())
    assert (dst / clone.DEVTOOLS_MARKER).exists() and clone.is_clone(dst)


def test_clone_one_save_and_refuse_overwrite(instance: Path):
    dst = make_clone(instance, saves="keep")
    assert sorted(p.name for p in (dst / "saves").iterdir()) == ["keep.ess", "keep.skse"]
    with pytest.raises(clone.CloneError):
        make_clone(instance)


def test_apply_refuses_uncloned_profile(instance: Path, plugin_dir: Path):
    inst = Instance.open(instance)
    with pytest.raises(apply.ApplyError, match="clone-profile"):
        apply.apply(inst, inst.profile("Main"), ["startup-ini-cache"], plugin_dir, {})


def facts(inst, prof):
    return scan.scan(inst, prof, walk=False).facts


def test_apply_then_revert_is_exact(instance: Path, plugin_dir: Path):
    make_clone(instance)
    inst = Instance.open(instance)
    prof = inst.profile("Main-devtools")
    before = snapshot(instance)
    ids = ["quiet-logs-fpinertia", "startup-ini-cache", "startup-defer-parallel", "startup-kid-cache",
           "perffixes-alpha-test", "perffixes-occlusion-memo", "nspperf-merged-tree"]
    done = apply.apply(inst, prof, ids, plugin_dir, facts(inst, prof))
    assert done == ids

    lines = (prof.path / "modlist.txt").read_text().splitlines()
    assert lines[0].startswith("#")
    assert set(lines[1:5]) == {"+MLO QuietLogs", "+MLO NspStartup", "+MLO PerfFixes", "+MLO NspPerf"}

    quiet = inst.mods_dir / "MLO QuietLogs" / "SKSE" / "Plugins" / "FPInertia.ini"
    assert inifile.get(inifile.read(quiet), "General", "bDebugLogging") == "false"
    assert inifile.get(inifile.read(quiet), "General", "fStrength") == "0.5"  # copied from the winning file

    ns = inifile.read(inst.mods_dir / "MLO NspStartup" / "SKSE" / "Plugins" / "NspStartup.ini")
    assert ns["levers"]["iinicache"] == "1"
    assert ns["levers"]["sdeferparallel"] == "modex.dll"
    assert ns["levers"]["bshadercache"] == "0"
    assert ns["kidcache"]["imode"] == "2"
    assert (inst.mods_dir / "MLO NspStartup" / "SKSE" / "Plugins" / "!!NspStartup.dll").exists()

    ef = inifile.read(inst.mods_dir / "MLO PerfFixes" / "SKSE" / "Plugins" / "EngineFixesCustom.toml")
    assert ef["fixes"]["bbslightingshaderforcealphatest"] == "false"
    perf = inifile.read(inst.mods_dir / "MLO PerfFixes" / "SKSE" / "Plugins" / "PerfFixes.ini")
    assert perf["fixes"]["balphatest"] == "1" and perf["fixes"]["bperframestaging"] == "0"

    nspperf = inifile.read(inst.mods_dir / "MLO NspPerf" / "SKSE" / "Plugins" / "NspPerf.ini")
    assert nspperf["nspperf"]["profile"] == "Main-devtools"

    # The played profile and every existing mod are untouched.
    after = snapshot(instance)
    for key, value in before.items():
        if key.startswith("profiles/Main-devtools/"):
            continue
        assert after[key] == value, key

    apply.revert(inst, prof, ["startup-ini-cache"])
    ns = inifile.read(inst.mods_dir / "MLO NspStartup" / "SKSE" / "Plugins" / "NspStartup.ini")
    assert ns["levers"]["iinicache"] == "0"

    apply.revert(inst, prof)
    assert snapshot(instance) == before


def test_catalog_only_and_unknown_ideas_refused(instance: Path, plugin_dir: Path):
    make_clone(instance)
    inst = Instance.open(instance)
    prof = inst.profile("Main-devtools")
    with pytest.raises(apply.ApplyError, match="catalog idea"):
        apply.apply(inst, prof, ["stale-data-refresh"], plugin_dir, facts(inst, prof))
    with pytest.raises(apply.ApplyError, match="unknown"):
        apply.apply(inst, prof, ["nope"], plugin_dir, facts(inst, prof))


def test_missing_dll_leaves_nothing_behind(instance: Path, tmp_path: Path):
    make_clone(instance)
    inst = Instance.open(instance)
    prof = inst.profile("Main-devtools")
    before = snapshot(instance)
    with pytest.raises(apply.ApplyError, match="not found"):
        apply.apply(inst, prof, ["startup-ini-cache"], tmp_path / "empty", facts(inst, prof))
    assert snapshot(instance) == before


def test_refuses_foreign_mod_folder(instance: Path, plugin_dir: Path):
    make_clone(instance)
    (instance / "mods" / "MLO NspStartup").mkdir()
    inst = Instance.open(instance)
    prof = inst.profile("Main-devtools")
    with pytest.raises(apply.ApplyError, match="not created by this tool"):
        apply.apply(inst, prof, ["startup-ini-cache"], plugin_dir, facts(inst, prof))


def test_cli_round_trip(instance: Path, plugin_dir: Path):
    assert cli.main(["clone-profile", str(instance), "--from", "Main", "--to", "Main-devtools"]) == 0
    before = snapshot(instance)
    assert cli.main(["apply", str(instance), "--profile", "Main-devtools", "--all-applicable",
                     "--plugin-dir", str(plugin_dir)]) == 0
    manifest = json.loads((instance / "profiles" / "Main-devtools" / apply.MANIFEST).read_text())
    assert "startup-cno-sleep-skip" in manifest["ideas"]
    assert "nspperf-merged-tree" not in manifest["ideas"]
    assert cli.main(["revert", str(instance), "--profile", "Main-devtools", "--all"]) == 0
    assert snapshot(instance) == before


def test_detected_placeholder_without_modules(instance: Path, plugin_dir: Path):
    make_clone(instance)
    inst = Instance.open(instance)
    prof = inst.profile("Main-devtools")
    f = facts(inst, prof) | {"deferModules": []}
    with pytest.raises(apply.ApplyError, match="none of its modules"):
        apply.apply(inst, prof, ["startup-defer-dataloaded"], plugin_dir, f)
