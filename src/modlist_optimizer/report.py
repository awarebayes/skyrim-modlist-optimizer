"""Final breakdown report for a cloned profile: one self-contained HTML page with every change the optimizer made,
why it was made (from docs/ideas.md), a diff of each file against what the game would read without it, the
measured before/after numbers and what still needs the user's decision. Written locally and opened in the browser;
it holds the user's paths, so it is never uploaded."""
from __future__ import annotations

import difflib
import html
import json
import re
import statistics
import webbrowser
from collections import defaultdict
from datetime import datetime
from pathlib import Path

from . import apply, catalog, inifile, stats
from .clone import CLONE_MARKER
from .mo2 import Instance, Profile

IDEAS_MD = Path(__file__).resolve().parents[2] / "docs" / "ideas.md"
REPO_IDEAS_URL = "https://github.com/awarebayes/skyrim-modlist-optimizer/blob/main/docs/ideas.md"
FIELDS = ("What", "Applies to", "Gain", "Risk", "Verify", "Off")


def idea_texts(path: Path = IDEAS_MD) -> dict[str, dict[str, str]]:
    """Map idea id -> {field: text} from the catalog's bullet entries. Missing file: empty (titles still show)."""
    if not path.is_file():
        return {}
    out: dict[str, dict[str, str]] = {}
    current: dict[str, str] | None = None
    field = None
    for line in path.read_text(encoding="utf-8").splitlines():
        m = re.match(r'^### <a id="([^"]+)"></a>', line)
        if m:
            current = out.setdefault(m.group(1), {})
            field = None
            continue
        if line.startswith("## ") or line.startswith("---"):
            current, field = None, None
            continue
        if current is None:
            continue
        m = re.match(r"^- \*\*([^*]+?)\.\*\*\s*(.*)$", line)
        if m:
            field = m.group(1)
            current[field] = m.group(2)
        elif field and line.startswith("  "):
            current[field] += " " + line.strip()
    return out


def _inline(text: str) -> str:
    """Markdown subset used in the catalog: `code`, **bold**, [text](link)."""
    s = html.escape(text, quote=False)
    s = re.sub(r"`([^`]+)`", r"<code>\1</code>", s)
    s = re.sub(r"\*\*([^*]+)\*\*", r"<strong>\1</strong>", s)
    s = re.sub(r"\[([^\]]+)\]\(([^)\s]+)\)", lambda m: f'<a href="{_link(m.group(2))}">{m.group(1)}</a>', s)
    return s


def _link(target: str) -> str:
    if target.startswith("#"):
        return REPO_IDEAS_URL + target
    if "://" in target:
        return html.escape(target)
    return "https://github.com/awarebayes/skyrim-modlist-optimizer/blob/main/docs/" + html.escape(target)


def _read(path: Path) -> str:
    return inifile.read_text(path) if path.is_file() else ""


def _diff(before: str, after: str, a: str, b: str) -> list[str]:
    return list(difflib.unified_diff(before.splitlines(), after.splitlines(), a, b, lineterm="", n=2))


def file_diffs(instance: Instance, profile: Profile, manifest: dict) -> list[dict]:
    """Every file the optimizer wrote, diffed against what the game reads without it."""
    out: list[dict] = []
    marker = profile.path / CLONE_MARKER
    source = json.loads(marker.read_text()).get("source") if marker.exists() else None
    if source:
        src = instance.profiles_dir / source / "modlist.txt"
        out.append({
            "path": f"profiles/{profile.name}/modlist.txt",
            "note": f"Mod list of the test profile compared with your played profile {source!r}, which is unchanged.",
            "diff": _diff(_read(src), _read(profile.path / "modlist.txt"),
                          f"{source}/modlist.txt", f"{profile.name}/modlist.txt"),
            "kind": "profile", "before": _read(src), "after": _read(profile.path / "modlist.txt"),
        })
    clean = apply._vfs_without_ours(profile, manifest)
    for mod_name in manifest["mods"]:
        folder = instance.mods_dir / mod_name
        plugin = next((p for p in catalog.PLUGINS.values() if p.mod_name == mod_name), None)
        if plugin:
            dll = folder / "SKSE" / "Plugins" / plugin.dll
            ini_rel = f"SKSE/Plugins/{plugin.ini}"
            out.append({
                "path": f"mods/{mod_name}/{ini_rel}",
                "note": f"New mod. Compared with every key at its off value (the original game behaviour). "
                        f"{plugin.dll}: " + (f"installed, {dll.stat().st_size:,} bytes" if dll.is_file()
                                             else "not installed yet (--no-dll)"),
                "diff": _diff(apply._ini_text(plugin), _read(folder / ini_rel), f"{plugin.ini} (all off)",
                              f"{mod_name}/{ini_rel}"),
                "kind": "new mod", "before": apply._ini_text(plugin), "after": _read(folder / ini_rel),
            })
        for idea_id, record in manifest["ideas"].items():
            if record.get("mod") != mod_name:
                continue
            for rel in record.get("files", []):
                rel = rel.replace("\\", "/")  # manifests written on Windows before paths were stored POSIX-style
                found = clean.find(rel)
                origin = f"{found[0]}/{rel}" if found else "(no such file before)"
                out.append({
                    "path": f"mods/{mod_name}/{rel}",
                    "note": f"Override for {idea_id}. Compared with the copy the game read before: "
                            + (f"mod {found[0]!r}, which is unchanged." if found else "none existed."),
                    "diff": _diff(_read(found[1]) if found else "", _read(folder / rel), origin,
                                  f"{mod_name}/{rel}"),
                    "kind": "override", "before": _read(found[1]) if found else "", "after": _read(folder / rel),
                })
    return out


