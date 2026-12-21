# Architecture Description

## 1. Purpose and viewpoints

This document describes the architecture of `esp_ppp` using the viewpoints
listed below. Requirements are in [02-software-requirements.md](02-software-requirements.md);
detailed module design is in [04-software-design-description.md](04-software-design-description.md);
external interfaces are in [05-interface-specification.md](05-interface-specification.md).

| Viewpoint | Question answered | Section |
|---|---|---|
| Context | Who and what interacts with the system? | 2 |
| Logical / component | What are the software building blocks and their responsibilities? | 3 |
| Runtime / process | Which execution contexts exist and how do they interact? | 4 |
| Data flow | How does a command, credential or packet traverse the components? | 5 |
| Deployment | How is the system deployed on hardware and in the test environment? | 6 |
| Cross-cutting concerns | How are errors, ownership, configuration and security handled? | 7 |
| Rationale | Why is the architecture shaped this way? | 8 |

## 2. Context view

\dotfile "context.dot" "System context diagram"

The system is a single firmware image running on an ESP32-S3 board. Its
external interfaces are:

| External element | Interface | Direction | Notes |
|---|---|---|---|
| Wi-Fi access point | 802.11 station + DHCPv4 | Bidirectional | Provides upstream connectivity and default gateway. |
| PPP peer device | UART PPP (PPP over HDLC-like async framing) | Bidirectional | Dials in after `CONNECT`; fixed addressing. |
| Operator | UART AT command port | Bidirectional | Same physical UART as PPP, in command mode before dial. |
| Board console | UART console | Output (log) | Board default console UART, separate from PPP UART. |
| Status LED | GPIO | Output | Optional; declared only in devicetree. |
| NVS flash | Zephyr Settings backend | Read/write | Stores Wi-Fi credentials in plaintext. |
| Host test harness | esp32sim USB/network emulation, serial adapter | Test only | Not part of the firmware. |

Trust boundary: everything reachable through the PPP UART (AT commands and
PPP) is physically accessible to a trusted operator and to the peer. The
Wi-Fi side is an untrusted network from the device's perspective except that
it is the configured uplink.

## 3. Logical / component view

\dotfile "components.dot" "Component diagram"

The source tree is grouped by domain: `src/modem/` (command port and
credentials), `src/net/` (Wi-Fi, PPP, NAT, probe) and `src/led/` (status LED).
Pure logic is separated from driver-dependent code so that it compiles on
`native_sim`.

| Component | Files | Responsibility | Depends on |
|---|---|---|---|
| Boot / composition root | `src/main.c` | Fixed initialisation order, failure policy, fatal reboot, log flush. | All module init functions |
| AT parser | `src/modem/at_parser.c/.h` | Line syntax, 128-byte limit, SSID/PSK validation, probe argument validation. No driver headers. | `inet_pton` |
| Modem state machine | `src/modem/modem_fsm.c/.h` | Pure command/event state machine: command dispatch, join decision flow, dial/teardown, duplicate join, probe gating, join-failure stages. | `at_parser`, action/event enums |
| UART transport | `src/modem/modem_uart.c/.h` | Chosen UART access, ISR ring buffer, spinlock, receive callback, RX reset/start/stop, reclaim helpers. | Devicetree `zephyr,ppp-uart` |
| Modem control | `src/modem/modem_control.c/.h` | Command thread, FSM state, echo and response output, action execution, credentials, Wi-Fi/PPP/probe/LED glue, hand-off to PPP. | FSM, UART, cred store, wifi, ppp, netprobe, led |
| Credential store (RAM) | `src/modem/cred_store.c/.h` | Validation and in-memory snapshot of SSID/PSK. | Settings backend ops |
| Credential store (Settings) | `src/modem/cred_store_settings.c` | Zephyr Settings/NVS backend: load, save, rollback, wipe. | Settings, NVS |
| Wi-Fi station | `src/net/wifi_sta.c/.h` | Join/disconnect/query, join deadline, DHCP router install/remove, retry scheduling, owned credential copies. | `wifi_mgmt`, `wifi_retry` |
| Wi-Fi retry state | `src/net/wifi_retry.c/.h` | Pure retry counter and bounded backoff state. | None |
| PPP server | `src/net/ppp_server.c/.h` | PPP init/start/stop, event subscription, phase-dead callback forwarding. | Zephyr PPP L2 |
| NAT | `src/net/nat.c/.h` | NAT rule lifecycle, peer route, send-filter loopback drop, diagnostics. | Zephyr IPv4 NAT, `nat_plan` |
| NAT rule plan | `src/net/nat_plan.c` | Pure rule/priority plan construction. | None |
| TCP probe | `src/net/netprobe.c/.h` | Bounded TCP connect on its own thread; result hand-off. | Sockets |
| Probe flight state | `src/net/netprobe_flight.c` | Pure ownership state for the probe result (IDLE/RUNNING/DONE). | None |
| LED driver | `src/led/led.c/.h` | Optional devicetree LED, timer, state application. | GPIO, `led_logic` |
| LED logic | `src/led/led_logic.c/.h` | Pure state-to-pattern mapping. | None |
| Shared helper | `src/str_util.h` | Bounded string copy. | None |

