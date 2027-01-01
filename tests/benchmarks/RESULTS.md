# Real-Project Benchmark Results

Recorded run of `cguard_bench_real_project_test` (the incremental analysis
driver over a real-world C corpus). Reproduce with:

```sh
CGUARD_REAL_PROJECT_DIR=<path-to-a-C-project-root> ./build/cguard_bench_real_project_test
```

The corpus root must contain a `src/` directory; the benchmark copies `src/`
and `include/` into a temp dir (the original corpus is never modified) and
runs the cold / determinism / warm / modified scenarios on the copy. Without
the environment variable the test prints a skip note and passes.

## Provenance (recorded per the testing-strategy requirements)

| Field | Value |
| :--- | :--- |
| Date | 2027-01-01 |
| Corpus | modlet — an allocation-free Modbus RTU/TCP library (MIT License, (c) 2026 0xbarss) |
| Corpus revision | `dba40eacb4dd13a2445ad4877dced40c10768159` (v0.3.0-1-gdba40ea) |
| Corpus scope | `src/` — 18 C files, 5068 lines. `tests/` was excluded: it requires the external Unity test framework, which is not vendored in the corpus tree. |
| CGuard version | 0.1.0 |
| Analysis settings | Incremental driver, per-TU modules, default compile args `cc -std=c17 -Iinclude -Isrc`, NULL contract registry, NULL config fingerprint |
| Release build | CMake `Release`, clang 23, x86-64 Linux |
| Suite build | CMake `Debug` + `-DCGUARD_ENABLE_SANITIZERS=ON -DCGUARD_WARNINGS_AS_ERRORS=ON` (the ctest configuration) |

## Recorded numbers

### Release build (representative performance)

| Scenario | Total | Parse | Lower | CFG | Points-to | Resources | Ownership | Summaries | Scan |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| Cold (18 units, fresh cache) | 133.5 ms | 124.3 ms | 3.7 ms | 0.28 ms | 3.2 ms | 0.008 ms | 0.06 ms | 1.6 ms | 0.39 ms |
| Warm (same cache, no changes) | 5.7 ms | — | — | — | — | — | — | — | — |
| Modified (one source touched: 1 miss + 17 hits) | 15.0 ms | 7.1 ms | 0.9 ms | 0.03 ms | 1.5 ms | 0.001 ms | 0.008 ms | 0.18 ms | 0.04 ms |

Warm-run speedup vs the cold run: **23.4x** (18/18 units served from cache).
The modified run re-analyzes exactly the touched unit; the other 17 are
fingerprint hits.

### Debug + ASan/UBSan build (the ctest configuration)

| Scenario | Total | Parse | Lower | CFG | Points-to | Summaries |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| Cold | ~270 ms | ~215 ms | ~20 ms | ~1.7 ms | ~21 ms | ~9.5 ms |
| Warm | ~19 ms | — | — | — | — | — |
| Modified | ~55 ms | ~21 ms | ~7 ms | ~0.25 ms | ~6.5 ms | ~1.4 ms |

Warm-run speedup: ~12–15x. Sanitizer overhead inflates both runs; the ratio
is the stable signal.

## Findings

`findings=0` on this corpus: modlet's core is allocation-free (no modeled
heap allocations), so the memory-safety detectors have no resources to
report. The benchmark therefore pins structural behavior — determinism
(identical findings across fresh runs), warm/cold identity, and the exact
invalidation counts — rather than a non-zero finding count. The correctness
of findings themselves is pinned by the regression suites on purpose-built
fixtures.

## Reading the numbers

- Frontend parsing dominates the cold run (93% in Release): the incremental
  layer's value is skipping it — the warm run is pure fingerprint checking
  (source + include-closure content hashes), and the modified run pays the
  parse cost for exactly one unit.
- The analysis phases (points-to, resources, ownership, summaries, scan)
  together are ~7% of the cold run at this corpus scale; no solver hot path
  dominated the measurement, so no solver optimization was applied on the
  strength of this baseline.
- Timings are measured, not gated (the benchmark doctrine): the asserted
  properties are the invalidation counts and finding identity, never wall
  clock.
