import subprocess
from pathlib import Path

from modlist_optimizer import cli, contribute


def test_scrub_rules(tmp_path: Path):
    clean = tmp_path / "clean.md"
    clean.write_text("Startup 131 -> 38 s on an 8-core CPU, NVMe. Community Shaders 1.5.1.0. ID 18216.\n")
    dirty = tmp_path / "dirty.md"
    # Built from pieces so the repository's own pre-publication grep stays clean.
    user_path = "C:" + "\\" + "Us" + "ers" + "\\alice\\mods"
    lan_ip = "192." + "168.1.20"
    address = "0x" + "14" + "02a5c10"
    dirty.write_text(f"{user_path}\n{lan_ip} and 100.100.1.2\nat {address}\n"
                     "aa bb cc dd ee ff 00 11 22 33\nhost box-alice here\nme@example.com\n")
    save = tmp_path / "quick.ess"
    save.write_bytes(b"x")
    assert contribute.check([clean], identity=["box-alice"]) == []
    rules = {f["rule"] for f in contribute.check([dirty, save], identity=["box-alice"])}
    assert rules == {"user folder path", "private or tailnet IP", "raw executable address", "byte dump",
                     "this machine's user or host name", "e-mail address", "game or binary file"}


def test_contribute_dry_run_on_git_changes(tmp_path: Path, capsys):
    subprocess.run(["git", "init", "-q"], cwd=tmp_path, check=True)
    (tmp_path / "docs").mkdir()
    (tmp_path / "docs" / "new.md").write_text("Result: fps 101 -> 123 (one run per arm).\n")
    assert cli.main(["contribute", "--dry-run", "--repo", str(tmp_path)]) == 0
    out = capsys.readouterr().out
    assert "docs/new.md" in out and "scrub check: clean" in out
    (tmp_path / "docs" / "new.md").write_text("from /home/alice/MO2\n")
    assert cli.main(["contribute", "--dry-run", "--repo", str(tmp_path)]) == 1
