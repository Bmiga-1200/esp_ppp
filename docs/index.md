# esp_ppp Documentation

`esp_ppp` is firmware for an ESP32-S3 board that joins Wi-Fi as a station,
serves PPP over a dedicated UART to a peer device, and forwards the peer's
IPv4 traffic to the Wi-Fi network through NAT.

This directory is the authoritative documentation set. Documents state
present-tense requirements, design and rationale; they contain no dates or
change log. Identifiers (`FR-`, `NFR-`, `CON-`, `AS-`, `IFC-`, `SEC-`, `VS-`,
`T-`, `LIM-`) are stable anchors for traceability between requirements,
design, tests and acceptance.

| Document | Content |
|---|---|
| [01-project-overview.md](01-project-overview.md) | Purpose, scope, operating environment and baseline comparison. |
| [02-software-requirements.md](02-software-requirements.md) | Functional and non-functional requirements, constraints, assumptions, acceptance criteria. |
| [03-architecture-description.md](03-architecture-description.md) | Context, component, runtime, data-flow and deployment views; rationale. |
| [04-software-design-description.md](04-software-design-description.md) | Module design, state machines, data and error handling, platform facts, design rationale. |
| [05-interface-specification.md](05-interface-specification.md) | AT contract, PPP and network behaviour, devicetree, Kconfig, storage interfaces. |
| [06-security-and-threat-model.md](06-security-and-threat-model.md) | Assets, trust boundaries, threat analysis, security requirements, residual risk. |
| [07-build-and-environment.md](07-build-and-environment.md) | Host prerequisites, workspace, commands, pins and documentation build. |
| [08-test-plan.md](08-test-plan.md) | Verification levels, test suites, execution commands, coverage, traceability matrix. |
| [09-acceptance-procedure.md](09-acceptance-procedure.md) | Owner-run hardware acceptance tests T1–T12. |
| [10-operations-and-diagnostics.md](10-operations-and-diagnostics.md) | LED, logs, diagnostic builds, manual tooling, troubleshooting. |
| [11-known-limitations-and-risks.md](11-known-limitations-and-risks.md) | Maintained limitation register and open risks. |
| [12-glossary.md](12-glossary.md) | Terms and abbreviations. |
| [13-development-workflow.md](13-development-workflow.md) | Contribution, coding, testing, documentation and hand-off rules. |

Generated documentation is available from `make doxygen` as
`build/doxygen/html/index.html` and `build/doxygen/refman.pdf`. Diagram
sources are the Graphviz DOT files in `docs/diagrams/`.
