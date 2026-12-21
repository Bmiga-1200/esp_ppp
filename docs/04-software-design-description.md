# Software Design Description

## 1. Purpose and structure

This document describes the detailed design of the firmware modules, their
state, data and error handling, the verified behaviour of the pinned Zephyr
platform, and the rationale behind the design. Architecture views are in
[03-architecture-description.md](03-architecture-description.md); external
interfaces are in [05-interface-specification.md](05-interface-specification.md);
requirements are in [02-software-requirements.md](02-software-requirements.md).

## 2. Design conventions

- **Pure logic split.** Hardware-independent state and rules live in files
  without driver headers (`at_parser.c`, `modem_fsm.c`, `wifi_retry.c`,
  `cred_store.c` operations, `led_logic.c`, `nat_plan.c`, `netprobe_flight.c`,
  `str_util.h`). They are compiled directly by `native_sim` ztests.
- **Initialisation contract.** Each subsystem exposes `*_init()` that returns
  0 or a negative errno, is idempotent where re-entry is possible, and logs its
  own failures with context. `main()` applies the failure policy of FR-01–FR-04.
- **Single owner for hardware.** The command thread reconfigures the modem UART
  and applies LED state; other contexts post events.
- **Devicetree-only hardware.** All pins, UART selection and polarity come from
  devicetree macros; code compiles to no-ops when optional nodes are absent.
- **Configuration through Kconfig.** Application symbols are declared in
  `Kconfig` under `menu "esp_ppp"` with the `ESP_PPP_` prefix.

## 3. Module design

### 3.1 Boot and composition root (`src/main.c`)

Startup order and failure handling:

| Step | Call | Failure behaviour |
|---|---|---|
| 1 | `led_init()` | Continue; LED code degrades to no-ops. |
| 2 | `wifi_sta_init()` | Log `LOG_ERR` with error, `log_flush()`, `sys_reboot(SYS_REBOOT_COLD)`; later steps do not run. |
| 3 | `ppp_server_init()` | Same fatal policy. |
| 4 | `nat_init()` | Log `LOG_WRN` with error, continue in degraded mode without NAT forwarding. |
| 5 | `modem_control_init()` | Same fatal policy as step 2. |

`modem_control_init()` starts the command thread and posts the boot-join event
when stored credentials exist. `CONFIG_REBOOT=y` is required for
`sys_reboot()`; deferred logging makes the explicit flush necessary before a
fatal reboot.

### 3.2 Modem UART transport (`src/modem/modem_uart.c/.h`)

- Resolves the UART from the `zephyr,ppp-uart` chosen node; no baud rate or
  pin configuration in C (the UART driver reads `current-speed` from the node).
- The interrupt handler reads the hardware FIFO into a ring buffer sized
  `CONFIG_ESP_PPP_AT_RX_BUF_LEN` (129–4096, default 256; must hold a 128-byte
  line plus CR and headroom) and sets an overflow flag if full.
- One file-static `k_spinlock` protects ring put/get/reset and the overflow
  flag. The receive callback is invoked after releasing the lock. The overflow
  flag is read and cleared atomically (`*_overflow_take()`), removing the
  check-then-clear race with the ISR.
- RX control helpers: `reset_input()` clears the ring, line buffer and pending
  RX event; `rx_stop()` disables RX interrupts, updates the IRQ state and
  drains the hardware FIFO; `rx_start()` reinstalls the application callback
  and enables RX.
- Writes are synchronous UART writes used by the command thread only.

### 3.3 AT parser (`src/modem/at_parser.c/.h`)

- Parses a complete CR-terminated line (CR stripped), enforces the 128-byte
  limit, returns a parsed command with argument slices and validation errors.
- Command token comparison is ASCII case-insensitive; argument values are
  copied verbatim (case-sensitive).
- `AT+CWJAP` argument parsing accepts `"ssid","psk"`; SSID 1–32 bytes, PSK
  empty or 8–63 chars, rejects double-quote and backslash characters in either value, rejects an empty
  SSID with a non-empty PSK, rejects 64-character hexadecimal PSKs.
- `AT+NETTEST` parsing accepts only the exact token `AT+NETTEST` followed by
  `=` or end of line and validates `"&lt;ip&gt;",<port>` with `inet_pton` and port
  range.
