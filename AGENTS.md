# AGENTS.md

This file is the entry point for AI agents and contributors. It is a router,
not a source of truth.

## Project

`esp_ppp` is ESP32-S3 firmware: Wi-Fi station, PPP server over a dedicated
UART, IPv4 NAT forwarding, AT command port and optional status LED.

## Read first

Read the relevant documents under `docs/` before changing code or answering
questions about behaviour:

1. [docs/01-project-overview.md](docs/01-project-overview.md) — purpose, scope, hardware.
2. [docs/02-software-requirements.md](docs/02-software-requirements.md) — requirements, constraints, assumptions.
3. [docs/03-architecture-description.md](docs/03-architecture-description.md) and [docs/04-software-design-description.md](docs/04-software-design-description.md) — design and verified platform facts.
4. [docs/05-interface-specification.md](docs/05-interface-specification.md) — AT, network, devicetree, Kconfig, storage contracts.
5. [docs/13-development-workflow.md](docs/13-development-workflow.md) — repository, coding, testing, documentation and hand-off rules.
6. [docs/07-build-and-environment.md](docs/07-build-and-environment.md) — commands and environment.
7. The assigned task scope, if any; its "Scope" and "Out of scope" are binding.

All documents are indexed in [docs/index.md](docs/index.md).

## Key rules

- Always run `export ESP_PPP_NO_AUTOSETUP=1` before automated commands.
- Use the repository `make` targets; they wrap the pinned tools in `zephyr/`.
- Never run `make setup`, `make deps`, `make ci`, `make distclean`,
  `make nuke-workspace`, `make flash`, `make monitor` without an owner task.
  Never use `sudo` or `pppd`.
- Never modify `zephyr/` or `third_party/`; never run `west update`.
- Verify every Zephyr symbol, binding, API or board name in the installed tree
  before use. Record new verified facts in
  [docs/04-software-design-description.md](docs/04-software-design-description.md)
  and update the relevant specification if behaviour changes.
- No hardware identifiers in C; no credential logging or default PSKs; keep
  pure logic driver-free. `make lint` enforces the contract.
- Commit locally only; one line, at most 60 characters. Never push, never open
  or update a PR.
- Do not claim hardware behaviour is verified by simulation; hardware checks
  are the owner-run acceptance tests T1–T12 in
  [docs/09-acceptance-procedure.md](docs/09-acceptance-procedure.md).

## Maintained knowledge and hand-off

The numbered documents under `docs/` are the single maintained knowledge base.
If you discover a new platform fact, fix a bug that changes specified
behaviour, or change a design decision, update the relevant `docs/` document
(as well as code and tests) in the same task.

Transient task state lives in the gitignored root `HANDOFF.md`. Overwrite it
at the end of every task (or when asked for a hand-off summary) with:

- what was completed and what remains,
- current branch and commit state,
- open questions/blockers and immediate next steps.

Do not put durable requirements, architecture or design notes in `HANDOFF.md`;
promote them into the `docs/` set. The report format and full workflow rules
are in [docs/13-development-workflow.md](docs/13-development-workflow.md).

## Token and efficiency rules

Never open whole files; use `grep -n`, `sed -n 'a,bp'`, `head`, `tail`. Show
only the tail of long outputs. No plans or recaps in chat. End with one short
status line and at most one question at the very end. The shell is fish: no
heredocs, no brace expansion; create and edit files with the editor tool.
