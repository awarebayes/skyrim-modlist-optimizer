"""Machine-readable side of docs/ideas.md: every idea, its status, and for the shipped ones the plugin and ini keys
that turn it on. The markdown file holds the explanation and measurements; tests keep the two in step."""
from __future__ import annotations

from dataclasses import dataclass, field

SHIPPED = "shipped"
TODO = "not-done"
REJECTED = "rejected"


@dataclass(frozen=True)
class Key:
    section: str
    key: str
    off: str
    comment: str = ""


@dataclass(frozen=True)
class Plugin:
    name: str
    mod_name: str  # mod folder the optimizer creates in the clone
    dll: str  # file name under SKSE/Plugins in that mod
    ini: str
    keys: tuple[Key, ...]


# Every key of each plugin ini with its "off" value. The optimizer writes every key explicitly, because the
# plugins' built-in fallbacks are not all off.
PLUGINS: dict[str, Plugin] = {
    "NspStartup": Plugin(
        "NspStartup", "MLO NspStartup", "!!NspStartup.dll", "NspStartup.ini",
        (
            Key("Levers", "bBatchHooks", "0"),
            Key("Levers", "bSkipLoadSleep", "0"),
            Key("Levers", "sSleepModules", ""),
            Key("Levers", "sCodeSkips", ""),
            Key("Levers", "bShaderCache", "0"),
            Key("Levers", "sShaderCacheDir", r"%LOCALAPPDATA%\NspStartup\shaders"),
            Key("Levers", "bDeferDataLoaded", "0"),
            Key("Levers", "sDeferModules", ""),
            Key("Levers", "sDeferFrom", ""),
            Key("Levers", "sDeferMain", ""),
            Key("Levers", "sDeferKeep", "SkyrimDevTools.dll"),
            Key("Levers", "sDeferParallel", ""),
            Key("Levers", "iBsaBuffered", "0"),
            Key("Levers", "iLargeRefIndex", "0"),
            Key("Levers", "iIniCache", "0"),
            Key("Levers", "bCwdCache", "0"),
            Key("Levers", "iAttrCache", "0"),
            Key("Levers", "iFileArrayIndex", "0"),
            Key("Levers", "iFilePositionCache", "0"),
            Key("Levers", "iDynamicCastCache", "0"),
            Key("Marks", "bMessageTiming", "1"),
            Key("Marks", "bFileMarks", "1"),
            Key("Marks", "bEngineMarks", "1"),
            Key("Marks", "bLoadSampler", "0"),
            Key("Marks", "bFormStateHash", "0"),
            Key("KidCache", "iMode", "0"),
        ),
    ),
    "PerfFixes": Plugin(
        "PerfFixes", "MLO PerfFixes", "PerfFixes.dll", "PerfFixes.ini",
        (
            Key("Fixes", "bAlphaTest", "0"),
            Key("Fixes", "bPerFrameStaging", "0"),
            Key("Fixes", "bPerFrameDedup", "0"),
            Key("Fixes", "bConstantBufferDedup", "0"),
            Key("Fixes", "bOcclusionPlaneMemo", "0"),
            Key("Fixes", "bCachedBsxKey", "0"),
            Key("Fixes", "iUnseenWaterReflections", "0"),
            Key("Fixes", "iRedundantStateFilter", "0"),
            Key("Debug", "iProbeMaps", "600"),
            Key("Debug", "iVerifyOcclusionEvery", "0"),
            Key("Debug", "iVerifyDedupEvery", "0"),
            Key("Debug", "iVerifyBufferDedupEvery", "0"),
            Key("Debug", "iGpuTimingFrames", "0"),
            Key("Debug", "iVerifyStateEvery", "0"),
        ),
    ),
    "NspPerf": Plugin(
        "NspPerf", "MLO NspPerf", "NspPerf.dll", "NspPerf.ini",
        (
            Key("NspPerf", "Enabled", "0"),
            Key("NspPerf", "Instance", ""),
            Key("NspPerf", "Profile", ""),
            Key("NspPerf", "Threads", "8"),
            Key("NspPerf", "ServeRootListing", "0"),
            Key("NspPerf", "Verify", "0"),
            Key("NspPerf", "ServeOpens", "0"),
            Key("NspPerf", "PumpYield", "0"),
            Key("NspPerf", "SleepFix", "0"),
            Key("NspPerf", "SleepCap", "0"),
            Key("NspPerf", "AllocWatchMB", "0"),
        ),
    ),
}