- No driver includes; only standard C and `inet_pton`.

### 3.4 Modem state machine (`src/modem/modem_fsm.c/.h`)

A pure function of state, command and event inputs to actions and response
text. Inputs: parsed command, RX line events, join results, probe result,
link-down event, retry/deadline events. Outputs: modem actions (join,
disconnect, dial, stop PPP, probe start, credential save/rollback, LED refresh,
response emit) and a state transition.

**States.** Command mode, joining, data mode, plus the probe flight
(independent single-owner state in `netprobe_flight`). A quiet boot join is a
joining state that produces no unsolicited response until a user command
coalesces with it.

**Credential resolution for `AT+CWJAP`.**

| Stored pair | Arguments | Join in progress | Behaviour |
|---|---|---|---|
| Any | Non-empty, equals stored | No | Accept without a new join. |
| Any | Non-empty, equals stored | Same credentials | Wait for the join result (bounded) and accept or reject with it. |
| Any | Non-empty, differs from stored, or no stored pair | Any | Disconnect and join with the argument pair. On success replace stored pair; on failure keep the old pair. |
| Present | Empty (`""`) | No or same | Use stored credentials. |
| Absent | Empty (`""`) | — | Reject. |

**Duplicate join coalescing.** While joining with a given effective pair, a
matching `AT+CWJAP` does not start a second join and emits no immediate
response; the pending credential-store intent of the original request is kept.
When the join finishes, one `OK` or one failure frame plus `ERROR` answers all
coalesced requests. A user command coalescing into a quiet boot join clears
quiet mode so the shared outcome is sent once.

**Failure stages.** The join result carries a stage: `timeout` (driver connect
timeout or deadline without association), `assoc` (association failure) or
`dhcp` (associated without IPv4 at the deadline). A failed non-boot join
answers `+CWJAP:FAIL,<stage>` then `ERROR`.

**Dial and teardown.** Dial requires joined Wi-Fi. The FSM emits a dial action
and moves to data only after the PPP start action succeeds; a failure answers
`ERROR` and leaves the state in command mode. In data mode all parsed lines are
ignored. A link-dead event returns the FSM to command mode and emits a reclaim
action plus `NO CARRIER`.

**Probe gating.** While a probe is running or a result is pending, `AT+NETTEST`,
`ATD` and `AT+CWJAP` answer `BUSY`; all other commands behave normally.

### 3.5 Modem control (`src/modem/modem_control.c/.h`)

- Runs the command thread loop over an event queue. Events are batched per
  wake; a finished probe result is handled before RX bytes in the same batch so
  a result cannot be overwritten by a new command. Stale Wi-Fi events are
  cleared when a new join starts.
- Holds the authoritative FSM state, echo flag, response writer (CRLF framing),
  pending join credentials and the current join deadline.
- `ATD` execution (`start_ppp()`): calls `ppp_server_start()` first, holds
  `k_sched_lock()` across start, the `CONNECT` write and `reset_input()`, so
  the queued PPP-open work cannot write LCP bytes before `CONNECT`. On start
  failure it unlocks, writes `ERROR`, and stays in command mode without
  writing `CONNECT`. SMP builds are rejected with a compile-time assert.
- `PHASE_DEAD` handling: in data mode, `handle_phase_dead()` first calls
  `modem_uart_rx_stop()` (disable RX, drain FIFO) before `nat_stop()` and
  `ppp_server_stop()`, then emits the FSM reclaim action and `NO CARRIER`.
  A stray `PHASE_DEAD` outside data mode leaves command-mode RX untouched.
  Reclaim resets the ring/line state and reinstalls the AT callback.
- Boot Wi-Fi query: `query_boot_wifi_state()` queries the station once at init
  to derive `wifi_up` (`associated && IPv4 up`) for the LED state.
- Credentials: loads via `cred_store` at init; applies dev fallback only when
  the store is empty; saves new pair after a successful join and logs a
  non-secret error on save failure while answering `OK`; retains the old
  snapshot/durable pair.
- LED refresh: derives the LED state from credentials/retry exhaustion, Wi-Fi
  presence and PPP session presence, and applies it.
- Ztest-only hooks (`modem_control_test_*`) reset state, override deadlines and
  run the boot query; production paths do not depend on them.