Rules enforced by inspection and lint:

- Pure-logic files have no driver or Zephyr network headers and are compiled
  directly by `native_sim` test apps.
- No hardware identifier, pin number or polarity literal exists in C.
- No module calls another domain's hardware directly: the command thread
  coordinates modem, Wi-Fi, PPP, probe, NAT-through-PPP and LED state.

## 4. Runtime / process view

\dotfile "runtime.dot" "Runtime and execution contexts"

| Execution context | Creation | Role and ownership | Blocking rules |
|---|---|---|---|
| Boot context (`main`) | System start | Runs the init sequence once, then returns. | May cold-reboot on fatal init failure. |
| AT command thread | `modem_control_init()` | Owns the modem UART configuration, the FSM state, response writes, credential actions and UART reclaim after PPP. Priority `CONFIG_ESP_PPP_AT_THREAD_PRIORITY` (default 7), stack `CONFIG_ESP_PPP_AT_THREAD_STACK_SIZE` (default 2048). | Waits on its event queue; only this thread reconfigures the UART. |
| UART interrupt handler | Driver IRQ | Copies received bytes into the modem ring buffer, updates overflow flag, notifies the command thread. | Must not block; ring and overflow protected by one spinlock; receive callback invoked outside the lock. |
| Probe thread | `netprobe_init()` | Runs the single TCP connect attempt and posts the finished result. Static stack 2048 bytes. | Bounded 3 s connect/poll; never touches PPP or NAT. |
| Network management workqueue | Zephyr | Delivers `net_mgmt` events and runs the queued PPP open work triggered by `NET_EVENT_IF_UP`. | Callbacks must not block; delegates to work or posts an event to another thread. |
| PPP driver contexts | Zephyr PPP L2 / UART callback | Own the UART during data mode; process LCP/IPCP and frames. | Their callback only posts `PHASE_DEAD` to the command thread and never touches the UART. |
| System / logging work | Zephyr | Deferred logging and other system work. | Fatal paths call log flush before reboot. |

Concurrency invariants:

- The command thread is the only writer of modem state; cross-context
  signalling (UART RX, probe completion, PPP phase-dead, Wi-Fi events)
  arrives as queued events on its queue.
- The modem UART spinlock protects the ring buffer and the overflow flag only;
  it is never held while invoking the command-thread receive callback.
- The probe result has a single owner; it is reserved by `begin()` and released
  by `take()`, and the busy predicate covers both running and pending-result
  states.
- During data mode the PPP driver owns the UART; the application stops RX and
  drains the FIFO before tearing down PPP, then resets its own ring and
  reinstalls its callback.

## 5. Data flow view

\dotfile "datapath.dot" "Data flow diagram"

### 5.1 Command and credential path

1. UART bytes enter the ring via the ISR; the command thread collects a line.
2. `at_parser` validates syntax and arguments.
3. `modem_fsm` maps the command to actions/events using current state
   (command, joining, data, probe busy) and the stored/pending credentials.
4. `modem_control` executes actions: echo control, Wi-Fi join/disconnect,
   credential store, dial, probe start, response output.
5. Credential changes pass through the RAM snapshot in `cred_store` and are
   persisted to Settings/NVS only after a successful join; the durable value is
   updated best-effort with rollback on partial write.

### 5.2 Wi-Fi join path

1. Join request (boot, `AT+CWJAP`, or retry) calls the Wi-Fi station module
   with owned credential copies.
2. The driver associates and completes DHCP; the station query reports
   association and IPv4 state. Association failures, driver timeouts and
   expired deadlines map to failure stages `timeout`, `assoc`, `dhcp`.
