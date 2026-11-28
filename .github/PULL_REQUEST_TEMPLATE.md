## What

<!-- New idea / result on another setup / rejected idea / detection rule / case study / bug fix -->

## Evidence

<!-- Measured on one modlist/PC; yours will differ. -->
- Modlist and runtime:
- Hardware (coarse, optional):
- Before → after:
- Runs per arm, scenes:
- Exactness check (form-state hash, verify mode, GPU readback, log diff, visual only):

## Checklist

- [ ] `modlist-optimizer contribute --dry-run` is clean, or each finding is explained below
- [ ] No machine details (user names, paths, IPs, host names), no game files, bytes, saves, disassembly or raw addresses
- [ ] Catalog entries follow the template in CONTRIBUTING.md (anchor id, What / Applies to / Gain / Risk / Verify / Off)
- [ ] `python -m pytest` passes (code changes)
- [ ] Every new lever is one ini key whose off value restores the original behaviour