AREAS = (("startup", "Startup"), ("load", "Loading"), ("frame", "Frame time"), ("disk", "Disk"), ("crash", "Crashes"))


def _setting_chips(keys: dict[str, str], offs: dict[str, str]) -> str:
    chips = []
    for name, value in list(keys.items())[:3]:
        key = name.split(".", 1)[1]
        # Long values are cut by CSS, not here, so --share still sees (and replaces) the whole value.
        chips.append(f"<code title='{html.escape(value)}'>{html.escape(key)} {html.escape(offs.get(name, '') or '∅')}"
                     f"→{html.escape(value or '∅')}</code>")
    if len(keys) > 3:
        chips.append(f"<span class=muted>+{len(keys) - 3} more</span>")
    return " ".join(chips)


def _ideas_html(manifest: dict, texts: dict[str, dict[str, str]]) -> str:
    if not manifest["ideas"]:
        return "<p class=muted>Nothing is applied in this profile.</p>"
    groups: dict[str, list[str]] = defaultdict(list)
    for idea_id, record in manifest["ideas"].items():
        idea = catalog.BY_ID.get(idea_id)
        t = texts.get(idea_id, {})
        plugin = catalog.PLUGINS.get(idea.plugin) if idea and idea.plugin else None
        offs = {f"{k.section}.{k.key}": k.off for k in plugin.keys} if plugin else {}
        keys = record.get("keys", {})
        rows = "".join(
            f"<tr><td><code>[{html.escape(n.split('.', 1)[0])}] {html.escape(n.split('.', 1)[1])}</code></td>"
            f"<td><code>{html.escape(offs.get(n, '') or '(empty)')}</code></td>"
            f"<td><code>{html.escape(v or '(empty)')}</code></td></tr>"
            for n, v in keys.items())
        table = (f"<div class=wrap><table class=keys><tr><th>setting</th><th>was (off)</th><th>now</th></tr>{rows}"
                 "</table></div>" if rows else "")
        info = "".join(f"<dt>{label}</dt><dd>{_inline(t[f])}</dd>"
                       for f, label in (("What", "What and why"), ("Gain", "Measured gain (example)"),
                                        ("Risk", "Risk"), ("Verify", "How it was checked"), ("Off", "Turn it off"))
                       if t.get(f))
        files = [f"mods/{record.get('mod', '')}/{r}" for r in record.get("files", [])]
        chips = _setting_chips(keys, offs) or (f"<code>{html.escape(files[0])}</code>" if files else "")
        title = idea.title if idea else idea_id
        groups[idea.area if idea else "other"].append(
            f'<details class=idea><summary><span class=title>{html.escape(title)}</span>'
            f'<span class=chips>{chips}</span></summary>'
            f"<p class=muted><code>{html.escape(idea_id)}</code> in mod <code>{html.escape(record.get('mod', ''))}</code>. "
            f"Undo just this one: <code>modlist-optimizer revert &lt;instance&gt; --profile &lt;clone&gt; --idea "
            f"{html.escape(idea_id)}</code></p>{table}<dl>{info}</dl></details>")
    out = ['<p class=tools><button type=button data-toggle-ideas>Expand all</button></p>']
    for area, label in AREAS + tuple((a, a.title()) for a in groups if a not in dict(AREAS)):
        if groups.get(area):
            out.append(f"<h3>{label} <span class=muted>({len(groups[area])})</span></h3>" + "".join(groups[area]))
    return "\n".join(out)


