# mem-cache: Add the Triangel prefetcher

- **Date:** 2026-12-17 14:08   ·   **Branch:** triangel

## Goal
Add Triangel (Ainsworth and Mukhanov, ISCA 2024), a temporal L2
prefetcher, as a standalone component, ported from the authors' gem5
artifact (SamAinsworth/gem5-triangel, commit bd4a8fe) with its default
configuration.

## Summary of changes
- `Triangel` derives from `Queued`. Per load PC it keeps the last
  blocks it missed on (512-entry training unit), stores pairs (block,
  next block) in a history table, and prefetches along them.
- A history sampler (512) and a second-chance sampler (64) rate per PC
  reuse and pattern confidence; only confident PCs store and prefetch.
  Lookahead stores pairs two blocks apart for very regular PCs, and high
  pattern confidence prefetches up to 4 deep. A 256-entry reuse buffer
  keeps recent table reads.
- The history table has a fixed size, 196,608 entries (12 per 64-byte
  line, 1 MiB), with the artifact's indexing and RRIP replacement. The
  artifact's partition of the last-level cache and its set duellers,
  which resize the table, are not modelled: there is no L3 on this
  branch.
- Each table read in a chain costs `metadata_latency` (25) cycles: the
  prefetch waits for it through `Queued::issueDelay`, and the delay is
  also its queue priority, as in the artifact.
- The second-chance sampler places an entry in the set of the successor
  it is tagged with (the artifact used the set of the block just
  accessed, so lookups rarely found it); `second_chance_set_by_access`
  reproduces the artifact.
- Needs `cross_pages` (on by default): its targets are physical
  addresses learnt from earlier misses.

## Files changed
- `src/mem/cache/prefetch/triangel.hh` — the prefetcher, its history table, indexing and samplers
- `src/mem/cache/prefetch/triangel.cc` — training, confidence updates, table access and prefetch chains
- `src/mem/cache/prefetch/Prefetcher.py` — `TriangelHistoryIndexing` and `TriangelPrefetcher` with the artifact's defaults
- `src/mem/cache/prefetch/SConscript` — register the two SimObjects and `triangel.cc`
