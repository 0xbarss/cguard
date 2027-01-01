# Contributing to cguard

Thanks for your interest in improving cguard. This document describes the
engineering workflow: how to build, test, and lint the project, the code
style rules, and how changes are reviewed.

## Ground rules

- **C17 only.** The implementation language is C17; C++ must not be used.
- **snake_case everywhere**: functions, variables, struct fields, and
  `.c`/`.h` filenames; `typedef`'d structs and enums carry the `_t` suffix;
  macros and enum variants are `SCREAMING_SNAKE_CASE` with a module
  prefix.
- **Self-contained comments.** Code comments explain the code, not the
  project's planning history — no references to internal phases, task
  lists, or planning documents.
- **No silent degradation.** Return values are checked or explicitly
  ignored; unsupported constructs degrade conservatively, and the
  conservative behavior is stated where it lives.

## Development setup

Requirements: a C17-capable compiler (clang 23 is the validated
toolchain), libclang development headers and library, CMake ≥ 3.20.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug \
    -DCGUARD_ENABLE_SANITIZERS=ON -DCGUARD_WARNINGS_AS_ERRORS=ON
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure
```

The sanitizer + warnings-as-errors configuration is the development
standard: a change is not done until the full suite passes in it.

## Definition of done

A change is complete when, in order:

1. The implementation is in place, with the layer boundaries respected
   (the analysis layers consume the IR and the solution; the diagnostics
   layer renders records; the CLI wires the surface).
2. Tests cover the change: unit tests for the subsystem, a regression pin
   where the behavior is user-visible, and a quality-harness count update
   when fixture expectations shift.
3. `clang-format --dry-run --Werror` passes over the tree, and
   `clang-tidy --warnings-as-errors='*'` passes over the touched files.
4. A fresh out-of-tree configure and build succeed with zero warnings.
5. The full test suite passes (`ctest`).
6. The diff is reviewed for scope: no unrelated changes, no dead code, no
   duplicated constants.

## Style and lint

- Formatting is `clang-format` (LLVM base, 4-space indent, 100-column
  limit, attached braces, right pointer alignment) — the checked-in
  `.clang-format` is authoritative. Run:

  ```bash
  git ls-files '*.c' '*.h' | xargs clang-format --dry-run --Werror
  ```

- Static analysis is `clang-tidy` with the checked-in `.clang-tidy`
  configuration (bugprone, clang-analyzer, misc, performance, portability,
  and readability checks):

  ```bash
  cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
  git ls-files '*.c' '*.h' | grep -vE '(^|/)fixtures/' | \
      xargs clang-tidy -p build --warnings-as-errors='*'
  ```

- Test fixtures must compile warning-free under plain clang
  (`clang -std=c17 -Wall -Wextra -c fixture.c`); a fixture that intentionally
  demonstrates a defect may carry the compiler warning that demonstrates
  it, and the runner gates that allowance explicitly.

## Testing conventions

- Unit tests live in `tests/unit/`, one file per subsystem.
- Regression suites live in `tests/regression/` and pin finding
  *identities* (function, kind, confidence, line); the clean fixtures are a
  zero-false-positive gate. When a fixture's line numbers shift, recount
  the pins from the fixture text.
- The quality harness (`tests/regression/test_quality_regression.c`) pins
  aggregate counts; update the table there and in
  `tests/regression/QUALITY.md` together.
- Test bodies must not leak under ASan: no early return between an
  allocation and its free (use status flags and a single cleanup path).
- Determinism is a contract: the JSON renderer and the text renderer are
  pinned for byte-identical output on identical input.

## Commits and pull requests

- Single-line Conventional Commit messages (`feat:`, `fix:`, `refactor:`,
  `test:`, `docs:`, `style:`, `build:`, `ci:`, `chore:`), at most 72
  characters, no body.
- One logical change per commit; keep the tree green at every commit.
- Pull requests are reviewed against the definition of done above. A change
  to the analysis behavior must state which regression pins moved and why;
  a change to the published surface (finding IDs, JSON schema, exit codes)
  is a compatibility event and must update `docs/diagnostics.md` with it.

## Reporting issues

Open an issue at
[github.com/0xbarss/cguard/issues](https://github.com/0xbarss/cguard/issues).
For a false positive, include the smallest reproducing source, the
`cguard --version` output, and the finding identifier; for a false
negative, include the expected finding. The clean-corpus gate exists so
false-positive fixes cannot silently regress.