MAX_DIFF_ROWS = 400  # the optimizer writes small configs; anything longer is cut, the file itself is the source


def _hunks(before: str, after: str, context: int = 3) -> list[dict]:
    """Hunks with line numbers, each a list of (old line no, old text, new line no, new text, kind) rows paired for a
    side-by-side view. kind is ctx, del, add or chg (a removed and an added line on one row)."""
    a, b = before.splitlines(), after.splitlines()
    out = []
    for group in difflib.SequenceMatcher(None, a, b, autojunk=False).get_grouped_opcodes(context):
        rows = []
        for tag, i1, i2, j1, j2 in group:
            if tag == "equal":
                rows += [(i + 1, a[i], j1 + k + 1, b[j1 + k], "ctx") for k, i in enumerate(range(i1, i2))]
                continue
            n = max(i2 - i1, j2 - j1)
            for k in range(n):
                i, j = i1 + k, j1 + k
                old = (i + 1, a[i]) if i < i2 else (None, None)
                new = (j + 1, b[j]) if j < j2 else (None, None)
                kind = "chg" if old[0] and new[0] else "del" if old[0] else "add"
                rows.append((old[0], old[1], new[0], new[1], kind))
        first = group[0]
        out.append({"header": f"@@ -{first[1] + 1} +{first[3] + 1} @@", "start": (first[1], first[3]), "rows": rows})
    return out


def _cell(no, text, side: str) -> str:
    if no is None:
        return "<td class='ln empty'></td><td class='code empty'></td>"
    return (f"<td class=ln data-n={no}></td><td class='code {side}'><span class=sign></span>"
            f"{html.escape(text) or ' '}</td>")


def _diff_html(d: dict, index: int) -> str:
    hunks = _hunks(d.get("before", ""), d.get("after", ""))
    adds = sum(1 for h in hunks for r in h["rows"] if r[4] in ("add", "chg") and r[2])
    dels = sum(1 for h in hunks for r in h["rows"] if r[4] in ("del", "chg") and r[0])
    anchor = f"file-{index}"
    head = (f"<summary><span class=fname>{html.escape(d['path'])}</span>"
            f"<span class=badge>{html.escape(d.get('kind', ''))}</span>"
            f"<span class=stat><b class=plus>+{adds}</b> <b class=minus>−{dels}</b></span></summary>"
            f"<p class='muted note'>{html.escape(d['note'])}</p>")
    if not hunks:
        return f"<details class=file id={anchor} open>{head}<p class=muted>No difference.</p></details>"
    uni, split, shown, prev_end = [], [], 0, (0, 0)
    for h in hunks:
        skipped = h["start"][0] - prev_end[0]
        label = html.escape(h["header"]) + (f" <span class=muted>· {skipped} unchanged lines hidden</span>"
                                            if skipped > 0 else "")
        uni.append(f"<tr class=hunk><td colspan=3>{label}</td></tr>")
        split.append(f"<tr class=hunk><td colspan=4>{label}</td></tr>")
        dels: list[str] = []
        adds: list[str] = []

        def flush() -> None:
            # Unified view lists a change block's removed lines first, then its added lines, like git.
            uni.extend(dels + adds)
            dels.clear()
            adds.clear()

        for old_no, old, new_no, new, kind in h["rows"]:
            if shown >= MAX_DIFF_ROWS:
                break
            shown += 1
            if kind == "ctx":
                flush()
                uni.append(f"<tr class=ctx><td class=ln data-n={old_no}></td><td class=ln data-n={new_no}></td>"
                           f"<td class=code><span class=sign></span>{html.escape(old) or ' '}</td></tr>")
                split.append(f"<tr class=ctx>{_cell(old_no, old, '')}{_cell(new_no, new, '')}</tr>")
                continue
            if old_no:
                dels.append(f"<tr class=del><td class=ln data-n={old_no}></td><td class=ln></td>"
                            f"<td class=code><span class=sign></span>{html.escape(old) or ' '}</td></tr>")
            if new_no:
                adds.append(f"<tr class=add><td class=ln></td><td class=ln data-n={new_no}></td>"
                            f"<td class=code><span class=sign></span>{html.escape(new) or ' '}</td></tr>")
            split.append(f"<tr class=row-{kind}>{_cell(old_no, old, 'del')}{_cell(new_no, new, 'add')}</tr>")
        flush()
        prev_end = (h["start"][0] + sum(1 for r in h["rows"] if r[0]), 0)
    cut = (f"<p class=muted>Cut at {MAX_DIFF_ROWS} lines; open the file for the rest.</p>"
           if shown >= MAX_DIFF_ROWS else "")
    return (f"<details class=file id={anchor} open>{head}<div class=diffview>"
            f"<table class='diff unified'>{''.join(uni)}</table>"
            f"<table class='diff split'><colgroup><col class=lncol><col><col class=lncol><col></colgroup>"
            f"{''.join(split)}</table></div>{cut}</details>")


