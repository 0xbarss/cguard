# Soundness Boundaries and Technical Limitations

This document states what CGuard's analysis does and does not cover. It is
the published soundness boundary: conclusions outside the documented scope
are not claims about program behavior. The analysis is deliberately
conservative — where the model cannot resolve a relationship, results stay
uncertain rather than asserting an unjustified conclusion.

## Analysis model

CGuard reconstructs pointer relationships, resource identities, and
ownership transfers from a single translation unit at a time:

- **Frontend**: libclang parses each translation unit with its recorded
  compile arguments; a custom C17 intermediate representation is lowered
  from the AST (expressions, statements, control flow).
- **Control flow**: per-function CFGs (blocks, branches, loops) plus a
  module-wide call graph.
- **Points-to**: a flow-sensitive may-alias points-to analysis over abstract
  memory objects (heap allocations, locals, parameters, fields, globals),
  with struct-field sensitivity one level deep.
- **Resources and ownership**: modeled allocation sites (`malloc`,
  `calloc`, `realloc`), modeled releases (`free`), replacement semantics
  (`realloc`), and ownership inference over transfer sites (returns,
  arguments, assignments) with explicit ambiguity handling.
- **Interprocedural**: per-function summaries (escapes, releases, returns,
  unresolved calls) computed callee-first and linked into the module scan.
- **Detectors**: use-after-free, double-free, memory leaks, invalid frees,
  use-after-invalidation (stale pointers after replacement), conflicting
  borrows (ownership policy), and dangling references (return of local
  storage).

Findings carry a confidence tier (`proven`, `high`, `potential`, `unknown`)
and a category (native memory-safety, potential memory-safety, ownership
policy, analysis limitation). See [diagnostics.md](diagnostics.md) for the
published output surface.

## Known limitations

The following constructs and patterns are outside the current model. For
each, the analysis degrades conservatively: it does not invent facts, and
the affected conclusions stay at their conservative confidence tier.

### Language and expression coverage

- **Global initializers are not modeled**: only in-function assignments
  carry resource facts; a global's initial value is not tracked.
- **Unresolvable pointer expressions** (for example `free(*pp)`, or a
  release whose argument the expression layer cannot lower to a variable or
  member) carry no discriminable identity; the cross-block replaced-release
  check does not fire on them.
- **Allocations hidden in unknown expression shapes** (for example a
  `malloc` inside a ternary branch the lowering does not model) are not
  tracked; no finding is emitted for the untracked allocation itself.
- **Pointer arithmetic, pointer-to-integer and integer-to-pointer
  conversions, unions and type punning**: the points-to model resolves
  casts that preserve the pointed-to type through transparent implicit
  conversions; arithmetic on pointers and integer round-trips are not
  tracked.
- **Inline assembly and memory-mapped hardware**: not modeled; code using
  them is analyzed only through its ordinary C surface.

### Interprocedural coverage