### 3.6 Credential store (`src/modem/cred_store.c/.h`, `cred_store_settings.c`)

- `cred_store_validate_pair()` is the single validator shared by command
  parsing, committed credentials and loaded Settings values.
- RAM snapshot: SSID (max 32 bytes + terminator) and PSK (max 63 bytes +
  terminator), presence flags and an open-network representation (SSID with
  empty PSK). Invalid pairs return `-EINVAL`.
- Settings backend keys `esp_ppp/wifi/ssid` and `esp_ppp/wifi/psk`; calls
  `settings_subsys_init()` before any save; load uses a direct subtree load and
  honours callback errors rather than relying on the Settings return value.
- Save sequence handles the open-network case by deleting the PSK key (Settings
  treats a zero-length value as delete). A failed PSK write restores the old
  SSID (or deletes it if none existed) so the previous pair or open network
  remains; the original write error is preserved and returned.
- Load rejects oversized values, PSK-only storage, and semantically invalid
  pairs, clearing the snapshot. A plain SSID is a valid open network.
- Buffer wiping: loaded/staged PSK buffers are zeroed on all exit paths.

### 3.7 Wi-Fi station (`src/net/wifi_sta.c/.h`) and retry state (`src/net/wifi_retry.c/.h`)

- Join parameters: 2.4 GHz band, connect timeout 30 s
  (`WIFI_STA_CONNECT_TIMEOUT_S`), security `WIFI_SECURITY_TYPE_NONE` for an
  empty PSK and `WIFI_SECURITY_TYPE_PSK` otherwise. The module owns copies of
  SSID/PSK (bounded) so asynchronous retry work never references caller
  buffers.
- Deadline: 45 s (`WIFI_STA_JOIN_DEADLINE_MS` = 30 s connect + 15 s DHCP
  grace). On expiry the station status is sampled before disconnect to
  classify `dhcp` (associated, no IPv4) versus `timeout`.
- Driver failure mapping: `WIFI_STATUS_CONN_TIMEOUT` → `timeout`; other
  failures → `assoc`.
- Retry state (`wifi_retry`): pure state with attempts, maximum attempts
  (`CONFIG_ESP_PPP_WIFI_MAX_RETRY`, default 5) and delay = attempt × 1000 ms;
  returns 0 once the budget is reached. Every `wifi_sta_join()` cancels pending
  retry work and re-initialises the budget; `wifi_sta_disconnect_iface()` also
  cancels pending retry work.
- Status query (`wifi_sta_query()`) requests interface status; state
  `>= WIFI_STATE_ASSOCIATED` counts as associated, plus the preferred IPv4
  address. Gateway is returned in dotted-quad form or `0.0.0.0`.
- DHCP handling: on `NET_EVENT_IPV4_DHCP_BOUND` install the interface gateway
  and add a default router with the lease lifetime (clamp > 65535 to 65535;
  0 and `UINT32_MAX` map to 0 = never expires). Remove the previous installed
  router first so renewals do not stack; on
  `NET_EVENT_WIFI_DISCONNECT_RESULT` remove it. Router removal compares the
  stored gateway address because default-router lookup ignores the address
  match.
- Event handler guard: `cb->info` is checked for `NULL` before use.
- `wifi_sta_init()` is idempotent; shared state is protected by a mutex; router
  errors are logged; query output struct is zeroed before use.

### 3.8 PPP server (`src/net/ppp_server.c/.h`)

- `ppp_server_init()` adds the server address (`CONFIG_ESP_PPP_SERVER_ADDR`,
  default `192.168.11.1`) with a `/32` netmask, subscribes to PPP management
  events, and is idempotent.
- `ppp_server_start()` brings the interface down if it is up, then calls
  `net_if_up()`; `-EALREADY` is tolerated. `USER` interface up restarts L2 and
  LCP; the same interface object is reused across sessions.
- `ppp_server_stop()` calls `net_if_down()`. Against a silent peer with carrier
  up this can return `-EAGAIN` without stopping PPP; recovery is therefore
  driven by `PHASE_DEAD`, not by interface-down.
- The PPP event callback never touches the UART: on `NET_EVENT_PPP_PHASE_DEAD`
  it invokes the registered callback, which posts an event to the command
  thread.