def _files_html(diffs: list[dict]) -> str:
    if not diffs:
        return "<p class=muted>No files changed.</p>"
    items = []
    for i, d in enumerate(diffs):
        hunks = _hunks(d.get("before", ""), d.get("after", ""))
        adds = sum(1 for h in hunks for r in h["rows"] if r[4] in ("add", "chg") and r[2])
        dels = sum(1 for h in hunks for r in h["rows"] if r[4] in ("del", "chg") and r[0])
        items.append(f"<li><a href='#file-{i}'>{html.escape(d['path'])}</a> <b class=plus>+{adds}</b> "
                     f"<b class=minus>−{dels}</b></li>")
    return (f"<div class=difftools><ul class=filelist>{''.join(items)}</ul>"
            "<div class=seg role=group aria-label='Diff layout'><button type=button data-view=unified "
            "aria-pressed=true>Unified</button><button type=button data-view=split aria-pressed=false>Split</button>"
            "</div></div><div id=diffs class=view-unified>"
            + "".join(_diff_html(d, i) for i, d in enumerate(diffs)) + "</div>")


def result_table(rows: list[dict], base: str, opt: str) -> list[dict]:
    """Mean per (scene, metric) of each arm; startup rows first."""
    grouped: dict[tuple[str, str], dict[str, list[dict]]] = defaultdict(lambda: defaultdict(list))
    for r in rows:
        grouped[(r.get("kind", "scene"), r.get("scene", "-"))][r["arm"]].append(r)
    out = []
    for (kind, scene), arms in sorted(grouped.items(), key=lambda kv: (kv[0][0] != "startup", kv[0])):
        a, b = arms.get(base, []), arms.get(opt, [])
        for key, label, higher_better in stats.METRICS:
            va = [r[key] for r in a if r.get(key) is not None]
            vb = [r[key] for r in b if r.get(key) is not None]
            if not va or not vb:
                continue
            ma, mb = statistics.fmean(va), statistics.fmean(vb)
            pct = (mb - ma) / ma * 100 if ma else 0.0
            verdict = "same" if abs(pct) < 0.05 else "better" if (pct > 0) == higher_better else "worse"
            out.append({"scene": scene, "metric": label, "before": ma, "after": mb, "pct": pct, "verdict": verdict,
                        "runs": f"{len(va)}/{len(vb)}"})
    return out


NOISE_NOTE = ("Mean of the runs in each arm. One run per arm means a change smaller than the scene's run-to-run "
              "spread (startup about 2-3 s, fps in combat up to 15 %) is not a result.")


def _results_html(rows: list[dict], base: str, opt: str) -> str:
    if not rows:
        return ("<p class=muted>No measurements given. Pass <code>--results results.jsonl</code> from "
                "<code>modlist-optimizer measure</code> to show before/after numbers.</p>")
    table = result_table(rows, base, opt)
    if not table:
        return f"<p class=muted>The results file has no rows for both arms {base!r} and {opt!r}.</p>"
    cls = {"better": "good", "worse": "bad", "same": "muted"}
    out = [f"<tr><td>{html.escape(r['scene'])}</td><td>{html.escape(r['metric'])}</td>"
           f"<td class=num>{r['before']:.2f}</td><td class=num>{r['after']:.2f}</td>"
           f"<td class='num {cls[r['verdict']]}'>{r['pct']:+.1f}%</td><td class=num>{r['runs']}</td></tr>"
           for r in table]
    return (f"<table class=results><tr><th>scene</th><th>metric</th><th>before ({html.escape(base)})</th>"
            f"<th>after ({html.escape(opt)})</th><th>change</th><th>runs</th></tr>{''.join(out)}</table>"
            f"<p class=muted>{NOISE_NOTE}</p>")


