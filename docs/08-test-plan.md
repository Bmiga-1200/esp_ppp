# Test Plan

## 1. Purpose and verification strategy

This document defines how `esp_ppp` is verified: test levels, suites, test
environments, coverage of requirements and regression guarantees, execution
commands and entry/exit criteria. Requirements are in
[02-software-requirements.md](02-software-requirements.md); owner-run hardware
acceptance is in [09-acceptance-procedure.md](09-acceptance-procedure.md).

Verification is layered so that each level answers a distinct question:

| Level | Suite ID | Question answered | Environment | Tag / command |
|---|---|---|---|---|
| Unit | `VS-UT` | Does pure logic (parser, FSM, retry, credential rules, LED mapping, NAT plan, probe flight) follow the specification, including malformed and boundary input? | `native_sim/native/64`, modules compiled directly | `unit` tag, `make test` (Twister part) |
| Integration | `VS-IT` | Do real modules wire together correctly with faked platform seams (Settings on simulated flash, DUMMY network interfaces, wrapped PPP/net_mgmt calls)? | `native_sim/native/64` | `integration` tag, `make itest` |
| Host Python | `VS-HS` | Do the Python tools, harness, contracts and PPP helpers behave correctly without hardware? | Host `python3` | `tests/host/`, `make test-py` |
| Live esp32sim | `VS-LS` | Does the built firmware, over separate console/modem TCP streams and a real PPP peer, complete join, dial, NAT, failure and LED scenarios? | esp32sim + lwIP peer | `ESP_PPP_SIM_LIVE=1`, `make sim-smoke`, `make sim-test` |
| lwIP proof | `VS-LP` | Is PPP interop exact for fixed IPCP addresses, ping, TCP/UDP flows, link-loss and hold? | esp32sim + lwIP peer | `make sim-lwip-proof` |
| Hardware acceptance | `VS-HW` | Does the image work on the real board, radio, NVS, UART timing and over-the-air NAT? | Real board + USB-TTL + lwIP peer | Owner-run T1–T12, [09](09-acceptance-procedure.md) |

Individual suites carry sub-identifiers: `VS-UT-01`–`VS-UT-10`,
`VS-IT-01`–`VS-IT-08`, and `VS-HS-01`–`VS-HS-04` for the host test groups.

`native_sim` and esp32sim prove compilation, state machines and packet paths
only; they never prove real ESP32 NVS, Wi-Fi radio, USB-TTL timing or
end-to-end over-the-air NAT. Those remain owner-run hardware acceptance.

\dotfile "testlevels.dot" "Verification levels"

## 2. Test suites

### 2.1 Unit ztests (`tests/unit/`, 10 configurations, 157 cases)

| Suite ID | Suite | Coverage |
|---|---|---|
| `VS-UT-01` | `at_parser` | SSID/PSK bounds and character rules, 64-hex WPA PSK rejection, empty-SSID-with-PSK rejection, NETTEST token boundaries (`AT+NETTESTX`, `AT+NETTEST?`), malformed-input stress test with fixed-seed structured/random lines and guard bytes. |
| `VS-UT-02` | `cred_store` | Pair validation, invalid stored-pair rejection and snapshot clear, open-network load, invalid commit rejection without save, volatile validation. |
| `VS-UT-03` | `led_logic` | State-to-pattern mapping. |
| `VS-UT-04` | `modem_fsm` | Duplicate pending-credential join coalescing (single store action), duplicate into quiet boot join (one eventual reply), differing join restart, join stage strings. |
| `VS-UT-05` | `modem_uart` | Real `modem_uart.c` against the `vnd,serial` fake UART in `native_sim_native_64.overlay`: ring-full overflow, take-once, reset, RX recovery, overflow re-injection, 128-byte line plus CR in 256-byte config, real ISR FIFO read loop, RX stop FIFO drain, device-not-ready `-ENODEV` path. |
| `VS-UT-06` | `nat` | NAT plan construction: rule set, priorities, ordering. |
| `VS-UT-07` | `nat_route` | Real IPv4/NAT stack with DUMMY interfaces and synthetic/captured frames: DHCP default router install, lifetime clamp, renewal replacement, link-down removal, route precedence, ICMP/TCP checksum validity, captured SYN translation, reply translation, send-filter drop and logging, GRE loop drop, second TCP flow, conntrack pool size, flow count. Compiles real `src/net/wifi_sta.c`. |
| `VS-UT-08` | `netprobe` | Probe flight ownership from begin to take, RUNNING/busy predicates, null-IP rejection, init idempotency while a result is pending. |
| `VS-UT-09` | `ppp_nat_flow` | Real PPP L2/HDLC hooks under `CONFIG_NET_TEST` with a DUMMY WAN; injected peer HDLC frames, captured TX, later-flow coverage. |
| `VS-UT-10` | `wifi_retry` | Retry counter, backoff arithmetic, re-initialising an exhausted state. |

