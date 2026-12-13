# mem-cache: Fix ISB stream training and prediction

- **Date:** 2026-12-13 13:21   ·   **Branch:** rbdev

## Goal
Fix correctness bugs in gem5's Irregular Stream Buffer that produced
near-zero useful prefetches or large volumes of bogus cross-stream
prefetches.

## Summary of changes
- Predict before training, so entering a learned stream from a new
  predecessor no longer erases the stream before it is used.
- Keep streams inside their structural chunk: no overflow into a
  neighboring chunk on training or prediction; a fresh chunk is started
  for an unassigned successor when the next slot is unavailable.
- No PS-AMC reference is held across a lookup that may evict it.
- Skip self-correlations; invalidate stale SP-AMC slots on reassignment;
  update AMC replacement state on prediction hits.
- Parameter checks use `fatal_if` so they survive `gem5.fast`.
- SPEC26 (Garfield ARM, 8192-entry AMC): geomean IPC -0.40% -> +0.12%
  vs no L2 prefetcher, DRAM reads +47.8% -> +1.6%.

## Files changed
- `src/mem/cache/prefetch/irregular_stream_buffer.hh` — declare `isSPMappingFree()` / `invalidateSPMapping()`, fix comment typo
- `src/mem/cache/prefetch/irregular_stream_buffer.cc` — reorder predict/train, chunk-bounded training and prediction, parameter checks, new SP-AMC helpers