# Modules whose DataLoaded handlers were measured safe to move (sDeferModules) or run concurrently (sDeferParallel)
# on one modlist. Only those present in the scanned modlist are written.
DEFER_MODULES = ("wheeler.dll", "po3_PhotoMode.dll")
PARALLEL_MODULES = (
    "modex.dll", "DescriptionFramework.dll", "cbp.dll", "SoundRecordDistributor.dll",
    "MusicTypeDistributor.dll", "po3_AnimObjectSwapper.dll",
)
# A code skip for one Compass Navigation Overhaul build whose SKSEPlugin_Load starts with a fixed sleep. The skip
# applies only when these exact bytes sit at the offset, so another CNO build is left untouched.
CNO_DLL = "CompassNavigationOverhaul.dll"
CNO_CODE_SKIP = "CompassNavigationOverhaul.dll@68e00:4883EC28488BD1488D4C2438"
KID_DLL = "po3_KeywordItemDistributor.dll"
PINNED_RUNTIME = (1, 6, 1170)


@dataclass(frozen=True)
class Idea:
    id: str
    title: str
    status: str
    area: str  # startup, load, frame, crash, disk
    plugin: str | None = None
    on: dict[str, str] = field(default_factory=dict)  # "Section.key" -> value when applied
    needs_yes: bool = False  # changes visuals, original files or system settings: ask the user first
    override: str | None = None  # name of a non-plugin override the optimizer can write


def _i(*args, **kw) -> Idea:
    return Idea(*args, **kw)


