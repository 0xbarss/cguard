# Changelog

All notable changes to `cguard` are documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/),
and the project adheres to [Semantic Versioning](https://semver.org/).

## [Unreleased]

## [0.1.0] - 2027-01-01

First release candidate: a C17 static analysis platform for ownership,
memory safety, and lifetime analysis in existing C codebases.

### Added

- C17 static analysis pipeline: libclang frontend, custom intermediate
  representation, per-function control-flow graphs, and a module-wide call
  graph.
- Flow-sensitive, field-sensitive points-to analysis with alias
  relationship derivation.
- Resource-identity modeling (malloc/calloc/realloc allocation sites,
  free releases, realloc replacement) with ownership-transfer inference.
- Escape analysis (global, field, callback, thread-spawn, return
  mechanisms) unlinking the function-exit leak analysis.
- Interprocedural function summaries computed callee-first and linked into
  the module scan.
- Memory-safety detectors: use-after-free, double-free, memory leaks,
  invalid frees, and use-after-invalidation (stale pointers after
  replacement).
- Lifetime analysis (dangling references: returned local/parameter
  storage) and exclusive-borrow policy checking.
- Function-contract mechanism for declaring the resource behavior of
  unmodeled calls.
- CLI: `scan` (project discovery, per-unit analysis, partial-failure
  handling), `explain` (finding-identifier knowledge base), `--format
  text|json`, `--compile-commands`, help and version; exit codes 0/1/2.
- Stable versioned JSON findings schema (`cguard.diagnostics` v1):
  deterministic, fully escaped, defensive rendering, tool identity and
  per-severity totals.
- Seven stable finding identifiers with published descriptions and
  suggested corrections; confidence tiers with self-explaining glosses;
  per-kind model-assumption clauses.
- Per-translation-unit incremental analysis cache (content fingerprints
  over compile arguments, source, and transitive include closure) with
  dependency-driven invalidation.
- Test suite (36 CTest targets): unit, regression (identity pins plus a
  zero-false-positive clean-corpus gate), integration, and benchmarks;
  recorded false-positive rate 0.0% and false-negative rate 0.0% on the
  fixture corpus (`tests/regression/QUALITY.md`).
- C17/GNU compatibility idiom battery as a regression gate; real-project
  benchmark harness (`CGUARD_REAL_PROJECT_DIR`).
- CI: clang-format and clang-tidy gates plus Debug, Release, and
  Debug+ASan/UBSan build-test configurations on a pinned LLVM 23
  toolchain.
- Published documentation: architecture, soundness boundaries and
  compatibility matrix, and the diagnostics reference.