- Network interface auto-start is disabled (`CONFIG_PPP_NET_IF_NO_AUTO_START=y`)
  so LCP starts only on dial.

### 3.9 NAT (`src/net/nat.c/.h`, `nat_plan.c`)

- **Init (idempotent):** installs two IPv4 send-filter rules — drop an
  untranslated forwarded packet that would exit PPP back to the peer, and an
  explicit accept-all terminator (required because a non-matching packet ends
  in `NET_DROP` at the filter layer) — and registers exactly two net_mgmt
  callbacks: `nat_cb` for `NET_EVENT_PPP_PHASE_RUNNING` / `PHASE_DEAD` and
  `nat_if_cb` for `NET_EVENT_IF_UP` / `IF_DOWN`. Zephyr requires the callback
  mask's layer code to equal the event layer code, so PPP events and interface
  events cannot share one mask.
- **Install (`nat_install_locked`):** guards the Wi-Fi interface, adds the peer
  `/32` route on the PPP interface (lifetime `UINT32_MAX`; idempotent, no delete
  API, reused across dials), then installs three NAT rules from `nat_plan` for
  TCP, UDP and ICMP, input PPP, output Wi-Fi, source server `/24`, priority 5.
  The rule pool has exactly three slots; teardown walks the array backwards.
- **Failure handling:** returns the specific errno (`-ENODEV`, route add or
  rule add error); on failure deletes rules installed in that attempt and
  clears active/interface indices so a later start or event retry installs all
  three rules. Event failures are logged with event context.
- **Lifecycle:** start sets a "wanted" flag then installs; install on
  `PHASE_RUNNING`; remove on `PHASE_DEAD` and on Wi-Fi `IF_DOWN`; reinstall on
  Wi-Fi `IF_UP` when wanted. `nat_stop()` clears wanted and removes rules.
  `nat_lock` is statically initialised so pre-init or degraded-mode calls are
  safe.
- **Send filter drop:** drops only when the packet is IPv4, NAT is active,
  forwarding is set, egress is PPP, destination is not a local device address,
  and source is inside the PPP `/24`. Translated replies egress PPP with an
  external source address and pass.
- **Diagnostics:** under `CONFIG_NET_IPV4_LOG_LEVEL_DBG` the module raises its
  own log level and logs forwarded IPv4 TCP/UDP post-NAT tuples and drops;
  compiled out in release builds.
- **Conntrack limits:** 32 entries (`CONFIG_NET_IPV4_CONN_TRACK_MAX_NUM=32`),
  default entry timeouts 5 s unreplied / 60 s replied, no FIN/RST release and
  no per-entry clear API. Sizing rationale: the upstream default of 10 filled
  under an observed burst of 11 concurrent flows; 32 gives headroom at a cost
  of +1408 B DRAM and no flash change. A burst above 32 fails until entries
  expire.

### 3.10 TCP probe (`src/net/netprobe.c/.h`, `netprobe_flight.c`)

- `netprobe_init()` is idempotent, creates the 2048-byte static probe thread
  and the flight state.
- `netprobe_start(ip, port)` validates the IP string and port, resolves the
  preferred Wi-Fi IPv4 address (`NO_IP`) and gateway (`NO_GATEWAY`), refuses a
  non-IDLE flight, sets non-blocking mode on the socket (checking the return
  value), and bounds the connect with `zsock_poll()` to 3 s.
- Result reasons: `OK`, `NO_IP`, `NO_GATEWAY`, `CONNECT_TIMEOUT`,
  `CONNECT_REFUSED`, `CONNECT_FAILED`, `BAD_ARGS`.
- Flight state machine (`netprobe_flight`): IDLE → RUNNING (`begin`) → DONE
  (finish) → IDLE (`take`); `is_busy()` covers RUNNING and DONE so a pending
  result cannot be overwritten. `connect(NULL, ...)` is rejected with
  `CONNECT_FAILED`.
- The command thread reads a pending result before RX bytes in the same wake
  batch.

### 3.11 LED (`src/led/led.c/.h`, `led_logic.c/.h`)

