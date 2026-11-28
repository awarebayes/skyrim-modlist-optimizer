"""Copy an MO2 profile so experiments never touch the profile you play."""
from __future__ import annotations

import json
import shutil
from pathlib import Path

from .mo2 import Instance

CLONE_MARKER = ".modlist-optimizer-clone.json"
# skyrim-devtools accepts a profile's local saves only for a recognisable test profile; this empty file marks one.
DEVTOOLS_MARKER = "skyrim-devtools-profile"


class CloneError(RuntimeError):
    pass


def clone_profile(instance: Instance, source: str, target: str, saves: str = "none", devtools_marker: bool = True) -> Path:
    """saves: "none" (default), "all", or a save name (copies <name>.ess and its .skse co-save).

    Local saves are left out by default: they can be gigabytes, and a clone used for measuring needs one known save,
    not the play history. A profile without local saves uses the shared My Games saves folder either way."""
    src = instance.profile(source).path
    if not target or any(c in target for c in '\\/:*?"<>|'):
        raise CloneError(f"invalid profile name {target!r}")
    dst = instance.profiles_dir / target
    if dst.exists():
        raise CloneError(f"{dst} already exists; refusing to overwrite. Pick another name or delete it yourself.")
    dst.mkdir(parents=True)
    copied = []
    for item in sorted(src.iterdir()):
        if item.name.lower() == "saves":
            continue
        if item.is_dir():
            shutil.copytree(item, dst / item.name)
        else:
            shutil.copy2(item, dst / item.name)
        copied.append(item.name)
    src_saves = src / "saves"
    if saves != "none" and src_saves.is_dir():
        (dst / "saves").mkdir()
        if saves == "all":
            shutil.copytree(src_saves, dst / "saves", dirs_exist_ok=True)
        else:
            found = [p for p in src_saves.iterdir() if p.stem.lower() == saves.lower()]
            if not found:
                raise CloneError(f"save {saves!r} not found in {src_saves}")
            for p in found:
                shutil.copy2(p, dst / "saves" / p.name)
    elif (src_saves).is_dir():
        (dst / "saves").mkdir()
    if devtools_marker:
        (dst / DEVTOOLS_MARKER).touch()
    (dst / CLONE_MARKER).write_text(json.dumps({"source": source, "copied": copied, "saves": saves}, indent=2) + "\n")
    return dst


def is_clone(profile_path: Path) -> bool:
    return (profile_path / CLONE_MARKER).exists()
