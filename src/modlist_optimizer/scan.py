"""Static scan of an MO2 profile: which catalog ideas apply, from files alone. Nothing is launched or written."""
from __future__ import annotations

import json
import os
import re
import sys
import time
from dataclasses import asdict, dataclass, field
from pathlib import Path

from . import catalog, inifile, pe
from .mo2 import Instance, Profile, Vfs

LOOSE_SKIP_SUFFIXES = (".bsa", ".esp", ".esm", ".esl", ".mohidden")
DEBUG_KEY = re.compile(r"(debug|verbose|loglevel|log_level|trace|enablelog|logging)", re.I)
DEBUG_VALUE = {"1", "true", "yes", "on", "debug", "trace", "verbose", "0x1"}
WER_KEY = r"SOFTWARE\Microsoft\Windows\Windows Error Reporting\LocalDumps\SkyrimSE.exe"


@dataclass
class Finding:
    id: str
    title: str
    status: str
    applies: bool | None  # None: cannot tell from files
    evidence: str
    needs_yes: bool = False


@dataclass
class ScanResult:
    instance: str
    profile: str
    facts: dict = field(default_factory=dict)
    findings: list[Finding] = field(default_factory=list)
    debug_flags: list[dict] = field(default_factory=list)

    def to_json(self) -> str:
        return json.dumps(asdict(self), indent=2, sort_keys=False)


def _age_days(st: os.stat_result, now: float) -> float:
    # Creation time is when the bytes were written to this disk (a copy resets it); mtime may come from the archive.
    born = getattr(st, "st_birthtime", None)
    if born is None and os.name == "nt":
        born = st.st_ctime
    return (now - (born if born else st.st_mtime)) / 86400.0


def loose_stats(vfs: Vfs, old_days: float, now: float | None = None) -> dict:
    now = time.time() if now is None else now
    files = loose = bsa = plugins = 0
    loose_bytes = bsa_bytes = old_bytes = 0
    for source, root in vfs.sources:
        if source == "<game Data>":
            for p in root.iterdir() if root.is_dir() else []:
                if p.suffix.lower() == ".bsa":
                    bsa += 1
                    bsa_bytes += p.stat().st_size
            continue
        for dirpath, dirnames, filenames in os.walk(root):
            dirnames[:] = [d for d in dirnames if d != ".git"]
            at_root = os.path.normpath(dirpath) == os.path.normpath(root)
            for name in filenames:
                low = name.lower()
                if at_root and low == "meta.ini":
                    continue
                files += 1
                try:
                    st = os.stat(os.path.join(dirpath, name))
                except OSError:
                    continue
                if low.endswith(".bsa"):
                    bsa += 1
                    bsa_bytes += st.st_size
                elif low.endswith((".esp", ".esm", ".esl")):
                    plugins += 1
                elif not low.endswith(".mohidden"):
                    loose += 1
                    loose_bytes += st.st_size
                if _age_days(st, now) >= old_days:
                    old_bytes += st.st_size
    return {
        "files": files, "looseFiles": loose, "looseBytes": loose_bytes, "bsaFiles": bsa, "bsaBytes": bsa_bytes,
        "pluginFiles": plugins, "oldBytes": old_bytes, "oldDays": old_days,
    }


def debug_flags(vfs: Vfs) -> list[dict]:
    """Debug or verbose switches that are on in the winning SKSE plugin INI/TOML files. Reported for review only:
    a key named 'debug' can also switch a feature, so nothing is changed automatically except FP Inertia's."""
    out = []
    for rel, (source, path) in sorted(vfs.winners("SKSE/Plugins").items()):
        if not rel.endswith((".ini", ".toml")):
            continue
        try:
            data = inifile.read(path)
        except OSError:
            continue
        for section, keys in data.items():
            for key, value in keys.items():
                v = value.strip().strip('"').lower()
                if DEBUG_KEY.search(key) and v in DEBUG_VALUE:
                    out.append({"file": rel, "mod": source, "section": section, "key": key, "value": value})
    return out


def wer_dumps_configured() -> bool | None:
    if sys.platform != "win32":
        return None
    try:
        import winreg  # type: ignore[import-not-found]

        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, WER_KEY):
            return True
    except OSError:
        return False


def _has(dlls: dict[str, tuple[str, Path]], name: str) -> tuple[str, Path] | None:
    return dlls.get(f"skse/plugins/{name.lower()}")


