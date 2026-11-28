# Contributing

Contributions from people and their agents are welcome. Every modlist and PC is different, so each measured result
from another setup makes the catalog more useful.

## What is welcome

- **A new idea**: a lever, with numbers. Add an entry to `docs/ideas.md`, and to `src/modlist_optimizer/catalog.py`
  if `apply` can turn it on.
- **A result for an existing idea on another modlist or PC**: add a line under that idea's **Gain** as "Other
  setups", or write a case study.
- **A rejected idea with numbers**: something you tried that did not pay off. This saves the next person the work.
- **A detection rule**: `scan` should notice a DLL, an INI flag or a mod that makes an idea apply.
- **A case study**: `docs/case-studies/<modlist>.md`, following the template below.
- **A bug fix** in the CLI or the plugins, with a test (Python) or a note on how it was verified (plugins).

## Evidence expectations

- Before and after numbers, the run count per arm, and the scenes (or startup, or load) they come from.
- How exactness was verified: form-state hash, the lever's verify mode, GPU readback, a log diff, or "visual only".
- The label **"measured on one modlist/PC; yours will differ"** next to every number.
- One run per arm is fine. Say it, and say whether the difference is larger than the scene's run-to-run spread.
- Estimates are welcome when they are marked as GUESS or estimate.

## Privacy and legal rules (also for agents)

- No machine details: user names, home or install paths, IP addresses, host names, remote-access keys or VPN details, e-mail
  addresses other than a public git identity. Use placeholders such as `<MO2 instance>`.
- No game files or their bytes, saves, disassembly, decompiler output, dumps, symbol tables, or raw executable
  addresses. Name engine functions by behaviour plus Address Library ID.
- Modlist names and public mod names are fine.
- Describe hardware coarsely, and only if you agree to share it, for example "8-core CPU, 32 GB, NVMe SSD". No
  serial numbers or exact part numbers are needed.
- Run `modlist-optimizer contribute --dry-run` before committing. It lists what would be published and flags
  likely private content (user folder paths, private IPs, raw addresses, byte dumps, this machine's user and host
  names, game or binary files). Fix or justify every finding.
- Code comments explain why the code does something. Leave out dates, chats and who asked.

## How

1. Fork `awarebayes/skyrim-modlist-optimizer` and make a branch.
2. Make the change in the right place (see the templates). For code, add or update tests, then run
   `python -m pytest`.
3. Run `modlist-optimizer contribute --dry-run` and read `git diff`.
4. Open a pull request. The template asks for the evidence above.

You can also open an issue (idea, result or bug form) without writing any code.

## Catalog entry template (`docs/ideas.md`)

Put it under the right section (Shipped, Not done, Rejected). The anchor id must be unique and match
`catalog.py` if the idea is there. The tests check this.

```markdown
### <a id="short-kebab-id"></a>Plugin or area: one-line name

- **What.** The mechanism in plain words: what the game or a mod does slowly, and what the lever does instead.
  Engine functions by behaviour plus Address Library ID.
- **Applies to.** Detection hint: which DLL, INI key, mod or runtime makes it relevant.
- **Gain.** <Modlist> example (measured on one modlist/PC; yours will differ): before → after, run count, scenes.
- **Risk.** What could go wrong, and what was seen.
- **Verify.** How exactness was checked, and how a user can check it.
- **Off.** The one ini key (or the step) that restores the original behaviour.
```

A rejected entry is a heading plus a short paragraph: what was tried, the numbers, and why it did not pay off.

## Case-study template (`docs/case-studies/<modlist>.md`)

```markdown
# Case study: <modlist name>

**One modlist, one PC.** <Modlist> (<approx. mod and plugin counts>, key frameworks, runtime) on <coarse hardware,
if shared>. Your numbers will differ.

## Summary
| | Original | Optimized | Change |
|---|---|---|---|
| Startup to usable main menu | | | |
| Average fps (scenes, frame generation on/off) | | | |
| p99 frame time | | | |
| Save load | | | |

## Levers on
Catalog ids, with any non-default ini values.

## Method
Scenes, run count per arm, warmup, load path (main menu or stepping load), and what was verified and how.

## Notes
Surprises, crashes (by arm), rejected levers and why.
```
