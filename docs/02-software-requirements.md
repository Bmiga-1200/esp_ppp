# Software Requirements Specification

## 1. Purpose and conventions

This document states the functional and non-functional requirements for the
`esp_ppp` firmware, its constraints and assumptions. Requirements use the
following identifiers and are verified by the test levels and acceptance tests
defined in [08-test-plan.md](08-test-plan.md) and
[09-acceptance-procedure.md](09-acceptance-procedure.md).

| Prefix | Meaning |
|---|---|
| `FR-nn` | Functional requirement |
| `NFR-nn` | Non-functional requirement |
| `CON-nn` | Constraint |
| `AS-nn` | Assumption |
| `T-n` | Owner-run hardware acceptance test |
| `SEC-nn` | Security requirement (see [06-security-and-threat-model.md](06-security-and-threat-model.md)) |

Verification codes: `UT` unit ztest, `IT` integration ztest, `HS` host Python
test, `LS` live esp32sim test, `LP` lwIP proof test, `HW` owner-run hardware
acceptance test, `INS` inspection of configuration, devicetree or generated
artifacts. These map to the verification suite identifiers `VS-UT`, `VS-IT`,
`VS-HS`, `VS-LS`, `VS-LP` and `VS-HW` defined in
[08-test-plan.md](08-test-plan.md).

## 2. Functional requirements

### 2.1 Initialisation and failure handling

| ID | Requirement | Verification |
|---|---|---|
| FR-01 | On boot the firmware shall initialise, in order, the status LED, Wi-Fi station, PPP server, NAT and modem control. | IT |
| FR-02 | A failure of the LED initialisation shall not prevent startup; the LED becomes a no-op. | IT, INS |
| FR-03 | A failure of Wi-Fi station, PPP server or modem-control initialisation shall log an error with the error code, flush the log, and cold-reboot the device without running later initialisation steps. | IT, HS |
| FR-04 | A failure of NAT initialisation shall log a warning and continue startup in a degraded mode in which Wi-Fi, PPP and the AT command port work but NAT forwarding is unavailable. | IT |
| FR-05 | If stored Wi-Fi credentials exist at boot, the device shall join Wi-Fi in the command thread before any dial-in and shall send no unsolicited response for that join. | IT, LS, HW (T5) |
| FR-06 | If no stored credentials exist but development credentials are configured, the device shall seed them in RAM only, join at boot, and never persist them. | IT, HS |

### 2.2 AT command port and modem control

| ID | Requirement | Verification |
|---|---|---|
| FR-07 | Before PPP starts and after every PPP teardown, the PPP UART shall operate as a CR-terminated, CRLF-framed AT command port with echo enabled by default. | UT, IT, LS |
| FR-08 | The command letters shall be case-insensitive; SSID and PSK values shall be case-sensitive and shall never be case-converted. | UT, LS |
| FR-09 | A command line longer than 128 bytes shall answer `ERROR`; empty lines and unknown commands shall answer `ERROR`. | UT, IT |
| FR-10 | The firmware shall implement `AT`, `ATE0`, `ATE1`, `ATI`, `ATZ`, `AT+CWJAP="<ssid>","<psk>"`, `AT+CWJAP?`, `ATD*99#`, `ATDT ppp`, `ATH` and `AT+NETTEST="&lt;ip&gt;",<port>` with the behaviour specified in [05-interface-specification.md](05-interface-specification.md). | UT, IT, LS |
| FR-11 | While a join is in progress, `AT+CWJAP?` shall answer and `ATD` shall answer `NO CARRIER`; other commands shall answer `BUSY`. | UT, IT, LS |
| FR-12 | In data mode, AT commands shall not be interpreted; the peer's PPP payload is passed through and `ATH` has no effect. | IT, LS, HW (T12) |
| FR-13 | Every join failure shall be reported as `+CWJAP:FAIL,<stage>` followed by `ERROR`, with stage `timeout`, `assoc` or `dhcp`. | UT, IT |
| FR-14 | `AT+CWJAP?` shall answer `+CWJAP:<assoc>,<ip_up>,<gw>` followed by `OK` in command and joining states, where `<gw>` is the Wi-Fi gateway or `0.0.0.0` when none is set. | UT, IT, LS |
| FR-15 | `ATD*99#` and `ATDT ppp` shall answer `NO CARRIER` when Wi-Fi is not joined, and `ERROR` (staying in command mode) when PPP startup fails. | UT, IT, LS, HW (T4b, T9, T10) |
| FR-16 | On a successful dial, the firmware shall answer `CONNECT` (and never `ERROR`) and shall emit no PPP byte before `CONNECT`. | IT, LS |
| FR-17 | Duplicate join coalescing: while a join is in progress, a matching `AT+CWJAP` shall not answer immediately and shall not start a second join; a single eventual success or failure response shall answer all coalesced requests and preserve the pending credential-store intent. | UT, IT |
| FR-18 | A differing `AT+CWJAP` while joining shall replace the join. | UT, IT |