### 2.2 Integration ztests (`tests/integration/`, 8 configurations, 73 cases)

| Suite ID | Suite | Coverage |
|---|---|---|
| `VS-IT-01` | `cred_store` | Real Settings/NVS on simulated flash: oversized values, invalid semantic pairs (short/64-char PSK, quotes/backslash) rejected and snapshot cleared, PSK-only storage, open-network persistence and rollback, unknown subtree keys, read errors via wrapped load call, partial-save rollback via wrapped save call. |
| `VS-IT-02` | `dev_credentials` | Real `modem_control`, `modem_fsm`, `at_parser`, `cred_store`, `led_logic` with module doubles and test-only `CONFIG_ESP_PPP_DEV_SSID/PSK` fixtures: quiet boot join from empty-store fallback, no persistence, stored credentials overriding the fallback. |
| `VS-IT-03` | `led` | Real LED driver lifecycle with native_sim GPIO emulation: pre-init state, not-ready init failure, mode transitions, timer ordering. |
| `VS-IT-04` | `modem_control` | Real control/FSM/parser/store/logic with doubles and Ztest reset/deadline hooks: RX overflow recovery, join-deadline expiry/timeout/association/DHCP stages, no early expiry, PPP start failure then redial, quiet boot-join success/expiry, transient Wi-Fi events, line overflow/echo, NETTEST guards, pending-result busy gating and result formats, phase-dead stop errors (`-ENODEV`, `-EIO`), batched-event ordering (probe result before RX), init failure, best-effort persistence failure (join answers `OK`, explicit non-secret error log, old snapshot retained), UART/NAT/PPP trace ordering (early RX stop before teardown, reset/reclaim order), stray `PHASE_DEAD` leaving command-mode RX alone, stale RX bytes cleared before next `AT`, duplicate join over the wire (one `wifi_sta_join`, no immediate reply, one outcome), NETTEST token boundaries, boot Wi-Fi state query variants. |
| `VS-IT-05` | `nat` | NAT with two dummy Ethernet interfaces and linker wraps: two callbacks (one per layer) surviving repeated `nat_init()`, route/rule failure errno propagation with cleanup and retry, `PHASE_RUNNING` reinstall after partial failure, `IF_DOWN` removal, `IF_UP` reinstall/failure/retry, non-Wi-Fi event ignore, `nat_start(NULL, ...)` marking NAT wanted for later `IF_UP`, no install after `nat_stop()`. |
| `VS-IT-06` | `ppp_server` | Real `ppp_server.c` with linker wraps for interface and address calls and test reset: init failures, stop before init, start reset-down/up failures, `-EALREADY` tolerance, stop failures. |
| `VS-IT-07` | `startup` | Real `src/main.c` (renamed main) with module doubles, log capture and a wrapped `sys_reboot` caught with `setjmp`/`longjmp`: init order plus success; fatal Wi-Fi, PPP and modem-control failures (error log, stop remaining init, one cold reboot); NAT-only failure (warning, full startup, no reboot); NAT failure followed by fatal modem failure. |
| `VS-IT-08` | `wifi_sta` | Real Wi-Fi module with fakes: validation errors, status query/gateway paths, stage mapping timeout vs association, status errors, fresh retry budget after exhaustion, cancellation of pending delayed retry by new join, security selection (none for empty PSK vs PSK). |

### 2.3 Host Python tests (`tests/host/`, 14 modules, 177 methods)