- `led_logic.c` is a pure mapping from state to pattern:
  `AWAIT_CREDS` or retry exhausted → fast blink; Wi-Fi up without PPP → slow
  blink; PPP connected → solid; PPP lost with Wi-Fi up → slow blink.
  Timings from `CONFIG_ESP_PPP_LED_FAST_MS` (100) and
  `CONFIG_ESP_PPP_LED_SLOW_MS` (500).
- `led.c` is compiled against `DT_HAS_ALIAS(esp_ppp_led)` and the node's
  `status = "okay"`; otherwise all entry points are no-ops. It tracks readiness
  (init success) so a state change after a failed init never starts an
  uninitialised timer, and stops the timer before changing the pattern.
- A `CONFIG_ZTEST` reset hook is declared in `led.h`; the LED integration test
  drives the native_sim `gpio0` emulation controller and observes the output
  via `gpio_emul_output_get_dt()`.

### 3.12 Shared helper (`src/str_util.h`)

Bounded string copy that always terminates and reports truncation as an
error; used by credential and Wi-Fi buffer handling.

## 4. State and data design

### 4.1 Modem session state

\dotfile "modem-state.dot" "Modem session state machine"

States: `COMMAND`, `JOINING`, `DATA`. Events: RX line, join success/failure,
join-deadline expiry, link-dead, probe result, retry expiry.

| State | Event | Transition / action |
|---|---|---|
| COMMAND | Valid `AT+CWJAP` needing join | JOINING; reset retry budget; start join |
| COMMAND | `ATD` / `ATDT` when Wi-Fi joined | Stay COMMAND on PPP start failure (`ERROR`); on success write `CONNECT`, reset input, → DATA |
| COMMAND | `AT+NETTEST` valid | Start probe; probe state independent; busy gating applies while running/pending |
| COMMAND | `AT+CWJAP?` | Respond with assoc, IP-up and gateway |
| JOINING | Matching `AT+CWJAP` | Coalesce; no immediate response |
| JOINING | Differing `AT+CWJAP` | Disconnect and replace join |
| JOINING | Join success | Persist credentials if new pair; → COMMAND; `OK` unless quiet state |
| JOINING | Join failure/retry exhausted | `+CWJAP:FAIL,<stage>` + `ERROR` (non-quiet); → COMMAND / failed state |
| JOINING | `AT+CWJAP?` | Respond; `ATD` answers `NO CARRIER`; others `BUSY` |
| DATA | `PHASE_DEAD` / carrier loss | Stop RX/drain, `nat_stop()`, `ppp_server_stop()`, reclaim UART, → COMMAND, send `NO CARRIER` |
| DATA | Any AT line | Ignored (PPP payload) |

### 4.2 Wi-Fi retry state

`IDLE` → `JOINING` → on failure increment attempt and schedule a delayed retry
(attempt × 1000 ms) while attempts < max; at max emit `EXHAUSTED` and enter
the failed state. A new join reinitialises the state; disconnect cancels pending
work.

### 4.3 Probe flight state

`IDLE` —`begin()`→ `RUNNING` —`finish(result)`→ `DONE` —`take()`→ `IDLE`.
`begin()` is refused in RUNNING and DONE. Busy = RUNNING or DONE.

### 4.4 NAT lifecycle state

`INACTIVE` → (want + running) → `INSTALLED` (3 rules). Events:
`PHASE_RUNNING` installs; `PHASE_DEAD` and `IF_DOWN` remove; `IF_UP` reinstalls
if wanted; failed install cleans up and leaves `INACTIVE` with wanted flag
preserved for retry. The peer `/32` route is independent of this state and
persists.

### 4.5 LED state

`AWAIT_CREDS`, `WIFI_READY`, `PPP_UP`, `PPP_LOST` (with Wi-Fi up). Pattern
selection and timing as in section 3.11.

### 4.6 Resource budget

| Resource | Size / source |
|---|---|
| AT command thread stack | `CONFIG_ESP_PPP_AT_THREAD_STACK_SIZE` = 2048 bytes (default) |
| Probe thread stack | Static 2048 bytes |
| AT RX ring | `CONFIG_ESP_PPP_AT_RX_BUF_LEN` = 256 bytes default (range 129–4096) |
| Measured static AT path frames | ~ 960 B worst chain (command thread 224 + line processing 304 + action run 224 + logging 208), leaving ~ 1088 B |
| Measured static probe frames | ~ 1008 B worst case; own thread |
| NAT conntrack pool | 32 entries; +1408 B DRAM versus default 10; no flash cost |
| NAT rule pool | Exactly 3 rule slots |

