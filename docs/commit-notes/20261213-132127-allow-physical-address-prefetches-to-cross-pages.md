# mem-cache: Allow physical-address prefetches to cross pages

- **Date:** 2026-12-13 13:21   ·   **Branch:** rbdev

## Goal
Let physical-address temporal prefetchers (ISB now, Triangel later) issue
predicted addresses on other 4 KiB pages without an MMU translation.

## Summary of changes
- New opt-in `BasePrefetcher.cross_pages` (default `False`); with it,
  `Queued` uses the target PA directly for cross-page candidates.
- Guards: fatal with `use_virtual_addresses` or a registered MMU;
  cross-page targets outside memory are dropped in `notify()` before
  counting/throttling, and again in `insert()` for direct callers.
- No behavior change for prefetchers that keep `cross_pages=False`.

## Files changed
- `src/mem/cache/prefetch/Prefetcher.py` — add `cross_pages` parameter to `BasePrefetcher`
- `src/mem/cache/prefetch/base.hh` — add `crossPages` member
- `src/mem/cache/prefetch/base.cc` — initialize `crossPages`; reject it with virtual addresses or a registered MMU
- `src/mem/cache/prefetch/queued.cc` — allow cross-page PA candidates, drop non-memory targets, fix comment typo