3. On DHCP bound the module installs the gateway and default router; on
   disconnect it removes the router.
4. Failure schedules a retry until the attempt budget is exhausted; the
   command thread receives the result event and sends the response (unless the
   join is a quiet boot join).

### 5.3 PPP data path

1. Dial validates Wi-Fi state, starts the PPP interface, writes `CONNECT` and
   switches the FSM to data mode.
2. Peer frames are consumed by the Zephyr PPP driver, which terminates LCP,
   IPCP and IPv4. The device address is `192.168.11.1`, the peer `192.168.11.2`.
3. IPv4 packets forwarded from PPP to Wi-Fi pass the NAT receive hook, which
   translates TCP/UDP/ICMP and assigns the Wi-Fi egress. Unmatched or failed
   translations are dropped by the send filter before they could loop back out
   PPP. Replies are reverse-translated and pass the filter.
4. NAT rules exist only while the link is running and Wi-Fi is up; teardown
   removes them while the peer `/32` route remains (no delete API).
5. On `PHASE_DEAD` the command thread stops RX and drains the FIFO, removes NAT
   rules, stops PPP, resets the application ring, reinstalls the AT callback and
   sends `NO CARRIER`.

### 5.4 Probe path

The command thread reserves the probe flight and starts the probe thread,
which resolves the Wi-Fi address/gateway, performs one non-blocking connect
bounded to 3 s, and posts the result. The command thread takes the result and
writes the `+NETTEST:` line; while running or pending, dial, join and further
probes answer `BUSY`.

### 5.5 LED path

State changes in the command thread (credentials awaited, join retries
exhausted, Wi-Fi up, PPP up, PPP lost) are mapped by pure logic to a pattern
and applied to the optional LED by the LED driver; the LED refresh also
queries boot Wi-Fi state once.

## 6. Deployment view

\dotfile "deployment.dot" "Deployment diagram"

| Element | Realisation |
|---|---|
| Application image | Zephyr application built for `esp32s3_devkitc/esp32s3/procpu` with `prj.conf`, `Kconfig`, `CMakeLists.txt`, `boards/esp32s3_devkitc_procpu.overlay`. |
| Console UART | Board default console (devicetree `zephyr,console`). |
| PPP UART | `uart1` with pinctrl and `current-speed` (115200) in the overlay; selected by `chosen { zephyr,ppp-uart = &uart1; }`. |
| Status LED | `gpio-leds` child with alias `esp-ppp-led` (provisional GPIO10, active high); optional. |
| Storage | `storage_partition` with Zephyr Settings over NVS (`CONFIG_SETTINGS_NVS=y`, `CONFIG_NVS=y`). |
| Network interfaces | Wi-Fi station (`netif:wifi`) and PPP (`NET_L2_PPP`), counted by `CONFIG_NET_IF_MAX_IPV4_COUNT=2` and `CONFIG_NET_IF_MAX_IPV6_COUNT=2`. |
| Test deployment | `native_sim/native/64` ztest apps with devicetree overlays; esp32sim virtual board with separate raw TCP endpoints for UART0 console (`--uart-tcp`) and UART1 modem/PPP (`--uart1-tcp`); host lwIP peer binary over those streams. |

## 7. Cross-cutting concerns

### 7.1 Error handling and failure policy

- Initialisation errors are checked: Wi-Fi, PPP and modem-control failures are
  fatal (error log, log flush, cold reboot); LED failure degrades silently to
  no-ops; NAT failure degrades to a warning and no NAT forwarding.
- Specific errno values are propagated from rule/route installation and logged;
  partial installs are cleaned up so retries can succeed.
- Peer link loss is signalled by Zephyr PPP events (`PHASE_DEAD`); the
  application never polls `net_if_down()` for recovery because it can return
  `-EAGAIN` against a silent peer.

### 7.2 Logging and diagnostics

Logging is component-scoped with one `LOG_MODULE_REGISTER` per file. Deferred
logging is used so fatal paths can flush. Diagnostic builds raise only the
module of interest and require deferred logging for NAT debug. Concrete
messages, diagnostic commands and troubleshooting guidance are in
[10-operations-and-diagnostics.md](10-operations-and-diagnostics.md).

### 7.3 Configuration and single source of truth