| Suite ID | Group | Coverage |
|---|---|---|
| `VS-HS-01` | `sim/` | `config.py` (open-network `wifi_spec()`, overrides), `harness` (unit tests for the simulator harness), `gpio_trace` (bus-log parsing of `gNN^`/`v` edges, truncation rejection, 50 ms/250 ms half-periods, solid plateau), `lwip_peer` (relay unit tests plus focused live proof), `live` (mixed-in live scenario helpers; fails NAT tests on loopback host IP), `hw_runner` (owner hardware runner logic with fakes, serial and redaction tests), `services` (host-local test services). |
| `VS-HS-02` | `ppp/` | `wire` framing/control/transport, `bridge`, `decode_trace`; `burst` (serial burst measurement, skips without pyserial). |
| `VS-HS-03` | `tools/` | `conn_owner` (connection ownership attribution; optional `ss` check), `netprobe_busy` (script pure logic, reader, transcript chunk joining, summary output). |
| `VS-HS-04` | `contracts/` | `test_ztest_red.py` protects the `nat_route` regression contract; `test_led_policy.py` protects the default-enabled provisional LED policy across overlay, lint, documentation and acceptance rows. |

Live tests in `sim/test_live_sim.py` (16) and `sim/test_lwip_peer.py` (3) skip
unless `ESP_PPP_SIM_LIVE=1`, so the default host run reports 19 skipped.

### 2.4 lwIP test peer (`tests/lwip-peer/`)

A `NO_SYS=1` raw-API lwIP client linked against the pinned `third_party/lwip`
submodule (BSD license, version 2.2.2.dev). It speaks PPPoS on stdin/stdout,
logs on stderr, and fixes IPCP to peer `192.168.11.2` and device
`192.168.11.1` (the client NAKs the device's `0.0.0.0` request and requests
its address). Options:

| Option | Behaviour |
|---|---|
| `--ping` | Raw ICMP echo, 3 s timeout. |
| `--tcp HOST:PORT` (repeatable, up to 8) | Concurrent raw TCP flows with a 5 s connect/reply timeout. |
| `--tcp-send`, `--tcp-expect` | Payload and expected reply; one value for all flows or one per flow in order. |
| `--udp [--udp-src-port]` | One raw UDP flow, 3 s reply timeout. |
| `--lcp-echo-interval`, `--lcp-echo-failure` | Peer keepalive parameters. |
| `--hold SECONDS` | Hold the session without terminating. |
| `--wait-link-loss SECONDS` | Require the link to drop within the bound (requires echo interval/failure > 0; rejects `--hold`/`--terminate`; requires overall `--timeout` > bound). Pass prints `PASS: link lost err=N after X s`; timeout prints `FAIL: timeout waiting for PPP link loss`. |
| `--terminate` | Graceful `ppp_close(ppp, 0)`, waits for `PPPERR_USER`. |

Failures log `FAIL: TCP flow N: ...`, `FAIL: UDP ...`, `FAIL: ICMP echo
timeout` and exit non-zero. Helper limits: up to 8 TCP flows plus one UDP flow
per run, no host-interface capture/PCAP output.

### 2.5 Live esp32sim suite

The live suite starts one esp32sim instance per test, reads the dynamic ports
for UART0 console (`--uart-tcp`) and UART1 modem/PPP (`--uart1-tcp`) from its
stderr, and keeps streams separate. Coverage:

- Separate console and modem streams; `AT`, `ATE0`, `ATI`, `AT+CWJAP`,
  `AT+CWJAP?`, `ATD*99#` behaviour.
- Wrong PSK: `AT+CWJAP` answers `ERROR`, following `ATD*99#` answers
  `NO CARRIER`, `AT` still answers `OK`.
- Open-network join and ping.
- LCP/IPCP with fixed addresses and raw ICMP echo to the device.
- Two PPP sessions in one run: graceful `ppp_close()` termination,
  `NO CARRIER` / `PPP link dead`, wait past the LCP stop timer, redial.
- NAT TCP (single and three concurrent flows with distinct payloads) and UDP
  to host-local services; NAT tests fail on a loopback host IP instead of
  skipping.
- Bounded failure paths: TCP connection refused, TCP reply mismatch/timeout,
  UDP reply mismatch/timeout, ICMP ping timeout (targets the peer's own PPP
  address, which the untranslated-loop drop rejects; esp32sim answers ICMP for
  any other forwarded address).