- **Function pointers and callbacks**: a call through an unbound function
  pointer is recorded as an unresolved call (an explicit uncertainty in the
  callee's summary); the binding between a callback registration and its
  eventual invocation is not resolved. Storage of a callback into a global
  or struct field records no resource fact.
- **Owned returns from module callees**: a callee's ownership transfer of a
  resource it does not own (for example a borrowed or externally owned
  pointer) carries no resource identity into the caller's model.
- **Borrowed returns and NULL-ability**: a function's return may be NULL,
  and borrowed (non-owning) returns, are not modeled.
- **Custom allocators and memory pools**: only the modeled allocation and
  release functions participate in resource tracking; project-specific
  allocators are invisible to the resource model unless declared through
  the function-contract mechanism.
- **Dynamic library boundaries**: symbols crossing a shared-library
  boundary are unmodeled callees; the call keeps its explicit uncertainty.

### Scope and precision

- **Translation-unit granularity**: analysis is per TU; cross-TU linking of
  resource identities is not performed (a pointer stored in a global and
  released in another TU is not tracked across the boundary).
- **Context sensitivity is deferred**: function summaries are
  context-insensitive; a function analyzed in one caller context shares its
  summary with all call sites.
- **Reassignment-kill is not modeled**: a pointer re-assigned after a
  replacement can hide a replaced release from the cross-block check (the
  points-to state at the release site still discriminates the common
  shapes).
- **Block-exit points-to granularity**: points-to facts merge at block
  joins; path-exact states are not preserved across loops beyond the
  flow engine's worklist iteration.
- **Caller-side adoption leaks are not flagged**: when a caller adopts an
  owned return but never releases it, the leak is attributed per the
  function-exit analysis of the owning scope.
- **Concurrency is not modeled**: thread creation is treated as an escape
  mechanism (every spawn of an owned resource escapes); synchronization
  primitives, thread-local storage, and data races are outside the model.
  Thread-escape findings are reported through the escape mechanism, not as
  first-class concurrency diagnostics.
- **Field sensitivity is one level deep**: nested struct pointers resolve
  through the first field level; deeper chains degrade to conservative
  aliasing.

### Incremental analysis

- The per-translation-unit cache is **in-process only**: it accelerates
  repeated analysis within one run (and the benchmark scenarios that drive
  it); it does not persist across process invocations.
- Cached findings are lean identity records (file, kind, confidence,
  category, location, expression); full explanations require a fresh
  analysis.
- The cache keys on a content fingerprint of the compile arguments, the
  working directory, the source file, and each transitive include's path
  and contents; every fingerprint failure mode fails conservatively toward
  re-analysis.

### Measurement boundaries

- The measured false-positive and false-negative rates cover the
  regression fixture corpus under the production (summaries-linked) scan;
  they are not a guarantee over arbitrary projects. See
  [`tests/regression/QUALITY.md`](../tests/regression/QUALITY.md) in the
  repository for the recorded rates, methodology, and per-scanner coverage
  map.
- The plain (unsummaries) scan reports additional findings on the
  escape/interprocedural fixtures by design: those findings are the
  raw-lens values the summaries suppress, not production behavior.

## Conservative degradation stance

Where the model cannot resolve a relationship, CGuard:

1. identifies the relevant construct where the mechanism records one
   (for example an unresolved call in a summary),
2. keeps the affected result at its conservative confidence tier rather
   than asserting a conclusion,
3. avoids making unjustified ownership claims, and
4. offers the contract mechanism where a project can declare the missing
   model explicitly.

A conservative analyzer may produce more unknown results. That is
preferable to presenting unsupported conclusions as certain.

## Compatibility matrix

CGuard targets existing C codebases, not a dialect subset:

| Dimension | Supported | Notes |
| :--- | :--- | :--- |
| Language standard | C17 (strict) | The frontend parses with the recorded compile arguments; `-std=c17` idioms are the compatibility fixture baseline. |
| GNU extensions | Accepted when clang accepts them | Statement expressions, case ranges, and `__typeof__` are covered by the compatibility fixtures; strict C17 rejects the non-underscored `typeof` spelling. |
| Preprocessor-heavy code | Supported through libclang | Macro-expanded code is analyzed as written; the frontend evaluates compile definitions from the compile arguments. |
| Build configurations | `compile_commands.json` or directory defaults | Discovery reads the compilation database when present; otherwise it falls back to a default `cc -std=c17` argument set per unit. |
| Platforms | Linux x86-64 (validated) | The recorded benchmarks and CI run on x86-64 Linux with clang 23; the analysis itself is platform-neutral C17. |
| Compiler toolchain | clang/libclang 23 (validated) | The frontend is libclang-based; the toolchain version is pinned in CI. |

The compatibility idiom battery (designated initializers, compound
literals, union type punning, goto cleanup chains, ternaries, statement
expressions, case ranges, `__typeof__`, switch fallthrough, flexible array
members, VLAs, bitfields, member chains, macro batteries, and the
replacement-idiom patterns) is the zero-false-positive gate in the
regression suite; see
[`tests/regression/fixtures/compat_clean.c`](../tests/regression/fixtures/compat_clean.c).