def pending(scan_data: dict | None, applied: set[str]) -> list[dict]:
    """Decisions that need the user first, then levers that apply but were left off."""
    out = []
    for f in sorted((scan_data or {}).get("findings", []), key=lambda f: not f.get("needs_yes")):
        if f["id"] in applied or f.get("applies") is False:
            continue
        if not (f.get("needs_yes") or f["status"] == catalog.SHIPPED):
            continue
        out.append({**f, "state": "needs your yes" if f.get("needs_yes") else "applies, not turned on"})
    return out


def _pending_html(scan_data: dict | None, applied: set[str]) -> str:
    if not scan_data:
        return ("<p class=muted>Pass <code>--scan scan.json</code> from <code>modlist-optimizer scan</code> to list "
                "the ideas that need your decision.</p>")
    rows = [f"<tr><td>{html.escape(f['title'])}<br><a href='{REPO_IDEAS_URL}#{html.escape(f['id'])}'>"
            f"<code>{html.escape(f['id'])}</code></a></td><td>{f['state']}</td><td>{html.escape(f['evidence'])}</td></tr>"
            for f in pending(scan_data, applied)]
    if not rows:
        return "<p class=muted>Nothing is waiting for a decision.</p>"
    return f"<table><tr><th>idea</th><th>state</th><th>evidence from the scan</th></tr>{''.join(rows)}</table>"