Stack figures are conservative static bounds from `CONFIG_STACK_USAGE`
(`.su`) output, not runtime high-water marks; the ESP32 target has no runtime
thread high-water measurement in this setup.

## 5. Error handling and logging design

- All return codes are checked; failures are logged with context (error code,
  event name, SSID where applicable) and never with the PSK.
- Fatal init failures flush deferred logging before `sys_reboot()`.
- Logging modules: one `LOG_MODULE_REGISTER` per source file. The NAT module
  raises its own level under IPv4 debug only for the diagnostic build.
- Peer-visible errors map to AT error classes (`ERROR`, `+CWJAP:FAIL,<stage>`,
  `+NETTEST:FAIL,<reason>`, `NO CARRIER`, `BUSY`).

## 6. Concurrency and locking design

- Command thread event queue is the only cross-context hand-off into modem
  logic; senders never mutate modem state directly.
- `modem_uart` spinlock: ring and overflow only; RX callback outside the lock.
- `start_ppp()` scheduler lock: prevents preemption by other threads on the
  current CPU across PPP start, `CONNECT` write and input reset; requires UP
  builds (compile-time assert).
- Wi-Fi module mutex protects its shared state; NAT lock statically initialised
  protects rule state; LED state guarded by readiness and timer ordering.
- Ztest runs cases alphabetically and tests share the global conntrack table:
  tests wait out the 5 s unreply timeout or ensure free slots before adding
  flows.

## 7. Platform dependencies and verified facts

The following facts were verified in the pinned Zephyr tree described in
[07-build-and-environment.md](07-build-and-environment.md). Paths are relative
to the repository root and include the `zephyr/zephyr/` prefix. Re-verify when
the pin changes.

