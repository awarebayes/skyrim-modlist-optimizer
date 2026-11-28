"""Exactness check for load-time levers: compare NspStartup's form-state hash between runs.

With [Marks] bFormStateHash=1, NspStartup hashes every form's distributed fields at the first load (after any
deferred DataLoaded work is joined) and logs a total, a hash per form type, per-part NPC hashes and a hash of each
form's list of defining plugins. Equal totals mean every hashed field of every form matched. Runtime-created
leveled NPC bases are random per launch, so for NPCs (type 43) only the plugin-defined parts must match."""
from __future__ import annotations

from dataclasses import dataclass, field
from pathlib import Path


@dataclass
class FormState:
    total: tuple[str, ...] | None = None
    types: dict[str, tuple[str, ...]] = field(default_factory=dict)
    npc_parts: dict[str, str] = field(default_factory=dict)
    files: str | None = None


def read_log(path: Path) -> FormState:
    state = FormState()
    for line in path.read_text(errors="replace").splitlines():
        f = line.split("\t")
        if len(f) > 6 and f[3] == "form state":
            state.total = tuple(f[5:8])
        elif len(f) > 6 and f[3] == "form state type":
            state.types[f[4]] = (f[5], f[6])
        elif len(f) > 6 and f[3] == "form state npc part":
            state.npc_parts[f[4]] = f[5]
        elif len(f) > 5 and f[3] == "form state files":
            state.files = f[5]
    return state


def compare(reference: FormState, other: FormState) -> dict:
    if reference.total is None or other.total is None:
        return {"verdict": "MISSING", "details": ["a log has no form state line; set [Marks] bFormStateHash=1"]}
    other_types = [t for t in sorted(set(reference.types) | set(other.types), key=int)
                   if t != "43" and reference.types.get(t) != other.types.get(t)]
    npc = [k for k in sorted(set(reference.npc_parts) | set(other.npc_parts), key=int)
           if reference.npc_parts.get(k) != other.npc_parts.get(k)]
    if reference.total[0] == other.total[0]:
        verdict = "MATCH"
    elif (not other_types and not npc and other.npc_parts
          and reference.types.get("43", ("",))[0] == other.types.get("43", ("",))[0]):
        verdict = "EXACT"  # only runtime-created NPC bases differ
    else:
        verdict = "DIFFERENT"
    files = "n/a" if reference.files is None or other.files is None else (
        "same" if reference.files == other.files else "DIFFERENT")
    details = [f"type {t}: {reference.types.get(t)} vs {other.types.get(t)}" for t in other_types]
    details += [f"plugin-defined npc part {k}: {reference.npc_parts.get(k)} vs {other.npc_parts.get(k)}" for k in npc]
    if files == "DIFFERENT":
        verdict = "DIFFERENT"
    return {"verdict": verdict, "files": files, "details": details}
