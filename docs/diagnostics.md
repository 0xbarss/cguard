# Diagnostics Reference

This document is the published diagnostics surface: the finding
identifiers and what they mean, the classification vocabulary (severity,
confidence, category), the output formats, and the exit codes. Identifiers
and schemas are stable: the JSON schema is versioned, and the identifier
table is pinned by the test suite — a change to any of them is a
compatibility event.

## Finding identifiers

Every finding carries a stable identifier. The knowledge base
(`cguard explain CGRD-ID`) prints each identifier's description and
suggested correction; the texts below are the published knowledge base.

### CGRD-USE-AFTER-FREE

A pointer may reference a resource after its release. The release
invalidates the allocation; a later access through the pointer reads or
writes storage that is no longer alive.

*Suggested correction:* avoid accessing the resource after release.

### CGRD-DOUBLE-FREE

The same resource is released more than once. Only the first release acts
on a live allocation; later releases act on storage the allocator may
already have reused.

*Suggested correction:* release the resource at most once on every path.

### CGRD-MEMORY-LEAK

A resource may still be allocated when the function ends without a release
or a replacement: the allocation becomes unreachable and can no longer be
freed.

*Suggested correction:* release the resource on every path that can reach
the end of the function.

### CGRD-INVALID-FREE

A release acts on storage that is not a live allocation: storage that was
never allocated, or an allocation whose lifetime a replacement already
moved.

*Suggested correction:* release only pointers that identify a live
allocation; do not free storage that was never allocated, and do not
release an allocation whose lifetime moved.

### CGRD-USE-AFTER-INVALIDATION

A pointer still references the old allocation after a replacement moved
the allocation's lifetime. The pointer is stale; accessing it acts on
moved storage.

*Suggested correction:* use the pointer returned by the replacement; drop
aliases to the old allocation.

### CGRD-CONFLICTING-BORROW

An access overlaps another borrow of the resource: the exclusive-borrow
policy requires a mutable borrow not to overlap with other accesses to the
same resource. This is a CGuard policy violation, not necessarily a C
memory-safety defect.

*Suggested correction:* scope the accesses so a mutable borrow does not
overlap with other borrows of the resource; end the earlier borrow (or
drop the alias) before the later access.

### CGRD-DANGLING-REFERENCE

A returned pointer references storage whose lifetime ends with the
function (a local variable or parameter). Using the pointer afterwards
accesses storage that is no longer alive.

*Suggested correction:* return storage that outlives the function (a heap
allocation with its lifetime transferred to the caller, or global
storage); do not return the address of a local variable or parameter.

## Classification vocabulary

### Severity

| Token | Meaning |
| :--- | :--- |
| `error` | Undefined behavior or a resource-management error. |
| `warning` | A probable defect under the analyzed execution assumptions. |
| `note` | Informational (an analysis limitation). |

### Confidence

The confidence tier answers "how certain is the analysis?". Each tier is
glossed in the output so the result explains its own certainty level.

| Token | Meaning |
| :--- | :--- |
| `proven` | The conclusion follows from the modeled program behavior and the stated assumptions — within one basic block's program order, not a formal proof of the whole program. |
| `high` | Strong static evidence supports the conclusion. |
| `potential` | A problematic execution path may exist (may-facts across blocks). |
| `unknown` | Insufficient information to determine the relationship. |

`proven` under the model means the finding rests on program order inside
one basic block (blocks carry no internal branching, so a modeled release
recorded before a use in the block's statement order provably precedes the
use on every execution through the block). `potential` means the finding
rests on may-facts across blocks: a release reaches the use block along
some path, and the used pointer may reference the resource.

### Category

The category answers "what kind of finding is it?".

| Token | Meaning |
| :--- | :--- |
| `native-memory-safety` | A native memory-safety defect. |
| `potential-memory-safety` | A potential (path-qualified) memory-safety defect. |
| `ownership-policy` | An ownership policy violation (a CGuard category; not necessarily a native C defect). |
| `analysis-limitation` | An analysis limitation. |

## Output formats

### Text summary (default)

One deterministic line per finding, followed by a totals trailer:

```text
file.c:12: Error: CGRD-USE-AFTER-FREE: a pointer may reference the resource after its release (expression 'buf') (in 'copy_pair')
cguard: 1 finding (1 error, 0 warnings, 0 notes)
```

Line shape: `<file>:<line>: <Severity>: <ID>: <message>` with optional
`(expression '<expr>')` and `(in '<function>')` qualifiers. Totals are
pluralized.

### JSON (stable versioned schema)

`--format json` emits the `cguard.diagnostics` schema, version 1:

```json
{
  "schema": "cguard.diagnostics",
  "version": 1,
  "tool": "cguard",
  "tool_version": "0.1.0",
  "totals": {"findings": 1, "errors": 1, "warnings": 0, "notes": 0},
  "findings": [
    {
      "id": "CGRD-USE-AFTER-FREE",
      "severity": "error",
      "confidence": "proven",
      "category": "native-memory-safety",
      "file": "demo.c",
      "line": 12,
      "function": "copy_pair",
      "expression": "buf"
    }
  ]
}
```

Schema properties:

- **Stable and versioned**: the `schema` and `version` fields identify the
  format; consumers can pin against it.
- **Deterministic**: identical analysis input produces byte-identical
  output (pinned by the test suite).
- **Machine tokens**: `severity`, `confidence`, and `category` use the
  stable tokens from the tables above.
- **Full string escaping**: JSON string escaping including `\u00XX` for
  control characters.
- **Defensive rendering**: out-of-range tags render as `"unknown"` /
  `"CGRD-UNKNOWN"` rather than breaking the document.
- **Nullable fields**: `file`, `function`, and `expression` are `null`
  when the record carries no value for them.
- **Tool identity and totals**: `tool`/`tool_version` and the per-severity
  totals are part of the schema.

### Full explanations (library API)

The library exposes a full per-finding explanation (`cg_diag_explain`):
identifier, severity, confidence with gloss, category, the resource's
allocation site, the finding body generated from analysis facts, an
assumptions clause (the model conditions the conclusion rests on), and the
suggested correction. Explanations are generated from analysis facts,
never from hardcoded message templates. The CLI `explain` subcommand
prints the knowledge-base entry for an identifier (description plus
suggested correction).

## Exit codes

| Code | Name | Meaning |
| :--- | :--- | :--- |
| `0` | `CGUARD_EXIT_OK` | Analysis completed. Findings are the output, not an error: a successful scan exits `0` regardless of findings. |
| `1` | `CGUARD_EXIT_ERROR` | Analysis failed (a unit could not be analyzed, or the analysis was incomplete). |
| `2` | `CGUARD_EXIT_USAGE` | Usage error (unknown flag, unknown `--format` value, unknown `explain` identifier). |

Machine consumers should treat findings as data: parse the output (JSON
preferred) and gate on the findings themselves, not only on the exit code.
A partial project failure is reported on stderr and the affected unit is
skipped; an incomplete analysis exits with an error.

## Stability commitments

- The seven finding identifiers and their knowledge-base texts are pinned
  by the test suite against the canonical table.
- The JSON schema (`cguard.diagnostics` v1) is pinned by unit and CLI
  tests, including escaping, determinism, and defensive rendering.
- The text summary format is pinned by the unit tests.
- Exit-code semantics are part of the CLI contract.