| Setting | Authoritative location |
|---|---|
| Board target | `board.txt` |
| Toolchain and Zephyr pins | `scripts/pins.env` |
| Hardware mapping (UART, pins, polarity) | `boards/esp32s3_devkitc_procpu.overlay` |
| Application Kconfig symbols | `Kconfig` |
| Firmware configuration | `prj.conf` (local overrides in untracked/local `prj.local.conf`) |
| Network topology constants | `Kconfig` (`ESP_PPP_SERVER_ADDR`, `ESP_PPP_PEER_ADDR`) |
| Host/test simulator settings | `tests/host/sim/config.py`, environment overrides |

### 7.4 Security

Security properties, trust boundaries and residual risks are in
[06-security-and-threat-model.md](06-security-and-threat-model.md). The
architecture treats the PPP UART as a trusted physical interface, stores
credentials in plaintext, has no PPP authentication and exposes an always-on
TCP connect probe.

### 7.5 Platform dependencies

The firmware relies on pinned Zephyr capabilities: PPP L2 server role with
IPCP address assignment, PPP management events, Wi-Fi station management and
DHCPv4, native IPv4 NAT with conntrack and packet filters, Settings over NVS,
devicetree overlays, and reboot. Verified symbols, source evidence and
behavioural constraints of the pinned tree are listed in
[04-software-design-description.md](04-software-design-description.md) section
"Platform dependencies".

## 8. Architecture rationale

| Choice | Alternatives considered | Rationale |
|---|---|---|
| Credentials entered over an AT command port on the PPP UART before dial | PPP PAP/CHAP authentication; separate configuration interface | The pinned PPP stack has no credential verifier or deferred accept hook, and a serial console prompt was removed from the baseline. An AT port reuses the peer-facing UART and keeps provisioning local to the trusted physical interface. |
| Native Zephyr IPv4 NAT (PPP to Wi-Fi) | Routed gateway with proxy-ARP; socket-level service proxy | The pinned tree provides a usable NAT implementation. The routed alternative lacks proxy-ARP support, and a socket proxy would require a fixed, owner-supplied service list. |
| No Zephyr fork; application-side mitigations | Patching the pinned Zephyr tree | Reproducibility and a clean pin are preferred; known driver gaps are handled in application code where possible and documented as limitations otherwise. |
| Hardware mapping in devicetree | Kconfig or C constants | Portability across board revisions, one authoritative place for pins/polarity/baud, and lint enforcement. |
| Single-CPU build with scheduler lock around dial start | Multi-CPU-safe locking; deferred PPP start | The pinned PPP start path can emit LCP frames before the application writes `CONNECT`; a scheduler lock across start, `CONNECT` and input reset guarantees ordering. The lock does not stop other CPUs, so SMP builds are rejected at compile time. |
| Password validation in one shared function for command and stored credentials | Separate parser and store rules | Prevents a malformed stored pair from bypassing command rules; 64-character hexadecimal PSKs are deliberately rejected for consistency. |
| Retry backoff as pure state module | Logic embedded in the Wi-Fi module | Retry arithmetic is unit-testable without drivers. |
| Best-effort credential persistence | Failing the join when save fails | The active session can proceed with the joined pair; the previous durable pair stays valid and the failure is logged without the secret. |
| Probe on its own 2048-byte thread | Blocking connect in the AT thread | A blocking socket connect would consume most of the AT thread stack and stall command handling for up to 3 s. |
| Loopback drop in an IPv4 send filter | Relying on NAT to always match | An untranslated forwarded packet keeps the ingress PPP interface and would leave back out PPP; the filter guarantees it is dropped. |

## 9. Architecture-to-requirements trace

| Quality attribute | Requirement | Architectural mechanism |
|---|---|---|
| Reliability | FR-03, FR-04, NFR-05 | Fatal vs degraded startup policy; error propagation and cleanup; idempotent init. |
| Determinism | NFR-02 | Join deadline, bounded connect, bounded retry budget. |
| Concurrency safety | NFR-04, NFR-01 | Single owner of UART, event queue hand-off, spinlock for ISR-shared ring, UP-only build assert. |
| Resource bounds | NFR-03 | Fixed thread stacks and 32-entry conntrack pool sized for observed peak. |
| Portability | CON-04, CON-05, CON-12, NFR-07 | Devicetree-only hardware, optional LED no-ops. |
| Testability | NFR-08 | Pure-logic split; native_sim and host tooling. |
| Security | NFR-06, CON-10, CON-11 | No secret logging, plaintext store accepted, always-on probe documented in threat model. |
