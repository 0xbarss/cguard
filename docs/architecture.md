# Architecture

CGuard is a standalone, C17-implemented static analysis platform for
existing C codebases. It reconstructs memory ownership, pointer aliasing,
borrowing, and resource lifetimes from source, and reports what it can
conclude with explicit confidence tiers — and what it cannot determine.

This document describes the pipeline topology, the component boundaries,
and the extension points. The implementation language is C17; the build
system is CMake; the frontend is libclang.

## Pipeline topology

```text
                  EXISTING C PROJECT
                          |
                          v
                 PROJECT DISCOVERY
                          |
                          v
                COMPILATION CONFIGURATION
                          |
                          v
                  FRONTEND ADAPTER
                          |
                          v
                 LANGUAGE REPRESENTATION
                          |
                          v
                  CUSTOM INTERNAL IR
                          |
             +------------+------------+
             |                         |
             v                         v
       CONTROL-FLOW GRAPH          CALL GRAPH
             |                         |
             +------------+------------+
                          |
                          v
                PROGRAM ANALYSIS LAYER
                          |
          +---------------+----------------+
          |               |                |
          v               v                v
     POINTS-TO         ALIAS           ESCAPE
     ANALYSIS          ANALYSIS        ANALYSIS
          |               |                |
          +---------------+----------------+
                          |
                          v
                 OWNERSHIP INFERENCE
                          |
                          v
                 INTERPROCEDURAL
                       SUMMARIES
                          |
                          v
                  LIFETIME ANALYSIS
                          |
                          v
                  BORROW ANALYSIS
                          |
                          v
                MEMORY SAFETY CHECKING
                          |
                          v
                 DIAGNOSTICS
                          |
                          v
                 CLI / JSON / CI
```

The analysis runs per translation unit: discovery resolves each unit's
compile configuration, the frontend parses it into the custom IR, and the
analysis layers build and solve that unit's model. The incremental driver
caches per-unit results keyed on a content fingerprint of the compile
arguments, source, and transitive include closure, so unchanged units skip
re-analysis within a run.

## Component responsibilities

### Project layer (`src/project/`)

- **Discovery** (`project.c`): identifies source files and headers under a
  project root, builds the translation-unit list, and resolves per-unit
  compile arguments (from a `compile_commands.json` when present, otherwise
  a default argument set).
- **Compilation database** (`compile_commands.c`): parses the compilation
  database and maps units to their recorded compile arguments, include
  directories, and definitions.