### 2.3 Wi-Fi credentials, validation and persistence

| ID | Requirement | Verification |
|---|---|---|
| FR-19 | SSID shall be 1–32 bytes. A non-empty PSK shall be 8–63 characters. An empty PSK with a valid SSID denotes an open network. | UT, IT, LS |
| FR-20 | Double-quote and backslash characters in SSID or PSK shall be rejected. 64-character hexadecimal PSKs shall be rejected. | UT, IT |
| FR-21 | Empty `AT+CWJAP` arguments shall reuse stored credentials; with no stored credentials the command shall fail. | UT, IT |
| FR-22 | Stored credentials shall replace the previous pair only after a successful join with new credentials; a failed join shall keep the previous pair. | UT, IT |
| FR-23 | Credentials shall be stored in Zephyr Settings/NVS under `esp_ppp/wifi/ssid` and `esp_ppp/wifi/psk`; plaintext storage at rest is accepted. | IT, INS |
| FR-24 | Credential loading shall apply the same validation as `AT+CWJAP`; invalid stored pairs shall be rejected and treated as no stored credentials. | UT, IT |
| FR-25 | Persistence after a successful join shall be best-effort: a storage write failure shall log the error and SSID (never the PSK), `AT+CWJAP` shall still answer `OK`, the active session keeps the joined pair, and the previous durable pair remains until a later successful save. | UT, IT |
| FR-26 | A partial credential write shall roll back so that the previous SSID/PSK pair or previous open-network state remains stored. An empty PSK shall delete the PSK key. | IT |
| FR-27 | Wi-Fi join failures shall be retried up to `CONFIG_ESP_PPP_WIFI_MAX_RETRY` (default 5) attempts with a delay of attempt × 1000 ms. Every new join shall reset the retry budget and cancel pending retry work; exhaustion shall enter the failed state. | UT, IT |
| FR-28 | A join shall be bounded by a 30 s connect timeout plus a 15 s DHCP grace period (45 s deadline); on expiry the firmware shall disconnect and classify the failure as association or DHCP using the station status. | IT |
| FR-29 | On DHCP bind, the firmware shall set the interface gateway and install a default router with the lease lifetime (clamped to 65535 s, 0 or `UINT32_MAX` meaning never expires), replacing any previously installed router; it shall remove the router on Wi-Fi disconnect. | UT |

### 2.4 TCP reachability probe

| ID | Requirement | Verification |
|---|---|---|
| FR-30 | `AT+NETTEST="&lt;ip&gt;",<port>` shall be accepted only as the exact command token followed by `=` or end of line, and only in command mode; other suffixes are unknown commands. | UT, IT |
| FR-31 | The probe shall run one non-blocking TCP connect over Wi-Fi with a 3 s bound on its own thread and shall not touch the PPP interface or NAT rules. | UT, IT, LS |
| FR-32 | The result shall be `+NETTEST:OK` followed by `OK`, or `+NETTEST:FAIL,<reason>` followed by `ERROR`, with reasons `NO_IP`, `NO_GATEWAY`, `CONNECT_TIMEOUT`, `CONNECT_REFUSED`, `CONNECT_FAILED`, `BAD_ARGS`. A result shall never be silently dropped. | UT, IT, LS |
| FR-33 | While a probe is running or its result is pending, `AT+NETTEST`, `ATD` and `AT+CWJAP` shall answer `BUSY`; one probe runs at a time. | UT, IT, HS, LS |

### 2.5 PPP link

