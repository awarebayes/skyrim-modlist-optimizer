"""Turn catalog ideas on and off in a cloned profile. Only folders this tool created are ever written: its own mods
(plugin DLL + ini, override copies of INIs) and lines it inserted into the clone's modlist.txt. A manifest in the
profile records every change, so revert removes exactly what apply added."""
from __future__ import annotations

import json
import shutil
import subprocess
import sys
from pathlib import Path

from . import catalog, inifile
from .clone import is_clone
from .mo2 import Instance, Profile, Vfs

MANIFEST = ".modlist-optimizer-manifest.json"
QUIET_MOD = "MLO QuietLogs"


class ApplyError(RuntimeError):
    pass


def mo2_running() -> bool:
    if sys.platform != "win32":
        return False
    try:
        out = subprocess.run(["tasklist", "/FI", "IMAGENAME eq ModOrganizer.exe", "/NH"], capture_output=True,
                             text=True, timeout=20).stdout
    except (OSError, subprocess.SubprocessError):
        return False
    return "modorganizer.exe" in out.lower()


def _load(profile: Profile) -> dict:
    p = profile.path / MANIFEST
    if p.exists():
        return json.loads(p.read_text())
    return {"version": 1, "mods": {}, "ideas": {}}


def _save(profile: Profile, manifest: dict) -> None:
    p = profile.path / MANIFEST
    if not manifest["mods"] and not manifest["ideas"]:
        p.unlink(missing_ok=True)
        return
    p.write_text(json.dumps(manifest, indent=2) + "\n")


def _guard(profile: Profile) -> None:
    if not is_clone(profile.path):
        raise ApplyError(f"{profile.name!r} was not made by clone-profile; this tool only changes cloned profiles. "
                         "Run: modlist-optimizer clone-profile <instance> --from <profile> --to <new>")
    if mo2_running():
        raise ApplyError("Mod Organizer is running; close it first (it rewrites modlist.txt on exit).")


def _newline(text: str) -> str:
    return "\r\n" if "\r\n" in text else "\n"


def _insert_line(profile: Profile, line: str) -> None:
    p = profile.path / "modlist.txt"
    text = p.read_bytes().decode("utf-8") if p.exists() else ""
    nl = _newline(text) if text else "\r\n"
    lines = text.splitlines()
    at = 0
    while at < len(lines) and lines[at].startswith("#"):
        at += 1
    lines.insert(at, line)
    p.write_text(nl.join(lines) + nl, encoding="utf-8", newline="")


def _remove_line(profile: Profile, line: str) -> None:
    p = profile.path / "modlist.txt"
    text = p.read_bytes().decode("utf-8")
    nl = _newline(text)
    lines = text.splitlines()
    if line in lines:
        lines.remove(line)
    p.write_text((nl.join(lines) + nl) if lines else "", encoding="utf-8", newline="")


def _vfs_without_ours(profile: Profile, manifest: dict) -> Vfs:
    vfs = Vfs(profile)
    ours = set(manifest["mods"])
    vfs.sources = [s for s in vfs.sources if s[0] not in ours]
    return vfs


def _ensure_mod(instance: Instance, profile: Profile, manifest: dict, mod_name: str) -> Path:
    folder = instance.mods_dir / mod_name
    if mod_name in manifest["mods"]:
        return folder
    if folder.exists():
        raise ApplyError(f"{folder} exists but was not created by this tool for {profile.name!r}; refusing to touch it")
    (folder / "SKSE" / "Plugins").mkdir(parents=True)
    line = f"+{mod_name}"
    _insert_line(profile, line)
    manifest["mods"][mod_name] = {"line": line}
    return folder


def _ini_text(plugin: catalog.Plugin) -> str:
    out, section = [f"; Written by modlist-optimizer. Every key is listed; revert sets keys back to these values."], None
    for k in plugin.keys:
        if k.section != section:
            out += ["", f"[{k.section}]"]
            section = k.section
        out.append(f"{k.key}={k.off}")
    return "\n".join(out) + "\n"


def _detected(idea: catalog.Idea, facts: dict) -> dict[str, str]:
    values = {}
    for name, value in idea.on.items():
        if value == "<detected>":
            key = name.split(".", 1)[1]
            present = facts["deferModules"] if key == "sDeferModules" else facts["parallelModules"]
            if not present:
                raise ApplyError(f"{idea.id}: none of its modules is in this modlist")
            value = ",".join(present)
        values[name] = value
    return values


def _set_keys(path: Path, values: dict[str, str]) -> None:
    text = path.read_bytes().decode("utf-8")
    for name, value in values.items():
        section, key = name.split(".", 1)
        text = inifile.set_value(text, section, key, value)
    path.write_text(text, encoding="utf-8", newline="")


def apply(instance: Instance, profile: Profile, ids: list[str], plugin_dir: Path | None, facts: dict,
          allow_missing_dll: bool = False) -> list[str]:
    _guard(profile)
    manifest = _load(profile)
    done = []
    try:
        _apply_all(instance, profile, ids, plugin_dir, facts, allow_missing_dll, manifest, done)
    finally:
        _save(profile, manifest)
    return done


