# Diagnostic Quality Measurement

Recorded false-positive and false-negative measurement over the regression
fixture corpus. Reproduce with:

```sh
./build/cguard_regression_quality_test
```

(the ctest target `cguard_regression_quality_test`; the per-fixture lines
below are its output).

## Provenance

| Field | Value |
| :--- | :--- |
| Date | 2027-01-01 |
| CGuard version | 0.1.0 |
| Pipeline | The production pipeline: frontend parse (`cc -std=c17`) → IR lowering → per-function CFGs → flow-sensitive points-to → resource model → ownership inference → function summaries → memory-safety scan with the summaries linked (the scan the incremental analysis driver ships) |
| Build | CMake `Debug` + `-DCGUARD_ENABLE_SANITIZERS=ON -DCGUARD_WARNINGS_AS_ERRORS=ON`, clang 23, x86-64 Linux |
| Fixtures | `tests/regression/fixtures/` — 15 fixtures (8 clean-side, 7 buggy-side); the clean fixtures must parse warning-free, the buggy fixtures only without errors |

## Recorded rates

| Corpus | Fixtures | Measurement | Rate |
| :--- | :--- | :--- | :--- |
| False positives | 8 clean-side fixtures | 0 findings on valid code | **0.0%** |
| False negatives | 7 buggy-side fixtures | 19/19 expected findings detected, 0 missed | **0.0%** |

The clean-side corpus: `ms_clean.c`, `borrows_clean.c`, `contracts_clean.c`,
`escapes_clean.c`, `escapes_thread.c`, `ip_clean.c`, `lifetimes_clean.c`,
`compat_clean.c` — the designated valid programs of every regression suite
plus the C17/GNU compatibility idiom battery (designated initializers,
compound literals, union type punning, goto cleanup chains, ternaries,
statement expressions, case ranges, `__typeof__`, fallthrough, flexible
array members, VLAs, bitfields, and the replacement-idiom false-positive
gates). A finding on any of them is a false positive.

The buggy-side corpus and its expected counts under the production scan:
`ms_buggy.c` 9, `escapes_buggy.c` 1, `ip_buggy.c` 5, `compat_buggy.c` 4;
`borrows_buggy.c`, `contracts_buggy.c`, `lifetimes_buggy.c` carry 0 (their
defect classes belong to other scanners — see the coverage map).

## Methodology

- The harness runs the production pipeline over every fixture and compares
  the finding count against the table above; the per-suite regression tests
  pin finding *identity* (function, kind, confidence, line), this harness
  pins the *aggregate* counts and prints the rates.
- False positives: findings on clean-side fixtures. The gate is zero —
  reducing false positives is a release criterion.
- False negatives: expected findings on buggy-side fixtures that the scan
  does not produce. The counts are regression baselines: an engine change
  that shifts any count fails the harness.
- The measurement covers the memory-safety detectors under the production
  (summaries-linked) scan. The plain (unsummaries) scan reports more on the
  escape/interprocedural fixtures by design — the fixtures' own headers
  document that the summaries suppress those findings (escape and adoption
  unlink the function-exit leak); the plain-scan counts on those fixtures
  are raw-lens values, not production behavior.

## Per-scanner coverage map

The corpus spans several analysis subsystems; each defect class is measured
by its designated suite (the quality harness measures the memory-safety
class under the production scan):

| Defect class | Suite | Scan |
| :--- | :--- | :--- |
| Use-after-free, double-free, leak, invalid free, stale-after-replacement | `regression_memory_safety`, `regression_compat` | memory-safety (production) |
| Ownership-policy violations (conflicting borrows) | `regression_borrow` | borrow |
| Contract violations | `regression_contracts` | contract validation |
| Lifetime / NLL conflicts, dangling references | `regression_lifetime` | lifetime |
| Escape mechanisms (global/field/callback/thread) | `regression_escapes` | escape |
| Function summaries | `regression_summaries` | summaries |
| Incremental identity / invalidation | `regression_incremental` | incremental driver |

## Known measurement boundaries

- **Unknown expressions carry no facts.** An allocation hidden in an
  unlowered expression shape (e.g., a ternary's branch result
  `p = c ? malloc(4) : 0`) is not tracked: a leak through it is not
  reported (a false negative the suite does not count, because the fixture
  corpus pins detected defects, not every conceivable one). The engine
  degrades silently there — no limitation finding is emitted.
- **Releases through unresolvable expressions** (e.g., `free(*pp)`) carry
  no discriminable identity for the cross-block replaced-release check and
  do not fire (the same stance the cross-block stale-use check takes).
- **Re-pointing edges.** A pointer re-assigned from a stale alias after a
  replacement (`p = q` after `p = realloc(p, ...)`) can hide a replaced
  release from the cross-block check (the merged state adopts the
  successor's identity); reassignment-kill modeling remains future work.
- The rates are fixture-corpus measurements, not a claim about arbitrary
  real-world code; the real-project benchmark (`tests/benchmarks/`) covers
  real code structurally.