| ID | Requirement | Verification |
|---|---|---|
| FR-34 | The device shall act as the PPP server on the PPP UART. It shall serve address `CONFIG_ESP_PPP_SERVER_ADDR` (default `192.168.11.1`) to a peer at `CONFIG_ESP_PPP_PEER_ADDR` (default `192.168.11.2`) and shall not negotiate DNS or require PAP/CHAP. | IT, LP, HW (T3, T4) |
| FR-35 | The PPP interface shall be started only by dial-up (`CONFIG_PPP_NET_IF_NO_AUTO_START`). | INS, LS |
| FR-36 | On graceful peer termination or carrier loss, the firmware shall leave data mode, reclaim the UART for AT commands, remove NAT rules, stop PPP, and send `NO CARRIER`; a redial shall work without a reboot. | IT, LS, HW (T7b, T11) |
| FR-37 | The firmware shall answer LCP Echo-Requests but is not required to originate them; keepalive is peer-driven. | INS, HW (T11, T12) |
| FR-38 | The PPP peer `/32` route shall be added on the PPP interface and reused across sessions; it may persist after teardown or a failed install because the pinned stack offers no delete API. | UT, IT, INS |

### 2.6 NAT forwarding

| ID | Requirement | Verification |
|---|---|---|
| FR-39 | NAT rules shall be installed for TCP, UDP and ICMP from the PPP interface to the Wi-Fi interface when the PPP phase reaches `NET_EVENT_PPP_PHASE_RUNNING`, removed on `PHASE_DEAD` and on Wi-Fi interface down, and re-installed on Wi-Fi interface up when NAT is wanted. | UT, IT, LS, HW (T7) |
| FR-40 | NAT initialisation shall be idempotent; callbacks and the packet filter shall be installed once, and failed rule or route installation shall report the specific error, remove any rules installed in that attempt and clear state so a retry can succeed. | IT |
| FR-41 | The IPv4 conntrack pool shall hold 32 entries; matching packets shall refresh entries. Entries expire only by the stack timeouts (5 s unreplied, 60 s replied); FIN/RST do not free entries. | UT, INS |
| FR-42 | A forwarded packet whose NAT translation fails or whose protocol is not TCP/UDP/ICMP shall be dropped before it can leave the PPP interface again; translated replies and non-forwarded traffic shall pass. | UT, IT, LS |
| FR-43 | NAT diagnostics shall be compiled out of release builds and enabled only by the diagnostic build configuration. | INS |

### 2.7 Status LED

| ID | Requirement | Verification |
|---|---|---|
| FR-44 | The optional status LED shall show: fast blink (100 ms) while awaiting credentials or after join retries are exhausted; slow blink (500 ms) while Wi-Fi is joined with no PPP session or after PPP link loss; solid on while PPP is connected. | UT, IT, LS, HW (T6b) |
| FR-45 | The LED pin and polarity shall come only from devicetree through alias `esp-ppp-led`; when the alias is absent or the node disabled, the LED code shall compile to no-ops and the firmware shall build and run without errors. | IT, HS, HW (T6) |
| FR-46 | LED blink timings shall come from `CONFIG_ESP_PPP_LED_FAST_MS` and `CONFIG_ESP_PPP_LED_SLOW_MS`. | INS, UT |

### 2.8 Observability and diagnostics

| ID | Requirement | Verification |
|---|---|---|
| FR-47 | Logging shall use Zephyr logging with one module registration per source file; no secrets (PSK) shall be logged in any build. | INS, HS |
| FR-48 | The firmware shall provide diagnostic build configurations for Wi-Fi join and NAT tuple diagnosis, with release log level preserved; diagnostic builds overwrite the normal build and are restored by a pristine rebuild. | INS, HS |
| FR-49 | For forwarded IPv4 TCP/UDP packets with NAT debug enabled, the NAT module shall log the post-NAT tuple and log dropped untranslated forwards. | UT, INS |

## 3. Non-functional requirements