- **Incremental driver** (`incremental.c`): content-fingerprinted per-unit
  cache (FNV-1a over compile arguments, working directory, source bytes,
  and each transitive include's path and contents) with deep-copied
  self-contained findings; cache hits skip libclang entirely. Every
  fingerprint failure mode fails conservatively toward re-analysis.

### Frontend (`src/frontend/`)

- **Frontend adapter** (`frontend.c`, `frontend_common.c`): drives libclang
  over each unit with its recorded compile arguments, injecting the clang
  resource directory; collects diagnostics and the AST.
- **AST extraction** (`ast_extract.c`, `ast.c`): lowers the clang AST into
  the frontend representation — declarations, statements, expressions,
  types, source locations.
- **IR lowering** (`ir_lower.c`): maps the frontend representation onto
  the custom intermediate representation. Constructs the lowering does not
  model lower to unknown expressions rather than inventing facts.

### Internal representation (`src/ir/`)

The IR is frontend-independent: typed expressions (literals, variable
references, dereferences, address-of, casts, unary/binary operations,
calls), statements (declarations, assignments, control flow, returns),
types, and source locations. The analysis layers consume the IR only; the
frontend can be swapped without touching analysis.

### Control flow (`src/cfg/`)

- **CFG** (`cfg.c`): per-function basic blocks, branches, loops, and the
  block-join structure the flow analyses iterate over.
- **Call graph** (`callgraph.c`): module-wide direct-call edges plus
  function-pointer call sites recorded as unresolved edges.

### Analysis engines (`src/analysis/`)

- **Points-to** (`points_to/`): flow-sensitive may-alias points-to over
  abstract memory objects (heap allocations, locals, parameters, fields,
  globals) with a worklist fixpoint; struct-field sensitivity one level
  deep; casts resolved through transparent implicit conversions.
- **Alias** (`alias/`): alias relationships derived from the points-to
  state (may/must/none), consumed by the detectors.
- **Dataflow** (`dataflow/`): the block-walk and state-merge machinery the
  flow analyses share.
- **Ownership** (`ownership/`): resource identity (allocation sites get
  abstract resource IDs), modeled alloc/release/replacement primitives,
  and ownership inference over transfer sites with explicit ambiguity
  handling.
- **Escape** (`escape/`): escape mechanisms (global store, field store,
  callback registration, thread spawn, return) that unlink the
  function-exit leak analysis for resources that legitimately outlive it.
- **Interprocedural summaries** (`interprocedural/`): per-function
  summaries (escapes, releases, returns, unresolved calls) computed
  callee-first and linked into the module scan; unmodeled callees keep
  explicit call-site uncertainty.
- **Lifetime** (`lifetime/`): dangling-reference detection — returned
  pointers whose storage lifetime ends with the returned-from function.
- **Borrow** (`borrow/`): the exclusive-borrow policy — overlapping
  accesses of one resource through different pointers are policy
  violations (a CGuard category, not necessarily native C defects).
- **Memory safety** (`memory_safety/`): the detectors — use-after-free,
  double-free, memory leaks, invalid frees, use-after-invalidation,
  consuming the points-to state, ownership facts, and summaries.

### Contracts (`src/contracts/`, `src/diagnostics/contract_validation.c`)

The function-contract mechanism lets a project declare what an unmodeled
call does to the resources flowing through its parameters and return
(ownership transfer, allocation behavior, release behavior). Validation
checks declarations against the IR. This is the explicit-model path for
custom allocators and external boundaries.

### Diagnostics (`src/diagnostics/`)

The finding vocabulary (kind, severity, confidence, category), the finding
records and reports, explanations generated from analysis facts (never
hardcoded templates), the versioned JSON findings schema, the text summary
renderer, and the finding-identifier knowledge base backing `explain`. See
[diagnostics.md](diagnostics.md) for the published surface.

### CLI (`src/cli/`, `src/main.c`)

The command-line surface: `scan` (discovery plus per-unit incremental
analysis, text or JSON findings output), `explain` (knowledge-base
lookup), help and version. Exit codes: `0` OK, `1` error, `2` usage.

## Data flow of one analysis

1. Discovery resolves the unit list and per-unit compile arguments.
2. The frontend parses the unit; IR lowering produces the module IR.
3. CFG and call-graph construction give each function its block structure
   and the module its call edges.
4. The points-to fixpoint solves may-alias facts; alias relationships are
   derived.
5. The resource model assigns identities to modeled allocation sites;
   ownership inference walks transfer sites.
6. Escape analysis records the mechanisms that unlink function-exit leaks.
7. Interprocedural summaries are computed callee-first and linked.
8. Lifetime, borrow, and memory-safety analyses consume the solution and
   emit findings with confidence tiers and categories.
9. The diagnostics layer renders the findings (text or the versioned JSON
   schema) or caches lean identity records for the incremental driver.

## Extension points

- **New detectors**: consume the points-to state, ownership facts, and
  summaries through the detector context; emit findings through the
  diagnostics vocabulary. The memory-safety detector set shows the pattern.
- **New escape mechanisms**: the escape mechanism enum and the escape
  analysis record additional unlinking reasons (thread spawn is one).
- **Contracts**: declare resource behavior of unmodeled calls without
  touching the engines.
- **Frontend swap**: the IR is frontend-independent; a different parser
  only needs to lower into the IR.
- **Output formats**: the diagnostics layer renders records; new renderers
  consume `cg_diag_record_t` without touching analysis.

## Build and test layout

- `CMakeLists.txt`: the `cguard_core` static library, the `cguard`
  executable, and the test targets (unit, regression, integration,
  benchmark) under `BUILD_TESTING`.
- `tests/unit/`: per-subsystem unit tests.
- `tests/regression/`: full-pipeline regression suites with pinned
  finding identities and the aggregate quality harness.
- `tests/integration/`: frontend evaluation over fixture projects.
- `tests/benchmarks/`: performance and real-project benchmarks (the
  real-project benchmark skips cleanly without a corpus path).
- CI: `.github/workflows/ci.yml` — format and tidy gates plus Debug,
  Release, and ASan/UBSan build-test configurations on a pinned LLVM 23
  toolchain.