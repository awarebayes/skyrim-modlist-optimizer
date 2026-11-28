"""Read-only model of a Mod Organizer 2 instance: folders, profiles, the enabled mod order and the virtual Data
tree that USVFS would present to the game."""
from __future__ import annotations

import os
import re
from dataclasses import dataclass, field
from pathlib import Path

from . import inifile

SEPARATOR_SUFFIX = "_separator"


def _ini_path(raw: str, base: Path) -> Path:
    value = raw.strip()
    if m := re.fullmatch(r"@ByteArray\((.*)\)", value):
        value = m.group(1)
    value = value.replace("\\\\", "\\")
    value = value.replace("%BASE_DIR%", str(base))
    if os.name != "nt":
        value = value.replace("\\", "/")
    path = Path(value)
    return path if path.is_absolute() else base / path


@dataclass
class ModEntry:
    name: str
    state: str  # "+" enabled, "-" disabled, "*" unmanaged (DLC / creation club)

    @property
    def enabled(self) -> bool:
        return self.state in "+*"

    @property
    def is_separator(self) -> bool:
        return self.name.endswith(SEPARATOR_SUFFIX)


@dataclass
class Profile:
    instance: "Instance"
    name: str
    path: Path

    def modlist_lines(self) -> list[str]:
        p = self.path / "modlist.txt"
        return inifile.read_text(p).splitlines() if p.exists() else []

    def mods(self) -> list[ModEntry]:
        """modlist.txt order: the first line has the highest priority."""
        out = []
        for line in self.modlist_lines():
            line = line.rstrip("\r\n")
            if not line or line.startswith("#") or line[0] not in "+-*":
                continue
            out.append(ModEntry(line[1:], line[0]))
        return out

    def enabled_mods(self) -> list[str]:
        """Enabled managed mods, highest priority first, separators left out."""
        return [m.name for m in self.mods() if m.state == "+" and not m.is_separator]

    def active_plugins(self) -> list[str]:
        p = self.path / "plugins.txt"
        if not p.exists():
            return []
        return [l[1:].strip() for l in inifile.read_text(p).splitlines() if l.startswith("*")]

    def settings(self) -> dict[str, dict[str, str]]:
        p = self.path / "settings.ini"
        return inifile.read(p) if p.exists() else {}

    @property
    def local_saves(self) -> bool:
        return inifile.is_true(inifile.get(self.settings(), "General", "LocalSaves"))

    @property
    def local_settings(self) -> bool:
        return inifile.is_true(inifile.get(self.settings(), "General", "LocalSettings"))

    def game_ini(self, name: str) -> dict[str, dict[str, str]]:
        """A game INI (Skyrim.ini, SkyrimPrefs.ini, SkyrimCustom.ini) from the profile, when it keeps local copies."""
        for p in self.path.iterdir():
            if p.name.lower() == name.lower() and p.is_file():
                return inifile.read(p)
        return {}


@dataclass
class Instance:
    path: Path
    ini: dict[str, dict[str, str]] = field(default_factory=dict)

    @classmethod
    def open(cls, path: Path | str) -> "Instance":
        path = Path(path)
        ini_path = path / "ModOrganizer.ini"
        if not ini_path.exists():
            raise FileNotFoundError(f"{ini_path} not found: pass the MO2 instance folder (it holds ModOrganizer.ini)")
        return cls(path, inifile.read(ini_path))

    def _setting(self, key: str, default: str) -> Path:
        base_raw = inifile.get(self.ini, "Settings", "base_directory")
        base = _ini_path(base_raw, self.path) if base_raw else self.path
        raw = inifile.get(self.ini, "Settings", key)
        return _ini_path(raw, base) if raw else base / default

    @property
    def mods_dir(self) -> Path:
        return self._setting("mod_directory", "mods")

    @property
    def profiles_dir(self) -> Path:
        return self._setting("profiles_directory", "profiles")

    @property
    def overwrite_dir(self) -> Path:
        return self._setting("overwrite_directory", "overwrite")

    @property
    def game_dir(self) -> Path | None:
        raw = inifile.get(self.ini, "General", "gamePath")
        return _ini_path(raw, self.path) if raw else None

    @property
    def game_data_dir(self) -> Path | None:
        game = self.game_dir
        return None if game is None else game / "Data"

    def profile_names(self) -> list[str]:
        if not self.profiles_dir.is_dir():
            return []
        return sorted(p.name for p in self.profiles_dir.iterdir() if p.is_dir())

    def profile(self, name: str) -> Profile:
        path = self.profiles_dir / name
        if not path.is_dir():
            raise FileNotFoundError(f"profile {name!r} not found in {self.profiles_dir}; profiles: {self.profile_names()}")
        return Profile(self, name, path)


class Vfs:
    """The merged Data view of a profile: game Data lowest, then enabled mods from the lowest priority up, then
    overwrite. Names compare case-insensitively, as on NTFS."""

    def __init__(self, profile: Profile, include_game: bool = True):
        self.profile = profile
        inst = profile.instance
        sources: list[tuple[str, Path]] = []
        if include_game and inst.game_data_dir and inst.game_data_dir.is_dir():
            sources.append(("<game Data>", inst.game_data_dir))
        for name in reversed(profile.enabled_mods()):
            sources.append((name, inst.mods_dir / name))
        if inst.overwrite_dir.is_dir():
            sources.append(("<overwrite>", inst.overwrite_dir))
        self.sources = sources

    def winners(self, subdir: str = "", recursive: bool = False) -> dict[str, tuple[str, Path]]:
        """Relative lower-case path -> (source name, real path) for files under subdir."""
        out: dict[str, tuple[str, Path]] = {}
        parts = [p for p in re.split(r"[\\/]", subdir) if p]
        for source, root in self.sources:
            folder = _find_ci(root, parts)
            if folder is None:
                continue
            for real, rel in _walk(folder, recursive):
                if real.name.endswith(".mohidden"):
                    continue
                key = "/".join(parts + [rel]).lower()
                if not parts and key == "meta.ini" and source not in ("<game Data>", "<overwrite>"):
                    continue
                out[key] = (source, real)
        return out

    def find(self, relpath: str) -> tuple[str, Path] | None:
        parts = [p for p in re.split(r"[\\/]", relpath) if p]
        hit = None
        for source, root in self.sources:
            path = _find_ci(root, parts)
            if path is not None and path.is_file():
                hit = (source, path)
        return hit


def _find_ci(root: Path, parts: list[str]) -> Path | None:
    current = root
    for part in parts:
        if not current.is_dir():
            return None
        direct = current / part
        if direct.exists():
            current = direct
            continue
        match = next((c for c in current.iterdir() if c.name.lower() == part.lower()), None)
        if match is None:
            return None
        current = match
    return current


def _walk(folder: Path, recursive: bool):
    if not folder.is_dir():
        return
    if not recursive:
        for p in folder.iterdir():
            if p.is_file():
                yield p, p.name
        return
    for dirpath, dirnames, filenames in os.walk(folder):
        dirnames[:] = [d for d in dirnames if d != ".git"]
        rel_dir = os.path.relpath(dirpath, folder)
        for f in filenames:
            rel = f if rel_dir == "." else f"{rel_dir}/{f}".replace(os.sep, "/")
            yield Path(dirpath) / f, rel