| ID | Requirement | Verification |
|---|---|---|
| NFR-01 | The build shall be single-CPU only: a build with `CONFIG_SMP` shall be rejected at compile time because the dial path relies on scheduler locking. | INS |
| NFR-02 | All externally visible waits shall be bounded: join deadline 45 s, probe bound 3 s, retry delay attempt × 1 s up to the configured retry count, and a bounded redial settle time. | UT, IT, LS |
| NFR-03 | The AT command thread shall use a 2048-byte stack and the probe thread its own static 2048-byte stack; measured static worst-case frames shall stay below those sizes. | INS, measurement |
| NFR-04 | Only the command thread shall reconfigure the UART; the UART interrupt handler shall only fill or drain the ring; a single spinlock shall protect ring and overflow state and no callback shall run with that lock held. | IT, UT |
| NFR-05 | Initialisation functions shall be idempotent, every error return shall be logged with context, and no failure shall be silently ignored. | IT, UT |
| NFR-06 | Credentials shall never be logged, printed or committed; SSID may be logged; logs may carry credential error codes without the PSK. | HS, INS |
| NFR-07 | Hardware identifiers shall not appear in C; UART, pins and polarity shall come from devicetree only. | HS (`make lint`), INS |
| NFR-08 | Hardware-independent logic (command parser, modem state machine, retry state, credential store, LED mapping, NAT plan, probe flight state) shall compile without driver headers and be directly testable on `native_sim`. | INS, UT |
| NFR-09 | New external dependencies shall be human-approved; the firmware depends only on the pinned Zephyr tree and its modules. Test-only external dependencies are pinned Git submodules. | INS |
| NFR-10 | The firmware shall not modify the pinned Zephyr tree; behaviours that would require a tree change are documented as limitations and mitigated in application code. | INS |

## 4. Constraints

| ID | Constraint |
|---|---|
| CON-01 | Target hardware is the ESP32-S3 board selected in `board.txt` (`esp32s3_devkitc/esp32s3/procpu`). |
| CON-02 | Zephyr revision, SDK version, west version and module set are pinned in `scripts/pins.env`; updating them requires updating the pins and re-verifying the documented platform facts. |
| CON-03 | The board overlay uses provisional pin values that must be verified against board documentation before wiring hardware. |
| CON-04 | The PPP UART is selected through `chosen { zephyr,ppp-uart = &uart1; }` in the board overlay; the console remains the board default console UART and never carries PPP. |
| CON-05 | Only Zephyr facilities are used: Settings, net_mgmt, devicetree, Kconfig, logging, sockets and the network stack. No custom flash or register code. |
| CON-06 | SSID/PSK defaults must not place a secret in Kconfig or source; the tracked `prj.local.conf` carries no PSK. |
| CON-07 | Automated tests run on the host with `native_sim` and esp32sim, without `sudo`, `pppd`, a TAP interface or host routes. Hardware behaviour is verified only by owner-run acceptance tests. |
| CON-08 | lwIP and esp32sim are test-only Git submodules; they are not firmware dependencies and do not alter the firmware pins. |
| CON-09 | Source files carry an SPDX header consistent with neighbouring files (`GPL-3.0-only` for `src/`). The exact project license identifier is confirmed by the owner before release. |
| CON-10 | Plaintext credential storage in Settings/NVS is accepted. |
| CON-11 | The AT command port and probe are always compiled into the release build, not gated by Kconfig. |
| CON-12 | The firmware must build and run with the status LED node absent or disabled. |

## 5. Assumptions

| ID | Assumption |
|---|---|
| AS-01 | The PPP peer originates LCP Echo-Requests if it must detect a silent device; the device answers them but does not originate them. |
| AS-02 | The PPP peer uses a fixed DNS resolver or IP literals because DNS is not negotiated. |
| AS-03 | The access point provides a DHCPv4 lease and gateway; off-link NAT forwarding depends on the DHCP-installed default router. |
| AS-04 | The Wi-Fi network name and passphrase fit the validation rules (SSID 1–32 bytes, PSK 8–63 characters, no quotes or backslashes). |
| AS-05 | Hardware bring-up uses a 3.3 V USB-to-TTL adapter (8N1, no flow control) wired to the PPP UART with TX/RX crossed and common ground. |
| AS-06 | Host tool provisioning (`make setup`), flashing, and hardware acceptance are performed by the owner. |
| AS-07 | esp32sim and `native_sim` verify logic and packet paths only; radio, NVS, UART timing and end-to-end NAT require hardware. |
| AS-08 | The esp32sim network answers ICMP echo for any forwarded address and does not allow forwarding to the host loopback address. |

## 6. Acceptance criteria

The firmware is accepted when the automated suites pass (unit, integration,
host, live esp32sim and lwIP proof), the contract lint passes, and the owner
records a pass for every acceptance row T1–T12 in
[09-acceptance-procedure.md](09-acceptance-procedure.md) on real hardware.