IDEAS: tuple[Idea, ...] = (
    # ---- shipped: NspPerf ---------------------------------------------------------------------------------
    _i("nspperf-merged-tree", "NspPerf: answer loose-file listings and stats from an in-process merged tree",
       SHIPPED, "startup", "NspPerf", {"NspPerf.Enabled": "1"}),
    # ---- shipped: PerfFixes ------------------------------------------------------------------------------
    _i("perffixes-alpha-test", "PerfFixes M1: lock-free replacement for Engine Fixes' alpha-test wrapper",
       SHIPPED, "frame", "PerfFixes", {"Fixes.bAlphaTest": "1"}),
    _i("perffixes-occlusion-memo", "PerfFixes M4: 2-way memo of occlusion-plane frustum builds",
       SHIPPED, "frame", "PerfFixes", {"Fixes.bOcclusionPlaneMemo": "1"}),
    _i("perffixes-cs-bsx-key", "PerfFixes M5: cached Community Shaders per-object \"BSX\" string key",
       SHIPPED, "frame", "PerfFixes", {"Fixes.bCachedBsxKey": "1"}),
    _i("perffixes-cs-staging-dedup", "PerfFixes M6: per-frame constant buffer staging plus upload dedup",
       SHIPPED, "frame", "PerfFixes", {"Fixes.bPerFrameStaging": "1", "Fixes.bPerFrameDedup": "1"}),
    _i("perffixes-cb-bind-filter", "PerfFixes M10: drop repeated VS/PS constant-buffer binds",
       SHIPPED, "frame", "PerfFixes", {"Fixes.iRedundantStateFilter": "3"}),
    # ---- shipped: override mods --------------------------------------------------------------------------
    _i("quiet-logs-fpinertia", "Quiet logs: turn off FP Inertia's main-thread debug log",
       SHIPPED, "frame", override="fpinertia"),
    # ---- shipped: NspStartup -----------------------------------------------------------------------------
    _i("startup-hook-batching", "NspStartup: enable all MinHook detours in one batch",
       SHIPPED, "startup", "NspStartup", {"Levers.bBatchHooks": "1"}),
    _i("startup-cno-sleep-skip", "NspStartup: skip Compass Navigation Overhaul's fixed sleep at plugin load",
       SHIPPED, "startup", "NspStartup",
       {"Levers.bSkipLoadSleep": "1", "Levers.sSleepModules": CNO_DLL, "Levers.sCodeSkips": CNO_CODE_SKIP}),
    _i("startup-shader-cache", "NspStartup: persistent D3DCompile cache (Community Shaders compiles)",
       SHIPPED, "startup", "NspStartup", {"Levers.bShaderCache": "1"}),
    _i("startup-kid-cache", "NspStartup: KID replay cache",
       SHIPPED, "startup", "NspStartup", {"KidCache.iMode": "2"}),
    _i("startup-defer-dataloaded", "NspStartup: UI-only DataLoaded handlers after the main menu",
       SHIPPED, "startup", "NspStartup", {"Levers.bDeferDataLoaded": "1", "Levers.sDeferModules": "<detected>"}),
    _i("startup-defer-parallel", "NspStartup: independent DataLoaded handlers on their own threads (sDeferParallel)",
       SHIPPED, "startup", "NspStartup", {"Levers.sDeferParallel": "<detected>"}),
    _i("startup-large-ref-index", "NspStartup: index for the engine's large-reference removal",
       SHIPPED, "startup", "NspStartup", {"Levers.iLargeRefIndex": "1"}),
    _i("startup-cwd-cache", "NspStartup: working-directory cache",
       SHIPPED, "startup", "NspStartup", {"Levers.bCwdCache": "1"}),
    _i("startup-ini-cache", "NspStartup: profile-string (INI) cache until the main menu",
       SHIPPED, "startup", "NspStartup", {"Levers.iIniCache": "1"}),
    _i("startup-file-array-index", "NspStartup: index for the engine's interned plugin-list lookup",
       SHIPPED, "startup", "NspStartup", {"Levers.iFileArrayIndex": "1"}),
    _i("startup-file-position-cache", "NspStartup: per-handle file position cache",
       SHIPPED, "load", "NspStartup", {"Levers.iFilePositionCache": "1"}),
    _i("startup-dynamic-cast-cache", "NspStartup: dynamic_cast cache for the game's own classes",
       SHIPPED, "startup", "NspStartup", {"Levers.iDynamicCastCache": "1"}),
    # ---- not done yet -------------------------------------------------------------------------------------
    _i("stale-data-refresh", "Refresh months-old mod data on SSDs that slow down on stale data", TODO, "disk",
       needs_yes=True),
    _i("cs-update", "Update Community Shaders", TODO, "frame", needs_yes=True),
    _i("water-reflection-rate", "Lower the water reflection cube refresh rate", TODO, "frame", needs_yes=True),
    _i("shadow-cascades-workers", "Record shadow cascades on worker threads (deferred contexts)", TODO, "frame"),
    _i("decal-preload", "Preload or async-load blood decal textures", TODO, "frame"),
    _i("wer-dumps", "Windows Error Reporting local dumps for crash diagnosis", TODO, "crash", needs_yes=True),
    _i("dialogue-menu-warm", "Keep a warm DialogueMenu instance", TODO, "frame"),
    _i("frame-gen-small-cpu", "Frame generation off on 4-core CPUs", TODO, "frame", needs_yes=True),
    # ---- rejected -----------------------------------------------------------------------------------------
    _i("rejected-m2-staging-alone", "PerfFixes M2: staging alone", REJECTED, "frame"),
    _i("rejected-m7-dedup-all-cbs", "PerfFixes M7: upload dedup for every constant buffer", REJECTED, "frame"),
    _i("rejected-m8-unseen-water", "PerfFixes M8: skip reflections when no water is visible", REJECTED, "frame"),
    _i("rejected-m9-full-bind-filter", "PerfFixes M9: drop every redundant bind", REJECTED, "frame"),
    _i("rejected-attr-cache", "NspStartup: file attribute cache", REJECTED, "startup"),
    _i("rejected-tail-deferral", "NspStartup: defer the DataLoaded tail past the menu", REJECTED, "startup"),
    _i("rejected-archive-file-cache", "NspStartup: archives through the file cache", REJECTED, "load"),
    _i("rejected-file-position-mode3", "NspStartup: iFilePositionCache=3 positioned reads", REJECTED, "load"),
    _i("rejected-nspperf-extras", "NspPerf: ServeOpens, PumpYield, SleepFix, SleepCap", REJECTED, "startup"),
    _i("rejected-read-ahead", "Read-ahead / queue depth / hardlink-flattened Data", REJECTED, "load"),
    _i("rejected-thread-priority", "Raise main and job thread priority", REJECTED, "frame"),
)

BY_ID = {idea.id: idea for idea in IDEAS}


def applicable_ids() -> list[str]:
    return [i.id for i in IDEAS if i.status == SHIPPED]