CSS = """
:root{color-scheme:light;--bg:#fbfaf7;--fg:#1d1d1b;--muted:#6b6a65;--card:#fff;--line:#e4e1d8;--accent:#2f5d8a;
--add-bg:#e9f6ec;--add-hl:#c9ebd2;--add:#1b6b34;--del-bg:#fcecea;--del-hl:#f6cdc8;--del:#a3271b;--hunk-bg:#eef1f8;
--hunk:#4a5a8a;--ln:#8d8b84;--good:#1b6b34;--bad:#a3271b}
@media (prefers-color-scheme:dark){:root{color-scheme:dark;--bg:#161615;--fg:#e9e7e1;--muted:#9c9a93;--card:#1f1f1d;
--line:#33322e;--accent:#8ab4e0;--add-bg:#15301e;--add-hl:#1f4a2c;--add:#8fd8a5;--del-bg:#3a1b18;--del-hl:#5a2823;
--del:#f0a49a;--hunk-bg:#232838;--hunk:#a9b7e6;--ln:#6f6d67;--good:#8fd8a5;--bad:#f0a49a}}
*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--fg);font:15px/1.55 system-ui,-apple-system,
"Segoe UI",sans-serif}main{max-width:1100px;margin:0 auto;padding:32px 16px 64px}h1{font-size:26px;margin:0 0 4px}
h2{font-size:19px;margin:36px 0 10px;padding-bottom:6px;border-bottom:1px solid var(--line)}
h3{font-size:15px;margin:18px 0 6px}a{color:var(--accent)}
.muted{color:var(--muted)}code{font:13px ui-monospace,Menlo,Consolas,monospace}
.summary{display:grid;grid-template-columns:repeat(auto-fit,minmax(180px,1fr));gap:10px;margin:18px 0}
.summary div{background:var(--card);border:1px solid var(--line);border-radius:8px;padding:10px 14px}
.summary b{display:block;font-size:22px}details{background:var(--card);border:1px solid var(--line);
border-radius:8px;margin:8px 0;padding:8px 14px}summary{cursor:pointer;font-weight:600}
details.idea summary{display:flex;flex-wrap:wrap;gap:4px 12px;align-items:baseline}
.chips{font-weight:400;display:flex;flex-wrap:wrap;gap:6px}.chips code{max-width:260px;overflow:hidden;text-overflow:ellipsis;white-space:nowrap;font-size:12px;color:var(--muted);
background:var(--bg);border:1px solid var(--line);border-radius:4px;padding:0 5px}
dl{margin:8px 0 4px}dt{font-weight:600;margin-top:8px}dd{margin:2px 0 0}table{border-collapse:collapse;width:100%;
margin:8px 0;font-size:14px}th,td{border-bottom:1px solid var(--line);padding:5px 8px;text-align:left;vertical-align:top}
th{color:var(--muted);font-weight:600}.num{text-align:right;font-variant-numeric:tabular-nums}.good{color:var(--good);
font-weight:600}.bad{color:var(--bad);font-weight:600}.wrap{overflow-x:auto}
button{font:inherit;font-size:13px;color:var(--fg);background:var(--card);border:1px solid var(--line);
border-radius:6px;padding:3px 10px;cursor:pointer}button[aria-pressed=true]{background:var(--accent);
color:var(--bg);border-color:var(--accent)}.tools{margin:0}
.difftools{display:flex;flex-wrap:wrap;justify-content:space-between;gap:10px;align-items:flex-start}
.filelist{margin:0;padding:0;list-style:none;font:13px ui-monospace,Menlo,Consolas,monospace}
.filelist li{margin:2px 0}.seg{display:flex}.seg button{border-radius:0}.seg button:first-child{border-radius:6px 0 0 6px}
.seg button:last-child{border-radius:0 6px 6px 0;margin-left:-1px}
.plus{color:var(--good);font-weight:600}.minus{color:var(--bad);font-weight:600}
details.file{padding:0;overflow:hidden}details.file>summary{display:flex;flex-wrap:wrap;gap:6px 12px;
align-items:center;padding:8px 12px;background:var(--bg);border-bottom:1px solid var(--line)}
.fname{font:600 13px ui-monospace,Menlo,Consolas,monospace;word-break:break-all}
.badge{font-size:11px;font-weight:500;color:var(--muted);border:1px solid var(--line);border-radius:10px;
padding:0 7px}.stat{margin-left:auto;font-size:13px}.note{margin:8px 12px;font-size:13px}
.diffview{overflow-x:auto}table.diff{margin:0;font:12.5px/1.5 ui-monospace,Menlo,Consolas,monospace;
table-layout:auto;border-top:1px solid var(--line)}table.diff td{border:0;padding:0 8px;white-space:pre;
vertical-align:top}table.diff td.ln{width:1%;min-width:44px;text-align:right;color:var(--ln);user-select:none}
table.diff td.ln::before{content:attr(data-n)}td.code .sign{display:inline-block;width:1.2em;user-select:none;
color:var(--muted)}tr.add td{background:var(--add-bg)}tr.add td.code{color:var(--add)}tr.add .sign::before{content:"+"}
tr.del td{background:var(--del-bg)}tr.del td.code{color:var(--del)}tr.del .sign::before{content:"−"}
tr.hunk td{background:var(--hunk-bg);color:var(--hunk);padding:3px 10px;font-size:12px}
.split col.lncol{width:48px}.split td.code{width:50%;white-space:pre-wrap;word-break:break-all}
.split td.code.del{background:var(--del-bg);color:var(--del)}.split td.code.add{background:var(--add-bg);color:var(--add)}
.split td.ln:has(+td.code.del){background:var(--del-bg)}.split td.ln:has(+td.code.add){background:var(--add-bg)}
.split tr.ctx td.code{color:var(--fg)}.split td.empty{background:var(--bg)}
.split td.code.del .sign::before{content:"−"}.split td.code.add .sign::before{content:"+"}
.split tr.row-chg td.code.del{background:var(--del-hl)}.split tr.row-chg td.code.add{background:var(--add-hl)}
.view-unified table.split,.view-split table.unified{display:none}
"""

JS = """
document.querySelectorAll('[data-view]').forEach(b=>b.addEventListener('click',()=>{
  document.getElementById('diffs').className='view-'+b.dataset.view;
  document.querySelectorAll('[data-view]').forEach(x=>x.setAttribute('aria-pressed',x===b));
  try{localStorage.setItem('mlo-diff-view',b.dataset.view)}catch(e){}
}));
try{const v=localStorage.getItem('mlo-diff-view');if(v)document.querySelector('[data-view='+v+']').click()}catch(e){}
document.querySelectorAll('[data-toggle-ideas]').forEach(b=>b.addEventListener('click',()=>{
  const all=[...document.querySelectorAll('details.idea')],open=!all.every(d=>d.open);
  all.forEach(d=>d.open=open);b.textContent=open?'Collapse all':'Expand all';
}));
"""