def _apply_all(instance, profile, ids, plugin_dir, facts, allow_missing_dll, manifest, done) -> None:
    for idea_id in ids:
        idea = catalog.BY_ID.get(idea_id)
        if idea is None:
            raise ApplyError(f"unknown idea {idea_id!r}; see `modlist-optimizer ideas`")
        if idea.status != catalog.SHIPPED:
            raise ApplyError(f"{idea_id} is a catalog idea ({idea.status}); there is nothing to apply, see docs/ideas.md")
        if idea_id in manifest["ideas"]:
            continue
        record: dict = {"files": []}
        if idea.plugin:
            plugin = catalog.PLUGINS[idea.plugin]
            values = _detected(idea, facts)
            fresh = plugin.mod_name not in manifest["mods"]
            folder = _ensure_mod(instance, profile, manifest, plugin.mod_name)
            plugins_dir = folder / "SKSE" / "Plugins"
            ini = plugins_dir / plugin.ini
            if fresh:
                ini.write_text(_ini_text(plugin), encoding="utf-8", newline="")
                dll = _find_dll(plugin_dir, plugin)
                if dll is not None:
                    shutil.copy2(dll, plugins_dir / plugin.dll)
                elif not allow_missing_dll:
                    shutil.rmtree(folder)
                    _remove_line(profile, manifest["mods"].pop(plugin.mod_name)["line"])
                    raise ApplyError(f"{plugin.name}.dll not found in --plugin-dir {plugin_dir}; build it (plugins/README.md)"
                                     " or pass --no-dll to set up the mod and add the DLL later")
            if idea.plugin == "NspPerf":
                values.update({"NspPerf.Instance": str(instance.path), "NspPerf.Profile": profile.name})
            if idea.id == "perffixes-alpha-test":
                record["files"].append(_write_ef_custom(profile, manifest, plugins_dir))
            _set_keys(ini, values)
            record.update({"mod": plugin.mod_name, "keys": values})
        elif idea.override == "fpinertia":
            source = _vfs_without_ours(profile, manifest).find("SKSE/Plugins/FPInertia.ini")
            if source is None:
                raise ApplyError("FPInertia.ini not found in this modlist; nothing to quiet")
            text = inifile.read_text(source[1])
            section = next((s for s, keys in inifile.parse(text).items() if "bdebuglogging" in keys), "General")
            folder = _ensure_mod(instance, profile, manifest, QUIET_MOD)
            target = folder / "SKSE" / "Plugins" / source[1].name
            target.write_text(inifile.set_value(text, section, "bDebugLogging", "false"), encoding="utf-8", newline="")
            record.update({"mod": QUIET_MOD, "files": [target.relative_to(folder).as_posix()], "copiedFrom": source[0]})
        manifest["ideas"][idea_id] = record
        done.append(idea_id)


def _find_dll(plugin_dir: Path | None, plugin: catalog.Plugin) -> Path | None:
    if plugin_dir is None:
        return None
    for name in (plugin.dll, f"{plugin.name}.dll"):
        if (plugin_dir / name).is_file():
            return plugin_dir / name
    return None


def _write_ef_custom(profile: Profile, manifest: dict, plugins_dir: Path) -> str:
    existing = _vfs_without_ours(profile, manifest).find("SKSE/Plugins/EngineFixesCustom.toml")
    text = inifile.read_text(existing[1]) if existing else ""
    text = inifile.set_value(text, "Fixes", "bBSLightingShaderForceAlphaTest", "false")
    (plugins_dir / "EngineFixesCustom.toml").write_text(text, encoding="utf-8", newline="")
    return "SKSE/Plugins/EngineFixesCustom.toml"


def revert(instance: Instance, profile: Profile, ids: list[str] | None = None) -> list[str]:
    """ids None reverts everything this tool applied to the profile."""
    _guard(profile)
    manifest = _load(profile)
    targets = list(manifest["ideas"]) if ids is None else ids
    undone = []
    for idea_id in targets:
        record = manifest["ideas"].pop(idea_id, None)
        if record is None:
            continue
        folder = instance.mods_dir / record["mod"]
        idea = catalog.BY_ID[idea_id]
        if idea.plugin:
            plugin = catalog.PLUGINS[idea.plugin]
            off = {f"{k.section}.{k.key}": k.off for k in plugin.keys}
            ini = folder / "SKSE" / "Plugins" / plugin.ini
            if ini.exists():
                _set_keys(ini, {name: off[name] for name in record["keys"]})
        for rel in record.get("files", []):
            (folder / rel).unlink(missing_ok=True)
        undone.append(idea_id)
    still = {r["mod"] for r in manifest["ideas"].values()}
    for mod_name in list(manifest["mods"]):
        if mod_name not in still:
            shutil.rmtree(instance.mods_dir / mod_name, ignore_errors=True)
            _remove_line(profile, manifest["mods"].pop(mod_name)["line"])
    _save(profile, manifest)
    return undone


def status(profile: Profile) -> dict:
    return _load(profile)