def scan(instance: Instance, profile: Profile, old_days: float = 60.0, walk: bool = True) -> ScanResult:
    vfs = Vfs(profile)
    result = ScanResult(str(instance.path), profile.name)
    plugin_files = vfs.winners("SKSE/Plugins")
    dlls = {k: v for k, v in plugin_files.items() if k.endswith(".dll")}
    root_files = vfs.winners("")

    exe = instance.game_dir / "SkyrimSE.exe" if instance.game_dir else None
    runtime = pe.file_version(exe) if exe and exe.exists() else None
    cs = _has(dlls, "CommunityShaders.dll")
    cs_version = pe.file_version(cs[1]) if cs else None
    ef = _has(dlls, "EngineFixes.dll")
    ef_toml = vfs.find("SKSE/Plugins/EngineFixes.toml")
    ef_alpha = None
    if ef_toml:
        ef_alpha = inifile.get(inifile.read(ef_toml[1]), "Fixes", "bBSLightingShaderForceAlphaTest")
    ef_custom = vfs.find("SKSE/Plugins/EngineFixesCustom.toml")
    if ef_custom:
        custom = inifile.get(inifile.read(ef_custom[1]), "Fixes", "bBSLightingShaderForceAlphaTest")
        ef_alpha = custom if custom is not None else ef_alpha
    kid = _has(dlls, catalog.KID_DLL)
    kid_inis = sorted(k for k in root_files if k.endswith("_kid.ini"))
    cno = _has(dlls, catalog.CNO_DLL)
    defer = [m for m in catalog.DEFER_MODULES if _has(dlls, m)]
    parallel = [m for m in catalog.PARALLEL_MODULES if _has(dlls, m)]
    fpi_ini = vfs.find("SKSE/Plugins/FPInertia.ini")
    fpi_debug = inifile.is_true(_first_key(inifile.read(fpi_ini[1]), "bDebugLogging")) if fpi_ini else False
    pinned = runtime is not None and runtime[:3] == catalog.PINNED_RUNTIME
    ae = runtime is not None and runtime[:2] >= (1, 6)

    facts = {
        "runtime": pe.version_text(runtime),
        "enabledMods": len(profile.enabled_mods()),
        "activePlugins": len(profile.active_plugins()),
        "skseDlls": len(dlls),
        "localSaves": profile.local_saves,
        "localSettings": profile.local_settings,
        "communityShaders": pe.version_text(cs_version) if cs else None,
        "engineFixes": bool(ef),
        "engineFixesAlphaTest": ef_alpha,
        "kid": bool(kid),
        "kidInis": len(kid_inis),
        "compassNavigationOverhaul": bool(cno),
        "deferModules": defer,
        "parallelModules": parallel,
        "fpInertiaDebugLogging": fpi_debug if fpi_ini else None,
        "crashLogger": bool(_has(dlls, "CrashLogger.dll")),
        "werLocalDumps": wer_dumps_configured(),
    }
    if walk:
        facts["loose"] = loose_stats(vfs, old_days)
    result.facts = facts
    result.debug_flags = debug_flags(vfs)

    def add(idea_id: str, applies: bool | None, evidence: str) -> None:
        idea = catalog.BY_ID[idea_id]
        result.findings.append(Finding(idea.id, idea.title, idea.status, applies, evidence, idea.needs_yes))

    loose = facts.get("loose") or {}
    n_loose = loose.get("looseFiles")
    rt = facts["runtime"] or "unknown runtime"
    add("nspperf-merged-tree", True if n_loose is None or n_loose >= 20000 else False,
        f"{n_loose if n_loose is not None else '?'} loose files through USVFS; the gain grows with loose-file count")
    alpha_on = ef_alpha is None or inifile.is_true(ef_alpha)
    add("perffixes-alpha-test", bool(ef) and alpha_on and ae,
        f"Engine Fixes {'present' if ef else 'absent'}, its alpha-test fix "
        f"{'on' if alpha_on else 'off'}; runtime {rt}")
    add("perffixes-occlusion-memo", ae, f"runtime {rt} (AE Address Library IDs)")
    add("perffixes-cs-bsx-key", bool(cs) and ae, f"Community Shaders {facts['communityShaders'] or 'absent'}")
    add("perffixes-cs-staging-dedup", bool(cs) and ae,
        f"Community Shaders {facts['communityShaders'] or 'absent'}; versions with the upstream readback fix gain less")
    add("perffixes-cb-bind-filter", ae, f"runtime {rt}")
    add("quiet-logs-fpinertia", bool(fpi_ini) and fpi_debug,
        f"FPInertia.ini {'from ' + fpi_ini[0] if fpi_ini else 'absent'}, bDebugLogging "
        f"{'on' if fpi_debug else 'off'}")
    add("startup-hook-batching", True, "always (part of NspStartup)")
    add("startup-cno-sleep-skip", bool(cno),
        f"CompassNavigationOverhaul.dll {'present (the skip only applies to the matching build)' if cno else 'absent'}")
    add("startup-shader-cache", bool(cs), f"Community Shaders {facts['communityShaders'] or 'absent'}")
    add("startup-kid-cache", bool(kid), f"KID {'present' if kid else 'absent'}, {len(kid_inis)} *_KID.ini files")
    add("startup-defer-dataloaded", bool(defer), f"present: {', '.join(defer) or 'none'}")
    add("startup-defer-parallel", bool(parallel), f"present: {', '.join(parallel) or 'none'}")
    add("startup-large-ref-index", pinned, f"runtime {rt}; layout verified on 1.6.1170 only")
    add("startup-file-array-index", pinned, f"runtime {rt}; verified on 1.6.1170 only")
    add("startup-cwd-cache", True, "always under MO2")
    add("startup-ini-cache", True, "always under MO2")
    add("startup-file-position-cache", True, "always")
    add("startup-dynamic-cast-cache", True, "always")
    if loose:
        gb = loose["oldBytes"] / 1e9
        add("stale-data-refresh", gb >= 20 or None,
            f"{gb:.1f} GB of loose/BSA data written over {old_days:.0f} days ago; only matters if a read test shows "
            "old files reading far slower than new ones")
    else:
        add("stale-data-refresh", None, "file walk skipped")
    cs_old = cs_version is not None and cs_version[:2] < (2, 0)
    add("cs-update", bool(cs) and (cs_old or None),
        f"Community Shaders {facts['communityShaders'] or 'absent'}")
    add("water-reflection-rate", True, "always (a visible change; needs your yes)")
    add("shadow-cascades-workers", None, "only in CPU-bound scenes; measure first")
    add("decal-preload", None, "combat spikes from synchronous decal texture reads; measure first")
    wer = facts["werLocalDumps"]
    add("wer-dumps", None if wer is None else not wer,
        "LocalDumps for SkyrimSE.exe " + ("unknown (not on Windows)" if wer is None else "set" if wer else "not set"))
    return result