def render(instance: Instance, profile: Profile, results: list[dict] | None = None, scan_data: dict | None = None,
           base: str = "off", opt: str = "on", texts: dict[str, dict[str, str]] | None = None,
           share: bool = False) -> str:
    manifest = apply.status(profile)
    texts = idea_texts() if texts is None else texts
    diffs = file_diffs(instance, profile, manifest)
    privacy = ("Local paths and user names were replaced with placeholders for sharing." if share
               else "This page holds your local paths; keep it on your PC.")
    marker = profile.path / CLONE_MARKER
    source = json.loads(marker.read_text()).get("source", "?") if marker.exists() else "?"
    n_ideas, n_mods = len(manifest["ideas"]), len(manifest["mods"])
    n_files = sum(1 for d in diffs if d["diff"])
    when = datetime.now().strftime("%Y-%m-%d %H:%M")
    off_all = "modlist-optimizer revert &lt;instance&gt; --profile &lt;clone&gt; --all"
    return f"""<!doctype html><html lang=en><head><meta charset=utf-8>
<meta name=viewport content="width=device-width,initial-scale=1"><title>Optimizer report</title>
<style>{CSS}</style></head><body><main>
<h1>Optimizer report: {html.escape(profile.name)}</h1>
<p class=muted>Generated {when}. Test profile <code>{html.escape(profile.name)}</code>, cloned from
<code>{html.escape(source)}</code>. Your played profile, the other mods, the game folder and your saves were not
changed. {privacy}</p>
<div class=summary><div><b>{n_ideas}</b>optimizations on</div><div><b>{n_mods}</b>mods added by the optimizer</div>
<div><b>{n_files}</b>files changed (diffs below)</div></div>

<h2>Before and after</h2><div class=wrap>{_results_html(results or [], base, opt)}</div>

<h2>What was changed and why</h2>
<p class=muted>Each optimization is one setting; its off value restores the original game behaviour. Undo all of
them with <code>{off_all}</code>. Gains quoted are from the example modlist; your own numbers are above.</p>
{_ideas_html(manifest, texts)}

<h2>Files changed (diff)</h2>
<p class=muted>Only files the optimizer wrote. Red is what the game read before, green what it reads now; unchanged
stretches are folded.</p>
{_files_html(diffs)}

<h2>Waiting for your decision</h2><div class=wrap>{_pending_html(scan_data, set(manifest['ideas']))}</div>
<p class=muted>Every idea, including the rejected ones, is explained in
<a href="{REPO_IDEAS_URL}">docs/ideas.md</a>.</p>
</main><script>{JS}</script></body></html>
"""


def _md_cell(text: str) -> str:
    return str(text).replace("|", "\\|").replace("\n", " ")


def _fence(lines: list[str]) -> str:
    body = "\n".join(lines)
    ticks = "````" if "```" in body else "```"
    return f"{ticks}diff\n{body}\n{ticks}"


