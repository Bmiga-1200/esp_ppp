# Development Workflow

## 1. Purpose

This document defines contribution rules, coding standards, testing rules and
the agent hand-off protocol for `esp_ppp`. Build commands and environment
details are in [07-build-and-environment.md](07-build-and-environment.md);
verification levels are in [08-test-plan.md](08-test-plan.md); requirements are
in [02-software-requirements.md](02-software-requirements.md).

## 2. Repository rules

- Work locally only. Never run `git push`; never open or update a pull
  request. Commit messages are one line, at most 60 characters, no body.
- Never amend a pushed commit and never reset a shared branch without owner
  approval.
- One task per change. A task may have consecutive steps: do them in order and
  build and test after each. Make the smallest possible diff; no drive-by
  refactors, renames or reformatting.
- New external modules or dependencies require human approval before use
  (see NFR-09).
- Do not edit the pinned Zephyr tree, SDK or checked-in submodule commits
  without an owner task. If the tree HEAD differs from `scripts/pins.env`, stop
  and report.
- Do not modify `zephyr/` or `third_party/`. Never run `west update`,
  `git pull`, `git checkout` or any install/update on the Zephyr tree or SDK.
- Never use `sudo` or `pppd`; make targets and tests never invoke them.
- Never grep or list the repository root recursively because the ignored
  `zephyr/` workspace sits inside it. Use `git ls-files` for repository files
  and search Zephyr facts only under `$ZEPHYR_BASE` and
  `$ZEPHYR_BASE/../modules` (or the pinned `zephyr/zephyr` tree).
- Record new verified platform facts in
  [04-software-design-description.md](04-software-design-description.md) under
  "Platform dependencies and verified facts" with `file:line` evidence.
- Never rely on memory for a Zephyr API, Kconfig symbol, devicetree binding or
  board name: verify it in the installed tree. If it is missing, document that
  and stop or use the documented fallback.

## 3. Commands: who may run what

Always run `export ESP_PPP_NO_AUTOSETUP=1` before automated commands. Use the
repository `make` targets, which wrap the pinned tools in `zephyr/`.

| Group | Targets | Who may run |
|---|---|---|
| Build and inspect | `make build`, `make rebuild`, `make clean`, `make menuconfig` | Developer / agent (`menuconfig` owner) |
| Verification | `make lint`, `make test`, `make itest`, `make test-py`, `make test-all`, `make sim-smoke`, `make sim-test`, `make sim-lwip-proof`, `make doxygen` | Developer / agent |
| Diagnostics (overwrite the normal image; restore with `make rebuild`) | `make diag-build`, `make nat-diag-build` | Owner unless explicitly asked |
| Device and workspace | `make flash`, `make monitor`, `make setup`, `make deps`, `make ci`, `make distclean`, `make nuke-workspace`, `make all` | Owner only |

`make test` runs the Python tests and the Twister `unit` tests; `make itest`
runs the `integration` tag; `make test-all` runs unit, integration and live
esp32sim tests. The complete command reference is in
[07-build-and-environment.md](07-build-and-environment.md).

## 4. Coding rules

- C only, Zephyr coding style (tabs). One `LOG_MODULE_REGISTER` per file. Use
  logging for messages; do not add `printk`.
- Devicetree contract (section 4 of
  [05-interface-specification.md](05-interface-specification.md)):
  - Console UART is the board default (`zephyr,console`); never carry PPP on it.
  - PPP UART is `uart1`, selected by `chosen { zephyr,ppp-uart = &uart1; }`,
    with pins and `current-speed` in the overlay. The baud rate lives only in
    devicetree, not Kconfig.
  - Optional status LED uses alias `esp-ppp-led` and a `gpio-leds` child.
    Polarity is a devicetree flag, never a C literal. Guard with
    `DT_HAS_ALIAS(...)` and `DT_NODE_HAS_STATUS_OKAY(...)`; provide no-op
    stubs when absent.
  - Use `DT_*` macros only; no hardware numbers, GPIO, UART, pin or polarity
    literals in C.
- Overlay pins are provisional. Mark each with
  `/* PROVISIONAL pin: verify against board docs */`. Check pinctrl names
  against the installed board pinctrl dtsi. Avoid flash/PSRAM, USB and
  strapping pins.
- Application Kconfig options go in `Kconfig` under `menu "esp_ppp"` with
  prefix `ESP_PPP_`. No secrets in defaults.
- Standard Zephyr facilities only: Settings, net_mgmt, devicetree, Kconfig,
  logging and the network stack. No custom flash or register code.
- Never log, commit or default-in-Kconfig a password or PSK. SSID may be
  logged. Plaintext credential storage at rest is accepted (CON-10).
- Check every return code. Log failures with context. No silent errors.
- No blocking calls in net_mgmt callbacks. Hand work to a workqueue or thread
  (for example, the PPP `PHASE_DEAD` callback only posts an event to the modem
  command thread).
- Keep hardware-independent logic in files with no driver includes so it can
  be compiled directly by `native_sim` tests: `at_parser.c`, `modem_fsm.c`,
  `wifi_retry.c`, `cred_store` operations, `led_logic.c`, `nat_plan.c`,
  `netprobe_flight.c` and `str_util.h`.
