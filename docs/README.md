# CGuard Documentation

Entry point to the published CGuard documentation. Choose the page that
matches what you want to know:

| Goal | Page |
| :--- | :--- |
| Understand the pipeline, components, and extension points | [Architecture](architecture.md) |
| Know exactly what the analysis covers and what it does not | [Soundness Boundaries and Technical Limitations](limitations.md) |
| Look up a finding identifier, the output schemas, or exit codes | [Diagnostics Reference](diagnostics.md) |
| Install, build, and run the tool | [README](../README.md) → Prerequisites & Usage |
| Contribute | [CONTRIBUTING](../CONTRIBUTING.md) |
| Track released changes | [CHANGELOG](../CHANGELOG.md) |

## Published-surface documents

The three documents above describe the published surface of the tool:
the architecture (how the analysis is built), the soundness boundaries
(what the analysis does and does not cover), and the diagnostics
reference (the stable finding identifiers, schemas, and exit codes). They
are kept accurate against the implementation; the regression suite pins
the diagnostics surface they describe.