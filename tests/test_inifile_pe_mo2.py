from pathlib import Path

from conftest import version_blob, write
from modlist_optimizer import inifile, pe
from modlist_optimizer.mo2 import Instance, Vfs


def test_set_value_keeps_other_lines_and_spacing():
    text = "[General]\r\nfStrength = 0.5\r\nbDebugLogging = true\r\n\r\n[Camera]\r\nbEnabled = true\r\n"
    out = inifile.set_value(text, "General", "bDebugLogging", "false")
    assert out == text.replace("bDebugLogging = true", "bDebugLogging = false")


def test_set_value_appends_key_and_section():
    out = inifile.set_value("[A]\nx=1\n\n[B]\ny=2\n", "A", "z", "3")
    assert out == "[A]\nx=1\nz=3\n\n[B]\ny=2\n"
    assert inifile.set_value("", "Fixes", "k", "false") == "[Fixes]\nk=false\n"


def test_parse_first_key_wins_and_case_insensitive():
    data = inifile.parse("[Sec]\nKey=1\nkey=2\n; c=3\n")
    assert inifile.get(data, "SEC", "KEY") == "1"
    assert "c" not in data["sec"]


def test_pe_version(tmp_path: Path):
    p = write(tmp_path / "x.dll", version_blob(1, 6, 1170, 0))
    assert pe.file_version(p) == (1, 6, 1170, 0)
    assert pe.file_version(write(tmp_path / "y.dll", b"nothing")) is None


def test_instance_paths_and_modlist(instance: Path):
    inst = Instance.open(instance)
    prof = inst.profile("Main")
    assert inst.mods_dir == instance / "mods"
    assert inst.game_dir.name == "Game"
    enabled = prof.enabled_mods()
    assert enabled[0] == "NS - Game Settings"
    assert "Visuals_separator" not in enabled and "Disabled Mod" not in enabled
    assert prof.active_plugins() == ["TexturesPack.esp"]
    assert prof.local_saves and prof.local_settings


def test_vfs_priority(instance: Path):
    prof = Instance.open(instance).profile("Main")
    vfs = Vfs(prof)
    source, path = vfs.find("skse/plugins/fpinertia.ini")
    assert source == "NS - Game Settings"
    winners = vfs.winners("SKSE/Plugins")
    assert "skse/plugins/disabled.ini" not in winners
    assert winners["skse/plugins/fpinertia.ini"][0] == "NS - Game Settings"
    assert "textures/hidden.dds.mohidden" not in vfs.winners("textures", recursive=True)
