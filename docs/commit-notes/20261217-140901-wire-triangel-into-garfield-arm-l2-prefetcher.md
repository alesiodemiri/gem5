# configs: Wire triangel into Garfield ARM --l2-prefetcher

- **Date:** 2026-12-17 14:09   ·   **Branch:** triangel

## Goal
Make the Triangel prefetcher selectable at the L2 of the Garfield ARM
configs with `--l2-prefetcher triangel`.

## Summary of changes
- Add `"triangel": TriangelPrefetcher` to `L2_PREFETCHER_FACTORIES`,
  with its defaults (`cross_pages` on, 1 MiB history table).
- Checked on an 8 MB random pointer chase walked 5 times (SE): 1.94x
  faster than no L2 prefetcher with `--disable-l1d-prefetch`. With the
  L1D Stride+SMS prefetchers on, Triangel never became confident: their
  prefetches reach the L2 with the loop's PC but other addresses, which
  breaks the PC's pattern.

## Files changed
- `configs/garfield/arm/cache_hierarchy.py` — import `TriangelPrefetcher` and add the `triangel` entry; the pyupgrade hook also modernised two existing type annotations
