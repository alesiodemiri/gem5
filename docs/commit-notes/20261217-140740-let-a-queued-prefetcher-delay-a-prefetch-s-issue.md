# mem-cache: Let a queued prefetcher delay a prefetch's issue

- **Date:** 2026-12-17 14:07   ·   **Branch:** triangel

## Goal
Let a queued prefetcher model the time it takes to read its own
metadata before a prefetch can go out, as the Triangel prefetcher needs
for each read of its history table in a prefetch chain.

## Summary of changes
- New virtual `Queued::issueDelay(pf_addr)`, 0 by default: extra cycles
  a prefetch waits on top of `latency`.
- `Queued::insert` adds it to the ready time of a prefetch whose
  physical address is known. Prefetches that wait for a translation do
  not get it (the delay belongs to the access that made them).
- No behaviour change for prefetchers that do not override it.

## Files changed
- `src/mem/cache/prefetch/queued.cc` — add `issueDelay()` to the ready time in `insert()`
- `src/mem/cache/prefetch/queued.hh` — declare the virtual `issueDelay()` hook, 0 by default