def _first_key(data: dict[str, dict[str, str]], key: str) -> str | None:
    for keys in data.values():
        if key.lower() in keys:
            return keys[key.lower()]
    return None


def render_markdown(result: ScanResult) -> str:
    f = result.facts
    lines = [f"# Scan: {result.profile}", "", "Static scan; nothing was launched or changed.", "", "## Facts", ""]
    for key, value in f.items():
        if key == "loose" and isinstance(value, dict):
            lines.append(f"- loose files: {value['looseFiles']} ({value['looseBytes'] / 1e9:.1f} GB), "
                         f"BSA: {value['bsaFiles']} ({value['bsaBytes'] / 1e9:.1f} GB), plugin files: "
                         f"{value['pluginFiles']}, older than {value['oldDays']:.0f} days: "
                         f"{value['oldBytes'] / 1e9:.1f} GB")
        else:
            lines.append(f"- {key}: {value}")
    for status, heading in ((catalog.SHIPPED, "Shipped levers"), (catalog.TODO, "Not done yet (ideas)")):
        lines += ["", f"## {heading}", "", "| idea | applies | evidence |", "|---|---|---|"]
        for x in result.findings:
            if x.status != status:
                continue
            mark = {True: "yes", False: "no", None: "maybe"}[x.applies] + (" (needs your yes)" if x.needs_yes else "")
            lines.append(f"| `{x.id}` | {mark} | {x.evidence} |")
    lines += ["", "## Debug or verbose switches on (review by hand)", ""]
    if result.debug_flags:
        lines += ["| file | mod | key | value |", "|---|---|---|---|"]
        lines += [f"| {d['file']} | {d['mod']} | [{d['section']}] {d['key']} | {d['value']} |" for d in result.debug_flags]
    else:
        lines.append("none found")
    lines += ["", "Details for every idea: docs/ideas.md. Rejected ideas are listed there too, so they are not retried."]
    return "\n".join(lines) + "\n"