- Do not paste code from other projects. Code derived from a Zephyr sample
  keeps its original notice. New files carry the SPDX identifier used by
  neighbouring files (`src/` uses `GPL-3.0-only`); the exact project license
  identifier requires owner confirmation (CON-09).

## 5. Testing rules

- Ztest + Twister, target `native_sim/native/64` only. Every Twister/ztest
  test directory has `testcase.yaml`, `CMakeLists.txt` and `prj.conf`. Python
  tests under `tests/host/` do not need those files.
- Unit tests under `tests/unit/` carry the `unit` tag; integration tests under
  `tests/integration/` carry the `integration` tag. Test tree: `tests/unit/`,
  `tests/integration/`, `tests/lwip-peer/` and `tests/host/` (`sim/`, `ppp/`,
  `tools/`, `contracts/`). Manual PPP tools live in `scripts/ppp/`.
- Test hardware-independent modules by compiling them directly; do not stub
  the whole network stack. Write one test per row of the normative behaviour
  tables in the requirements, architecture and interface documents, plus
  boundary cases.
- `tests/unit/nat_route` drives the real IPv4/NAT stack with DUMMY interfaces
  and synthetic TCP/UDP/ICMP frames (no TAP, root or network).
- `tests/unit/ppp_nat_flow` uses `CONFIG_NET_TEST` PPP L2/HDLC hooks, injected
  peer HDLC frames, captured TX and a DUMMY WAN (no UART, TAP, root, pppd or
  network).
- Ztest runs cases in alphabetical order. Tests that share the global conntrack
  table must wait out the 5 s unreply timeout or ensure free slots before
  creating flows.
- Keep stack measurements in mind. Use `CONFIG_STACK_USAGE` and `.su` frame
  bounds (see section 4.6 of
  [04-software-design-description.md](04-software-design-description.md)).
- Assert only what `native_sim` covers: compilation, state machines, parser,
  Settings logic on simulated flash and DUMMY-network packet paths. Real ESP32
  NVS, Wi-Fi radio, UART timing and end-to-end NAT remain owner-run hardware
  tests in [09-acceptance-procedure.md](09-acceptance-procedure.md).
- Host Python tests live under `tests/host/` and run via `make test-py` (or
  `python3 -m unittest discover -s tests/host -t . -p 'test_*.py' -v`). The
  live simulator tests start esp32sim themselves and skip unless
  `ESP_PPP_SIM_LIVE=1`; `make sim-smoke` and `make sim-test` set that variable.
- The simulator uses separate UART0 console and UART1 modem raw TCP endpoints;
  do not use `--console all` or merged-console recovery. Central defaults and
  `ESP_PPP_SIM_*` overrides live in `tests/host/sim/config.py`; default
  simulator network is WPA2 `ESP-PPP` / `esp32sim`. The host suite never opens
  a real serial device; hardware runner tests use fakes.
- Never claim hardware behaviour is verified by simulation. Report hardware
  steps under "Manual test required" using acceptance IDs T1–T12 only.

## 6. Agent hand-off protocol

`AGENTS.md` is the agent entry point and routes to this document set.
Persistent knowledge lives in the numbered documents under `docs/` — update
the relevant document when behaviour, requirements, architecture, interfaces or
verified platform facts change.

For short-lived task state, use the gitignored root `HANDOFF.md`:

- At the end of every task, or when the owner asks for a hand-off summary,
  overwrite `HANDOFF.md` with what was completed, what remains, current
  blockers and immediate next steps.
- `HANDOFF.md` is local scratch state; it is not committed. It is the only
  place for transient task status, branch state and work-in-progress notes.
- If a task reveals a change to a requirement, design rule or platform fact,
  promote it into the appropriate numbered document and remove it from
  `HANDOFF.md` rather than letting the two drift.

Agent hand-off report format (terse, no prose recap of the diff):

```
Phase / issue:

## Files changed

## Zephyr symbols used (symbol: path where verified)

## Commands run and results

## Manual test required (IDs from 09-acceptance-procedure.md only)

## Open questions / blockers
```

## 7. Documentation rules

- Documentation lives under `docs/` with numbered prefixes and is linked from
  [index.md](index.md); `README.md` is the slim entry point and `AGENTS.md`
  routes contributors and agents.
- Documents state present-tense behaviour and rationale. They contain no dates,
  decision log entries, changelogs or review transcripts; identifiers are the
  scheme in [02-software-requirements.md](02-software-requirements.md).
- Diagrams are authored as Graphviz DOT under `docs/diagrams/*.dot` and
  embedded with Doxygen dotfile directives. `make doxygen` must produce
  zero warnings and render diagrams in both HTML and PDF.
- Keep tables within the LaTeX width; split wide tables rather than shrinking
  fonts.
- `make lint` enforces the hardware and credential contract; the host contract
  tests protect the LED policy and the `nat_route` regression app.

## 8. If blocked or unsure

Stop. Leave the tree compiling. Record the question and evidence in the
hand-off report. Do not improvise around a blocker or change a locked design
decision; update the relevant specification through the normal review path
instead.