def render_markdown(instance: Instance, profile: Profile, results: list[dict] | None = None,
                    scan_data: dict | None = None, base: str = "off", opt: str = "on",
                    texts: dict[str, dict[str, str]] | None = None) -> str:
    """The same report as Markdown, for a gist, an issue or a case study."""
    manifest = apply.status(profile)
    texts = idea_texts() if texts is None else texts
    diffs = file_diffs(instance, profile, manifest)
    marker = profile.path / CLONE_MARKER
    source = json.loads(marker.read_text()).get("source", "?") if marker.exists() else "?"
    n_files = sum(1 for d in diffs if d["diff"])
    out = [f"# Optimizer report: {profile.name}", "",
           f"Test profile `{profile.name}`, cloned from `{source}`. The played profile, the other mods, the game "
           "folder and the saves were not changed.", "",
           f"**{len(manifest['ideas'])}** optimizations on · **{len(manifest['mods'])}** mods added by the optimizer · "
           f"**{n_files}** files changed", "", "## Before and after", ""]
    table = result_table(results or [], base, opt)
    if table:
        mark = {"better": " ✅", "worse": " ⚠️", "same": ""}
        out += [f"| scene | metric | before ({base}) | after ({opt}) | change | runs |", "|---|---|--:|--:|--:|--:|"]
        out += [f"| {_md_cell(r['scene'])} | {r['metric']} | {r['before']:.2f} | {r['after']:.2f} | "
                f"{r['pct']:+.1f}%{mark[r['verdict']]} | {r['runs']} |" for r in table]
        out += ["", f"_{NOISE_NOTE}_"]
    else:
        out.append("_No measurements given._")
    out += ["", "## What was changed and why", "",
            "Each optimization is one setting; its off value restores the original game behaviour. Undo all of them "
            "with `modlist-optimizer revert <instance> --profile <clone> --all`. Gains quoted are from the example "
            "modlist; the numbers above are this modlist's.", ""]
    for idea_id, record in manifest["ideas"].items():
        idea = catalog.BY_ID.get(idea_id)
        t = texts.get(idea_id, {})
        plugin = catalog.PLUGINS.get(idea.plugin) if idea and idea.plugin else None
        offs = {f"{k.section}.{k.key}": k.off for k in plugin.keys} if plugin else {}
        out += [f"### {idea.title if idea else idea_id}", "",
                f"`{idea_id}` · {idea.area if idea else ''} · in mod `{record.get('mod', '')}` · "
                f"undo: `revert --idea {idea_id}`", ""]
        keys = record.get("keys", {})
        if keys:
            out += ["| setting | was (off) | now |", "|---|---|---|"]
            out += [f"| `[{n.split('.', 1)[0]}] {n.split('.', 1)[1]}` | `{_md_cell(offs.get(n, '') or '(empty)')}` | "
                    f"`{_md_cell(v or '(empty)')}` |" for n, v in keys.items()]
            out.append("")
        for f, label in (("What", "What and why"), ("Gain", "Measured gain (example)"), ("Risk", "Risk"),
                         ("Verify", "How it was checked"), ("Off", "Turn it off")):
            if t.get(f):
                out += [f"- **{label}.** {t[f]}"]
        out.append("")
    out += ["## Files changed (diff)", ""]
    for d in diffs:
        out += [f"<details><summary><code>{html.escape(d['path'])}</code></summary>", "", d["note"], "",
                _fence(d["diff"]) if d["diff"] else "_No difference._", "", "</details>", ""]
    rows = pending(scan_data, set(manifest["ideas"]))
    if scan_data:
        out += ["## Waiting for a decision", ""]
        if rows:
            out += ["| idea | state | evidence from the scan |", "|---|---|---|"]
            out += [f"| [{_md_cell(f['title'])}]({REPO_IDEAS_URL}#{f['id']}) | {f['state']} | {_md_cell(f['evidence'])} |"
                    for f in rows]
        else:
            out.append("Nothing is waiting for a decision.")
        out.append("")
    out += [f"Every idea, including the rejected ones, is explained in [docs/ideas.md]({REPO_IDEAS_URL}). "
            "Generated by [skyrim-modlist-optimizer](https://github.com/awarebayes/skyrim-modlist-optimizer).", ""]
    return "\n".join(out)


def redact(text: str, instance: Instance, escape: bool = False) -> str:
    """Strip local paths before a report is shared: the MO2 instance, the game folder and any user profile folder."""
    subs = [(str(instance.path), "<MO2 instance>")]
    if instance.game_dir:
        subs.insert(0, (str(instance.game_dir), "<game folder>"))
    home = Path.home()
    subs.append((str(home), "<home>"))
    for raw, placeholder in subs:
        for variant in {raw, raw.replace("\\", "/"), raw.replace("/", "\\"), raw.replace("\\", "\\\\")}:
            text = re.sub(re.escape(variant), lambda _m, p=placeholder: html.escape(p) if escape else p, text,
                          flags=re.I)
    user = "&lt;user&gt;" if escape else "<user>"
    text = re.sub(r"(?i)\b([a-z]:[\\/]+users[\\/]+)[^\\/\s<>&\"'`|]+", lambda m: m.group(1) + user, text)
    return re.sub(r"(/(?:Users|home)/)[^/\s<>&\"'`|]+", lambda m: m.group(1) + user, text)


def write(instance: Instance, profile: Profile, out: Path, results: Path | None = None, scan_json: Path | None = None,
          base: str = "off", opt: str = "on", open_browser: bool = True, share: bool = False) -> Path:
    """out ending in .md writes Markdown, anything else HTML. share strips local paths."""
    rows = stats.read_results(results) if results else None
    scan_data = json.loads(scan_json.read_text()) if scan_json else None
    markdown = out.suffix.lower() == ".md"
    text = (render_markdown(instance, profile, rows, scan_data, base, opt) if markdown
            else render(instance, profile, rows, scan_data, base, opt, share=share))
    if share:
        text = redact(text, instance, escape=not markdown)
    out.write_text(text, encoding="utf-8")
    if open_browser and not markdown:
        webbrowser.open(out.resolve().as_uri())
    return out