- `AT+NETTEST` BUSY script over raw TCP with exact `CONNECT_TIMEOUT` reasons,
  direct `NO_IP`, `OK` and `CONNECT_REFUSED` reason checks.
- LED timing from the GPIO bus log (fast 100 ms, slow 500 ms, solid plateau).

Default simulator network: virtual WPA2 `ESP-PPP` / `esp32sim`, station
`10.0.2.15`, gateway `10.0.2.2`, PPP device `192.168.11.1`, peer
`192.168.11.2`. Each test keeps its console output, modem transcript and lwIP
peer log in a temporary work directory; assertion messages include the tail of
the peer log on failure.

## 3. Test environment notes

- **No privileges.** Tests never use `sudo`, `pppd`, Wokwi, a host network
  interface or host routes. `wokwi/` is a visual reference only.
- **Conntrack is global.** Ztest runs cases alphabetically and tests share the
  global conntrack table; tests wait out the 5 s unreply timeout or ensure
  free slots before adding flows.
- **Simulator transports.** `tests/host/sim/harness.py` provides
  `AtModem.wait_command_mode()`, `join()`, `dial_ppp()`, `open_ready_modem()`,
  `RawTcpTransport` and stdlib-termios `SerialTransport`; `AtModem(redact=...)`
  masks secrets in transcripts while keeping raw history for protocol checks.
  Use `ATE0` at session start and retry until `OK` (bytes before UART1
  initialisation are dropped).
- **Diagnostic images.** To run live tests against a diagnostic image, build it
  with `make nat-diag-build` (or `make diag-build`), run the suite directly
  with `ESP_PPP_SIM_LIVE=1` (do not use `make sim-test`, which rebuilds the
  release image), then restore with `make rebuild`.
- **Host address for NAT tests.** Bind host-local services on `0.0.0.0` and
  target a non-loopback host IPv4; override the detected address with
  `ESP_PPP_SIM_HOST_IP`.
- **Stack facts.** `CONFIG_STACK_USAGE` produces `.su` frame bounds used for
  the budgets in [04](04-software-design-description.md); they are static
  bounds, not runtime high-water marks.

## 4. Execution

| Command | Runs |
|---|---|
| `make test-py` | Host Python tests (live tests skipped unless `ESP_PPP_SIM_LIVE=1`). |
| `make test` | `test-py` + Twister unit tests on `native_sim/native/64`. |
| `make itest` | Twister integration tests on `native_sim/native/64`. |
| `make sim-smoke` | Builds lwIP peer and firmware; live smoke subset. |
| `make sim-test` | Builds lwIP peer and firmware; full live suite. |
| `make sim-lwip-proof` | Builds lwIP peer and firmware; focused lwIP proof. |
| `make test-all` | All of the above suites. |
| `make lint` | Contract checks. |

Direct live runs against an existing build:

```sh
export ESP_PPP_NO_AUTOSETUP=1
ESP_PPP_SIM_LIVE=1 python3 -m unittest discover -s tests/host -t . -p 'test_live_sim.py' -v
ESP_PPP_SIM_LIVE=1 python3 -m unittest discover -s tests/host -t . -p 'test_lwip_peer.py' -v
```

Focused Twister runs on `native_sim`:

```sh
scripts/with-env.sh west twister -T tests/unit/nat_route -p native_sim/native/64 --inline-logs
scripts/with-env.sh west twister -T tests/unit/ppp_nat_flow -p native_sim/native/64 --inline-logs
```

## 5. Verification basis and regression guarantees

These behaviours were found as defects or high-risk areas and are now locked
by tests. The list is the verification basis for the corresponding
requirements.

