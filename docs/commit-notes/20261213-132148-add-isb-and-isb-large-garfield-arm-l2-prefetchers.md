# configs: Add isb and isb-large Garfield ARM L2 prefetchers

- **Date:** 2026-12-13 13:21   ·   **Branch:** rbdev

## Goal
Make the Irregular Stream Buffer selectable at L2 via
`--l2-prefetcher isb` / `isb-large` for comparison against BOP,
Pythia and SPP+PPF.

## Summary of changes
- `isb`: stock gem5 table sizes with `on_inst=False`,
  `cache_snoop=True`, `cross_pages=True` (physical-address prefetching).
- `isb-large`: 8192-entry 16-way PS/SP AMCs, 512-entry 16-way training
  unit, `chunk_size=64`; hashed set indexing on the training unit and
  PS-AMC to avoid aligned-PC and region set aliasing.

## Files changed
- `configs/garfield/arm/cache_hierarchy.py` — add `_make_isb_prefetcher()` / `_make_isb_large_prefetcher()` and register `isb` / `isb-large` in `L2_PREFETCHER_FACTORIES`
