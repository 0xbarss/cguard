<div align="center">

# cguard

[![CI](https://github.com/0xbarss/cguard/actions/workflows/ci.yml/badge.svg)](https://github.com/0xbarss/cguard/actions/workflows/ci.yml)
[![Version](https://img.shields.io/badge/version-0.1.0-blue.svg)](CHANGELOG.md)
[![Language: C17](https://img.shields.io/badge/language-C17-orange.svg)]()
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![Platform: Linux x86-64](https://img.shields.io/badge/platform-Linux%20x86--64-lightgrey.svg)]()
[![Author: 0xbarss](https://img.shields.io/badge/author-0xbarss-black.svg)]()

**A production-oriented static analysis platform for ownership, memory safety, and lifetime analysis in existing C codebases.**

`cguard` analyzes C projects as written — no annotations, no rebuild, no code changes. It reconstructs pointer relationships, memory ownership, borrowing, and resource lifetimes from source, detects memory-management defects, tracks ownership across function boundaries, and explains its conclusions with explicit confidence tiers. Its promise is not that every C program can be proven safe; it is that the memory-management behavior it understands is analyzed systematically, the conclusions it reaches are explained, and what it cannot determine is stated clearly.

</div>

---

## Table of Contents

- [Why cguard?](#why-cguard)
- [Architecture & Design](#architecture--design)
- [Key Features](#key-features)
- [Repository Structure](#repository-structure)
- [Prerequisites & Installation](#prerequisites--installation)
- [Usage & Code Examples](#usage--code-examples)
- [CLI Reference](#cli-reference)
- [Testing & Quality Assurance](#testing--quality-assurance)
- [Troubleshooting & FAQ](#troubleshooting--faq)
- [Author & Contributions](#author--contributions)
- [License & Disclaimer](#license--disclaimer)

---

## Why cguard?

C's memory model gives every pointer the same freedom: allocate anywhere,
cast to anything, free once, reuse forever. Existing C codebases carry
decades of allocation and release patterns — ownership protocols written
in comments, cleanup chains held together by convention, resources that
outlive their creators through globals and callbacks — and the defects
hide exactly where the conventions are weakest.

The existing tooling landscape leaves a gap:

- **Compilers** check types, not resource lifetimes. A `free(p)` followed
  by `p[0] = 1` compiles cleanly.
- **Dynamic analyzers** (sanitizers) find defects only on executed paths;
  coverage-shaped bugs on cold paths go unseen.
- **Existing static analyzers** either require annotations and build-model
  integration, or report findings without explaining the ownership
  reasoning behind them.

`cguard` takes a different position: **automatic inference first**. It
reconstructs the ownership model from the code as written — modeled
allocation and release primitives, ownership transfer sites, escape
mechanisms, interprocedural summaries — and reports findings with an
explicit confidence tier and the model assumptions each conclusion rests
on. Where the model cannot resolve a relationship, the result stays
uncertain instead of asserting an unjustified conclusion. The published
[soundness boundaries](docs/limitations.md) state exactly where that line
falls.

---

## Architecture & Design

```mermaid
flowchart TD
    SRC["Existing C Project"] --> DISC["Project Discovery"]
    DISC --> CFG["Compilation Configuration<br/>(compile_commands.json or defaults)"]
    CFG --> FE["Frontend Adapter<br/>(libclang)"]
    FE --> IR["Custom C17 Intermediate Representation"]
    IR --> CFGG["Control-Flow Graphs"]
    IR --> CALLG["Call Graph"]
    CFGG --> PT["Points-To Analysis<br/>(flow-sensitive, field-sensitive)"]
    CALLG --> PT
    PT --> ALIAS["Alias Analysis"]
    PT --> OWN["Ownership Inference<br/>(resource identities, transfers)"]
    OWN --> ESC["Escape Analysis"]
    OWN --> SUM["Interprocedural Summaries"]
    ESC --> SUM
    SUM --> LIFE["Lifetime Analysis"]
    SUM --> BORROW["Borrow Analysis"]
    SUM --> MS["Memory-Safety Detectors"]
    LIFE --> DIAG["Diagnostics<br/>(confidence tiers, categories)"]
    BORROW --> DIAG
    MS --> DIAG
    DIAG --> OUT["CLI / JSON / CI"]
```

The pipeline runs per translation unit: discovery resolves each unit's
compile configuration, the frontend parses it into a frontend-independent
IR, and the analysis layers build and solve that unit's model. Component
responsibilities, the data flow of one analysis, and the extension points
are documented in [docs/architecture.md](docs/architecture.md).

**Security model**: cguard treats analyzed projects as data, not as
trusted instructions. It parses source with libclang; it does not execute
analyzed code, does not run project build scripts, and keeps its
dependency surface minimal (libclang plus the C standard library).

---

## Key Features

| Domain | Capability |
| :--- | :--- |
| Memory safety | Use-after-free, double-free, memory leaks, invalid frees, use-after-invalidation (stale pointers after `realloc`). |
| Ownership | Automatic resource-identity inference, ownership-transfer tracking across returns, arguments, and assignments. |
| Interprocedural | Callee-first function summaries; escapes, releases, and unresolved calls linked into the module scan. |
| Policy analysis | Exclusive-borrow policy checking (overlapping accesses through different pointers), reported as an ownership-policy category. |
| Lifetime | Dangling references: returned pointers whose storage lifetime ends with the function. |
| Diagnostics | Seven stable finding identifiers, confidence tiers (`proven`/`high`/`potential`/`unknown`), per-kind model-assumption clauses, and suggested corrections — all published in the [diagnostics reference](docs/diagnostics.md). |
| Output | Deterministic text summaries and a stable versioned JSON schema (`cguard.diagnostics` v1) for machine consumers. |
| Compatibility | C17 strict-mode and GNU-extension idioms covered by a zero-false-positive regression gate; see the [compatibility matrix](docs/limitations.md#compatibility-matrix). |
| Incremental | Per-translation-unit content-fingerprinted caching within a run (unchanged units skip re-analysis). |
| Engineering | C17, CMake, ASan/UBSan-clean test suite, pinned LLVM toolchain in CI, measured false-positive/false-negative rates. |

---

## Repository Structure

```text
cguard/
├── CMakeLists.txt          # build: cguard_core, cguard executable, test targets
├── .github/workflows/
│   └── ci.yml              # lint gates + Debug/Release/ASan-UBSan matrix (LLVM 23 pinned)
├── include/cguard/         # public headers (one per subsystem)
├── src/
│   ├── main.c              # executable entry
│   ├── cli/                # CLI: scan, explain, formatting, exit codes
│   ├── project/            # discovery, compilation database, incremental driver
│   ├── frontend/           # libclang adapter, AST extraction, IR lowering
│   ├── ir/                 # custom C17 intermediate representation
│   ├── cfg/                # control-flow graphs, call graph
│   ├── analysis/
│   │   ├── points_to/      # flow-sensitive points-to fixpoint
│   │   ├── alias/          # alias relationships
│   │   ├── dataflow/       # shared block-walk machinery
│   │   ├── ownership/      # resource identities, ownership inference
│   │   ├── escape/         # escape mechanisms
│   │   ├── interprocedural/# function summaries
│   │   ├── lifetime/       # dangling-reference detection
│   │   ├── borrow/         # exclusive-borrow policy
│   │   └── memory_safety/  # the defect detectors
│   ├── contracts/          # function-contract mechanism (explicit models)
│   ├── config/             # configuration layer
│   └── diagnostics/        # findings vocabulary, renderers, knowledge base
├── tests/
│   ├── unit/               # per-subsystem unit tests
│   ├── regression/         # full-pipeline suites + quality harness (QUALITY.md)
│   ├── integration/        # frontend evaluation over fixture projects
│   ├── fixtures/           # test inputs
│   └── benchmarks/         # performance + real-project benchmarks (RESULTS.md)
└── docs/
    ├── architecture.md     # pipeline, components, extension points
    ├── limitations.md      # soundness boundaries, compatibility matrix
    └── diagnostics.md      # finding IDs, schemas, exit codes
```

---

## Prerequisites & Installation

| Requirement | Version | Notes |
| :--- | :--- | :--- |
| C compiler | C17-capable (clang 23 validated) | The toolchain CI pins is clang/LLVM 23 from apt.llvm.org. |
| libclang | development headers + library | `libclang-23-dev` (Debian/Ubuntu) or your distribution's equivalent. |
| CMake | ≥ 3.20 | |
| ninja | optional | Any CMake generator works. |

```bash
# Debian/Ubuntu (matches the CI toolchain)
sudo apt-get install -y cmake ninja-build clang libclang-dev

git clone https://github.com/0xbarss/cguard.git
cd cguard
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
```

The configure step fails fast with a clear message when libclang is
missing. The resulting executable is `build/cguard`.

For the development configuration (sanitizers and warnings-as-errors):

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug \
    -DCGUARD_ENABLE_SANITIZERS=ON -DCGUARD_WARNINGS_AS_ERRORS=ON
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure
```

---

## Usage & Code Examples

### Scan a project

```console
$ cguard scan /path/to/project
src/parser.c:41: Error: CGRD-USE-AFTER-FREE: a pointer may reference the resource after its release (expression 'node') (in 'parse_message')
src/server.c:87: Warning: CGRD-MEMORY-LEAK: the resource may still be allocated when the function ends (expression 'session') (in 'handle_request')
cguard: 2 findings (1 error, 1 warning, 0 notes)
```

Findings are the output, not an error: a successful scan exits `0`
regardless of findings. A unit that cannot be analyzed is reported on
stderr and skipped; an incomplete analysis exits with an error.

### Machine-readable output

```console
$ cguard scan --format json /path/to/project
```

The JSON document follows the stable versioned schema
(`cguard.diagnostics` v1): tool identity, per-severity totals, and one
record per finding with machine tokens for severity, confidence, and
category — see the [diagnostics reference](docs/diagnostics.md#json-stable-versioned-schema).
Identical input produces byte-identical output.

### Explain a finding identifier

```console
$ cguard explain CGRD-USE-AFTER-FREE
CGRD-USE-AFTER-FREE

A pointer may reference a resource after its release. The release
invalidates the allocation; a later access through the pointer reads or
writes storage that is no longer alive.

Suggested correction:
    Avoid accessing the resource after release.
```

### Use a compilation database

```console
$ cguard scan --compile-commands build/compile_commands.json /path/to/project
```

cguard reads the recorded compile arguments, include directories, and
definitions per unit; without a database it falls back to a default
`cc -std=c17` argument set per unit.

---

## CLI Reference

```text
Usage:
  cguard [scan] [options] <path>
  cguard explain <finding-id>
  cguard --help | -h
  cguard --version | -V
```

| Flag | Meaning |
| :--- | :--- |
| `scan` (default) | Analyze the project at `<path>` and print the findings. |
| `<path>` | Project root to scan (positional, required). |
| `--compile-commands <path>` | `compile_commands.json` or its directory. |
| `--format <text\|json>` | Findings output format (default `text`); both `--format json` and `--format=json` are accepted; an unknown value is a usage error. |
| `explain <finding-id>` | Print the knowledge-base entry for a finding identifier; an unknown identifier is a usage error listing the known ones. |
| `-h`, `--help` | Show help. |
| `-V`, `--version` | Show version. |

### Exit codes

| Code | Meaning |
| :--- | :--- |
| `0` (`OK`) | Analysis completed — findings are output, not an error. |
| `1` (`ERROR`) | Analysis failed or was incomplete. |
| `2` (`USAGE`) | Usage error. |

### Finding identifiers

| ID | Category |
| :--- | :--- |
| `CGRD-USE-AFTER-FREE` | Native memory safety |
| `CGRD-DOUBLE-FREE` | Native memory safety |
| `CGRD-MEMORY-LEAK` | Native memory safety |
| `CGRD-INVALID-FREE` | Native memory safety |
| `CGRD-USE-AFTER-INVALIDATION` | Native memory safety |
| `CGRD-CONFLICTING-BORROW` | Ownership policy |
| `CGRD-DANGLING-REFERENCE` | Native lifetime |

Each identifier's full description and suggested correction:
[docs/diagnostics.md](docs/diagnostics.md#finding-identifiers).

---

## Testing & Quality Assurance

The test suite runs under CTest (36 targets: unit, regression,
integration, benchmark):

```bash
ctest --test-dir build --output-on-failure
```

- **Unit tests** pin each subsystem's behavior (IR, CFG, points-to,
  ownership, summaries, diagnostics, CLI, incremental cache).
- **Regression suites** run the full pipeline over fixture corpora and
  pin finding identities (function, kind, confidence, line); the clean
  fixtures are a zero-false-positive gate.
- **Quality harness** pins the aggregate false-positive/false-negative
  counts over the fixture corpus and prints the measured rates. The
  recorded rates: **false-positive rate 0.0%** (clean-side fixtures, zero
  findings on valid code) and **false-negative rate 0.0%** (all expected
  findings on the buggy-side corpus detected), measured under the
  production pipeline — methodology and provenance in
  [`tests/regression/QUALITY.md`](tests/regression/QUALITY.md).
- **Benchmarks** measure cold/warm incremental analysis and run over a
  real-world C corpus when one is provided
  (`CGUARD_REAL_PROJECT_DIR=<project-root>`; the benchmark skips cleanly
  otherwise) — recorded numbers in
  [`tests/benchmarks/RESULTS.md`](tests/benchmarks/RESULTS.md).
- **CI** (`.github/workflows/ci.yml`) enforces `clang-format` and
  `clang-tidy` (warnings as errors) over the whole tree plus Debug,
  Release, and Debug+ASan/UBSan build-test configurations on a pinned
  LLVM 23 toolchain.

Regression fixtures compile warning-free under plain clang
(`clang -std=c17 -Wall -Wextra`), so the compatibility gate is honest
about the code it measures.

---

## Troubleshooting & FAQ

1. **`libclang not found` at configure time.**
   Install the libclang development package (`libclang-dev` on
   Debian/Ubuntu, or `llvm-23`/`libclang-23-dev` from apt.llvm.org to
   match the CI toolchain) and re-run `cmake`. The configure step prints
   the paths it searched.

2. **Findings differ from what I expected on a large project.**
   Check the analysis boundary first: the model covers the constructs in
   the [published soundness boundaries](docs/limitations.md) — global
   initializers, unresolved function pointers, cross-TU resource flow,
   and custom allocators are documented limits. Where the model cannot
   resolve a relationship, results stay uncertain rather than asserting a
   conclusion.

3. **A valid program produces a finding (false positive).**
   The clean-side regression corpus is a zero-false-positive gate; a
   finding on valid code is a bug. Report it with the reproducing source
   and the `cguard --version` output — the corpus gates exist so fixes
   cannot silently regress.

4. **The scan reports a unit could not be analyzed.**
   Partial failures are reported on stderr and the affected unit is
   skipped; an incomplete analysis exits `1`. Verify the unit's compile
   arguments (provide `--compile-commands` if the project needs them) and
   that libclang can parse the unit standalone.

5. **JSON output and the text output disagree.**
   They cannot: both render the same finding records, and the JSON
   renderer is pinned for determinism (byte-identical output for identical
   input). If they appear to disagree, check that both runs used the same
   input and options.

6. **Can I gate CI on findings?**
   Yes — parse the JSON output (`--format json`) and gate on the findings
   themselves; the exit code signals analysis completion, not the absence
   of findings (a successful scan exits `0` regardless). See the
   [diagnostics reference](docs/diagnostics.md#exit-codes).

7. **Does cguard execute or build the code it analyzes?**
   No. It parses source with libclang; it does not run project build
   scripts, does not execute analyzed code, and treats the project as
   data.

---

## Author & Contributions

Created and maintained by [0xbarss](https://github.com/0xbarss).

Contributions are welcome — see [CONTRIBUTING.md](CONTRIBUTING.md) for
the build, test, and review workflow. Report issues at
[github.com/0xbarss/cguard/issues](https://github.com/0xbarss/cguard/issues).

---

## License & Disclaimer

Licensed under the [MIT License](LICENSE).

`cguard` is a static analysis tool with published soundness boundaries
([docs/limitations.md](docs/limitations.md)): it reports what the model can
conclude, with explicit confidence tiers, and states what it cannot
determine. Clean output is not a proof of correctness — the analysis
covers the documented supported subset, and conclusions carry the stated
assumptions. Use it as one signal in your engineering process, not as the
last word on program behavior.