| Area | Verified capability / constraint | Evidence |
|---|---|---|
| PPP L2 and UART | Enabled by `NET_L2_PPP`, `NET_NATIVE` and a ready chosen UART (`zephyr,ppp-uart`). The driver reads no baud or pinctrl property from the chosen node; baud lives on the UART node. | `zephyr/zephyr/drivers/net/ppp.c`, `zephyr/zephyr/drivers/net/Kconfig` |
| PPP UART ownership | Driver installs its UART callback at `ppp_start()`, disables and flushes RX, then enables it. `ppp_stop()` leaves RX enabled and the callback installed in IRQ mode. ESP32 UART has one callback slot; `CONFIG_UART_EXCLUSIVE_API_CALLBACKS` clears the async callback when the IRQ callback is installed. | `drivers/net/ppp.c`, `drivers/serial/uart_esp32.c`, `drivers/serial/Kconfig` |
| PPP static RX ring | `ppp_driver_init()` initialises the static `rx_ringbuf` once; neither `ppp_start()` nor `ppp_stop()` resets it, so late bytes can persist across sessions; not clearable through a public API. | `drivers/net/ppp.c` |
| PPP server and IPCP | Server role and IPCP address assignment work; the device's `0.0.0.0` IPCP offer is expected and servers real pppd 2.4.9 (one restart timeout ~ 3 s before command mode returns after graceful termination). | `subsys/net/l2/ppp/ipcp.c`, `lcp.c` |
| PAP / CHAP | PAP has fixed blank credentials and no verifier/deferred accept hook; CHAP is declarations only. `CONFIG_NET_L2_PPP_PAP` remains disabled. | `subsys/net/l2/ppp/Kconfig`, `pap.c`, `lcp.c`, `misc.c` |
| LCP echo and PPP events | Device answers Echo-Requests but cannot originate keepalives (no Kconfig; shell ping only under `CONFIG_NET_SHELL`). PPP events require `CONFIG_NET_L2_PPP_MGMT=y`; `CARRIER_OFF` is not emitted on peer hang-up, `PHASE_DEAD` is. | `subsys/net/l2/ppp/fsm.c`, `lcp.c`, `ppp_l2.c`, `ppp_mgmt.c`, `Kconfig` |
| Wi-Fi station and events | Station management requests and connect/disconnect/status events exist; the ESP32 driver reports connect success only after DHCP binds; connect timeout is in seconds (0 disables); association timeout arrives as a connect-result status. | `include/zephyr/net/wifi_mgmt.h`, `wifi.h`, board DTS |
| DHCP and routing | DHCPv4 stores the gateway only as a value; forwarding needs a default router entry. Route lookup checks route table, on-link, then default router; a default-router match returns no route, keeping the ingress interface unless NAT or a route changed it. | `subsys/net/lib/dhcpv4/dhcpv4.c`, `subsys/net/ip/route_ipv4.c`, `ipv4.c` |
| IPv4 NAT | Depends on `NET_IPV4_FORWARDING` and selects `EXPERIMENTAL`, `NET_PKT_FILTER` and the IPv4 hook. NAT runs as an IPv4 receive rule; SNAT sets egress Wi-Fi, DNAT sets egress PPP. Defaults: 10 conntrack entries, 3 rule slots; timeouts 5 s unreply / 60 s reply; no FIN/RST release, no entry-clear or route-delete API. Project sets conntrack to 32. | `subsys/net/ip/Kconfig.ipv4`, `include/zephyr/net/ipv4_nat.h`, `ipv4_nat.c`, `ipv4.c` |
| NAT data path and filter | An untranslated forwarded packet keeps the ingress PPP interface and loops out PPP; the send filter runs before TX after egress selection and a non-match verdict is `NET_DROP`, so an accept-all terminator is required. | `subsys/net/ip/ipv4_nat.c`, `ipv4.c`, `subsys/net/pkt_filter/base.c` |
| net_mgmt callback dispatch | Callback dispatch requires the event layer and layer code to equal the callback mask fields; PPP events (layer 0x0B) and interface events (layer 0x01) cannot share a mask. | `subsys/net/ip/net_mgmt.c` |
| IPv6 defaults | `NET_IPV6` defaults on in the pin, so `CONFIG_NET_IF_MAX_IPV6_COUNT=2` is active configuration sizing addresses for both interfaces. | `subsys/net/ip/Kconfig.ipv6`, `net_if.c` |
| Settings backend | `settings_subsys_init()` is required before save; `settings_load_subtree_direct()` ignores callback load errors, so callbacks must record and return their own error; `settings_save_one()` writes one key at a time, so multi-key save needs manual rollback; a zero-length value deletes the key. Storage partition 192 KiB. | `subsys/settings/src/settings_store.c`, `include/zephyr/settings/settings.h`, board partition DTS |
| Reboot | `sys_reboot()` is `FUNC_NORETURN`, compiled only with `CONFIG_REBOOT=y` (project sets it). ESP32-S3 calls `esp_restart()`; deferred logging requires `log_flush()` before reboot. | `include/zephyr/sys/reboot.h`, `lib/os/Kconfig`, `soc/espressif/esp32s3/soc.c` |
| Scheduler lock | `k_sched_lock()` prevents preemption by other threads on the current CPU only and does not prevent other CPUs; a blocking call can still switch the thread out. `CONFIG_SMP` is unsupported on `native_sim/native/64`. | `include/zephyr/kernel.h`, `kernel/scheduler.c`, `kernel/smp/Kconfig` |
| Wi-Fi status query | `NET_REQUEST_WIFI_IFACE_STATUS` calls the driver op; `WIFI_STATE_ASSOCIATED` and above counts as associated. | `include/zephyr/net/wifi_mgmt.h`, `subsys/net/l2/wifi/wifi_mgmt.c` |
| native_sim support | `uart1` enabled in a `native_sim_native_64.overlay`; PTY supports IRQ and async; PTY timing is not ESP32 FIFO timing. `vnd,serial` fake supports IRQ-driven RX, FIFO and overflow tests. | `boards/native/native_sim/`, `drivers/serial/serial_test.c`, `tests/integration/ppp_server/boards/` |

## 8. Design rationale and engineering constraints

These constraints are consequences of the pinned platform and the chosen
architecture. They must be respected by future changes.