| Guarantee | Covered by |
|---|---|
| Open-network join never inherits a stored PSK; empty SSID with PSK rejected. | `at_parser`, `cred_store`, `modem_fsm`, `modem_control`, live open-network test |
| Credential buffers are module-owned before asynchronous retry use. | `wifi_sta` tests, code inspection |
| Invalid/null event data does not dereference unchecked pointers. | `wifi_sta` integration, `nat` integration |
| Pre-init and degraded-mode calls are safe (`nat_lock` static, LED readiness guard, timer ordering). | `nat` integration, `led` integration |
| Retry budget resets on every new join and pending retry work is cancelled. | `wifi_retry`, `wifi_sta` |
| Duplicate join coalesces with one outcome and preserves store intent. | `modem_fsm`, `modem_control` |
| NETTEST is strictly token-matched, bounded, single-flight and never loses a pending result. | `at_parser`, `netprobe`, `modem_control`, `netprobe_busy`, live tests |
| Best-effort persistence returns `OK`, logs without PSK, keeps old durable pair; partial save rolls back. | `modem_control`, `cred_store` integration |
| Dial start ordering: no LCP byte before `CONNECT`; PPP start failure answers `ERROR` without `CONNECT`. | `modem_control`, live suite |
| Teardown ordering: RX stop/drain before NAT/PPP stop, reclaim reset and callback reinstall, stray `PHASE_DEAD` isolated. | `modem_control` ordered trace assertions |
| NAT installation retries after partial failure, idempotent init, correct per-layer callbacks, wanted-flag retry on `IF_UP`. | `nat` integration, `nat_route` |
| Untranslated forwarded packets cannot loop back out PPP (GRE, pool full, no match). | `nat_route` |
| Boot initialisation failure policy: fatal core init vs NAT-degraded startup. | `startup` |
| Boot Wi-Fi state query drives LED readiness (`associated && IPv4 up`). | `modem_control` |
| Provisional default-enabled LED policy is consistent across overlay, lint, documentation and acceptance rows. | `test_led_policy.py` |
| `nat_route` regression app remains a unit-tagged native_sim ztest in `make test-all`. | `test_ztest_red.py` |
| Open-network join security type selection (`NONE` vs `PSK`). | `wifi_sta`, `config.py` |
| Raw-TCP bridge and trace decoder framing. | host `ppp` tests |

## 6. Traceability matrix

| Requirement group | Primary verification |
|---|---|
| FR-01–FR-06 initialisation, failure policy, boot join, dev fallback | `startup`, `dev_credentials`, `led`, live smoke, T1, T2, T5 |
| FR-07–FR-12 command port, command set, state gating, data mode | `at_parser`, `modem_fsm`, `modem_control`, live suite, T3, T4, T12 |
| FR-13–FR-18 join responses, duplicate coalescing, dial ordering | `modem_fsm`, `modem_control`, live suite, T4, T4b, T9, T10 |
| FR-19–FR-29 credential rules, persistence, retry, DHCP router | `cred_store` unit/integration, `at_parser`, `modem_control`, `wifi_retry`, `wifi_sta`, `nat_route`, T5, T5b, T5c |
| FR-30–FR-33 probe | `at_parser`, `netprobe`, `modem_control`, `netprobe_busy`, live netprobe tests |
| FR-34–FR-38 PPP link | `ppp_server`, `ppp_nat_flow`, live two-session, lwIP proof, T3, T4, T7b, T11, T12 |
| FR-39–FR-43 NAT | `nat` unit/integration, `nat_route`, `ppp_nat_flow`, live NAT tests, T7, T7b |
| FR-44–FR-46 LED | `led_logic`, `led` integration, live LED timing, `test_led_policy.py`, T6, T6b |
| FR-47–FR-49 logging and diagnostics | `make lint`, `cred_store`/`modem_control` log assertions, `nat_route` filter logging tests |
| NFR-01–NFR-10 | `startup`, `modem_control`, `modem_uart`, `make lint`, `test_led_policy.py`, static stack measurement, inspection |
| SEC-01–SEC-08 | `make lint`, `cred_store`, `at_parser`, `test_led_policy.py`, host contract/redaction tests |

## 7. Acceptance criteria and current verification status

- Entry criteria: `make lint` passes; unit, integration, host, live esp32sim
  and lwIP proof suites pass on a built firmware.
- Exit criteria: all automated suites pass and the owner records a pass for
  every acceptance row T1–T12 on hardware.
- Current status: automated suites pass (10 unit configurations / 157 cases,
  8 integration configurations / 73 cases, 177 host tests with 19 live tests
  skipped by default, 16 live esp32sim tests, 7 lwIP proof tests). Hardware
  acceptance T1–T12 has no recorded results; it remains owner-run.
- Failure handling: a failing test blocks acceptance; hardware-only failures
  are recorded against the acceptance row and reported with evidence.
