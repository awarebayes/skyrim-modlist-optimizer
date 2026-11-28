# Agent entry point

This repository is an agent skill plus a small Python CLI for profiling and optimizing MO2-managed Skyrim SE/AE
modlists. Any coding agent can use it.

- Read [skills/modlist-optimizer/SKILL.md](skills/modlist-optimizer/SKILL.md) first. It holds the method and the
  safety rules.
- The lever catalog is [docs/ideas.md](docs/ideas.md), with a worked example in
  [docs/case-study-nsp.md](docs/case-study-nsp.md). Live measurement through skyrim-devtools is described in
  [docs/measuring.md](docs/measuring.md).
- Contributing back (offer once, explicit yes, scrub, show the diff): [CONTRIBUTING.md](CONTRIBUTING.md) and step 7 of
  the skill.
- CLI: `pip install -e .`, then `modlist-optimizer --help`. Tests: `python -m pytest` (Python 3.11+).

Rules for changing this repository:
- No game files, game binary bytes, disassembly, decompiler output, dumps or symbol tables. Name engine functions by
  behaviour plus Address Library ID. A lever found by reading the engine reconstruction in
  [skyrim_decomp](https://github.com/Mudcrab-Team/skyrim_decomp) may say so.
- No machine-specific paths, user names or host names. Use placeholders such as `<MO2 instance>`.
- Code comments explain why, never when or for whom.
- A new idea gets an entry in `docs/ideas.md` and `src/modlist_optimizer/catalog.py`. The tests check both.