- **Ordering around dial.** `ppp_server_start()` switches the UART and queues
  `NET_EVENT_IF_UP` work that opens LCP on the PPP TX thread. `start_ppp()`
  holds `k_sched_lock()` across the start call, the `CONNECT` write and
  `reset_input()` so LCP bytes cannot precede `CONNECT`. Enabling PPP RX before
  `CONNECT` is not sufficient. A blocking call while locked can still switch
  the thread out; normal dial enters with the interface down, so start does
  not block. A redial needs `net_if_down()`/`net_if_up()` because LCP opens
  only on `NET_EVENT_IF_UP`.
- **Reclaim path.** `ppp_stop()` does not restore the application callback;
  reclaim must disable RX, drain the FIFO and reinstall the callback. The
  driver's static RX ring is not resettable; late bytes across sessions are a
  documented residual limitation, mitigated by stopping RX early in
  `handle_phase_dead()`.
- **Silent peer behaviour.** `net_if_down()` can return `-EAGAIN` without
  calling `ppp_stop()`, so recovery is driven by `PHASE_DEAD`. A peer that dies
  silently in data mode keeps the device in data mode until a peer
  Terminate-Request or power-cycle (no `+++` escape, `ATH` ignored in data
  mode, no device keepalive).
- **Redial settle.** Zephyr's LCP STOPPING timer fires about 3 s after the
  first phase-dead event and silently kills an early redial. The live
  two-session test waits about 4.5 s after "PPP link dead"; the hardware runner
  waits 5.0 s after `NO CARRIER` and retries `ATE0` for up to 20 s. Optional
  real pppd sessions need about 20 s after hang-up.
- **Wi-Fi timing.** Connect timeout 30 s plus DHCP grace 15 s; without the
  grace a DHCP stall would leave the state in joining forever. Association and
  DHCP failures differ in observable station state; sample the status on
  deadline.
- **Credential save semantics.** Save only after a successful join with new
  credentials; on save failure keep the previous snapshot; never log PSK; dev
  credentials seed RAM only. `settings_load_subtree_direct()` callback errors
  must be captured manually.
- **DHCP router.** Off-link forwarding needs a default router installed on
  DHCP bind and removed on disconnect; renewals replace the previous router.
  The PPP `/32` route wins over the default router.
- **NAT behaviour.** NAT is experimental: non-NAT protocols and a full pool
  produce no translation and without the send filter would loop out PPP; the
  filter drops them. The rule pool has exactly three slots. In the observed
  burst 11 concurrent flows filled the upstream default of 10; the 32-entry
  pool adds +1408 B DRAM and no flash. Closed flows do not free slots early;
  entries can be held up to 60 s and matching packets refresh the timer. Do not
  touch the private conntrack table or patch the tree to free entries. The
  peer `/32` route has no delete API and is reused.
- **Send filter.** Always keep the explicit accept-all terminator; only
  forwarded packets carry a translation; the diagnostic tuple log is gated on
  forwarding so local traffic such as DHCP discover does not appear.
- **Wi-Fi debug and logging.** Native_sim with immediate logging and IPv4 debug
  crashed in the NAT investigation; use deferred logging for NAT debug
  (`make nat-diag-build`); `make diag-build` is the Wi-Fi join diagnostic and
  uses immediate logging. Both overwrite the normal build.
- **Test environment specifics.** Tests bind host-local services on `0.0.0.0`
  and target a non-loopback host IPv4 because esp32sim cannot forward to
  `127.0.0.1`; `tests/host/sim/live.py` fails NAT tests on a loopback host IP
  unless overridden. esp32sim answers ICMP echo for any forwarded address, so
  the ping-timeout test targets the peer PPP address which the loopback filter
  drops. Simulator console and modem streams must stay separate (`--uart-tcp`
  and `--uart1-tcp`, never `--console all`); wait for the console marker before
  modem commands and retry `ATE0` until `OK` because bytes sent before UART1
  initialises are dropped. The simulator's `--buslog` provides GPIO timing
  (50 ms fast and 250 ms slow half-periods expected).
- **Diagnostic traffic log limits.** Host-side connection logging by polling
  misses connections shorter than the poll interval; runtime evidence comes
  from device logs and the NAT tuple line instead.

## 9. Traceability summary

The requirement-to-verification matrix is in [08-test-plan.md](08-test-plan.md).
Every functional requirement maps to at least one automated suite (unit,
integration, host, live or proof) except the hardware-only acceptance rows
T1–T12, which remain owner-run.
