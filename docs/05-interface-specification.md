# Interface Specification

## 1. Purpose and interface inventory

This document defines the external and internal interfaces of `esp_ppp`: the
AT command port, the PPP and network behaviour visible to the peer and the
Wi-Fi network, the hardware declaration contract in devicetree, application
configuration, and persistent storage. Requirements are in
[02-software-requirements.md](02-software-requirements.md); design in
[04-software-design-description.md](04-software-design-description.md).

| ID | Interface | Counterpart | Section |
|---|---|---|---|
| IFC-01 | AT command port on `uart1` | Operator / peer MCU before dial | 2 |
| IFC-02 | PPP link on `uart1` | Peer MCU | 3 |
| IFC-03 | IPv4 forwarding / NAT | Wi-Fi network and peer | 3 |
| IFC-04 | Devicetree contract | Board overlay, drivers | 4 |
| IFC-05 | Application Kconfig | Build configuration | 5 |
| IFC-06 | Settings/NVS keys | Flash storage | 6 |
| IFC-07 | Diagnostics and hardware runner CLI | Owner PC and operator | 7 |

## 2. AT command port

### 2.1 Framing and general rules

- Physical: `uart1` at the devicetree `current-speed` (115200 default), 8N1,
  no flow control.
- Commands end with CR (`\r`); responses are CRLF framed.
- Echo is enabled by default; `ATE0` disables and `ATE1` enables echo.
- Command letters are case-insensitive. SSID and PSK argument values are
  case-sensitive and never case-converted.
- Maximum line length is 128 bytes; longer lines answer `ERROR`. Empty lines
  and unknown commands answer `ERROR`.
- Identification (`ATI`) line reports the application name `esp_ppp`.
- `ATZ` resets echo to on and answers `OK`.
- No flow control, no `+++` escape. In data mode all bytes are PPP payload.

### 2.2 Command summary

| Command | States accepted | Success response | Notes |
|---|---|---|---|
| `AT` | COMMAND, JOINING | `OK` | Presence check. |
| `ATE0` / `ATE1` | COMMAND, JOINING | `OK` | Echo off/on; default on. |
| `ATI` | COMMAND, JOINING | identification line, `OK` | Reports `esp_ppp`. |
| `ATZ` | COMMAND, JOINING | `OK` | Echo back to on. |
| `AT+CWJAP="<ssid>","<psk>"` | COMMAND, JOINING | `OK` on join success, `ERROR` on failure | See 2.3 and 2.4. |
| `AT+CWJAP?` | COMMAND, JOINING | `+CWJAP:<assoc>,<ip_up>,<gw>` then `OK` | Read-only. |
| `ATD*99#`, `ATDT ppp` | COMMAND | `CONNECT` or `NO CARRIER` or `ERROR` | See 2.5. |
| `ATH` | COMMAND | `OK` | No effect in DATA. |
| `AT+NETTEST="&lt;ip&gt;",<port>` | COMMAND | `+NETTEST:OK` + `OK`, or `+NETTEST:FAIL,<reason>` + `ERROR` | See 2.6. |
| Anything else | COMMAND, JOINING | `ERROR` | Unknown command, including `AT+NETTESTX`, `AT+NETTEST?`. |

### 2.3 `AT+CWJAP` arguments and credential validation

- Syntax: `AT+CWJAP="<ssid>","<psk>"`.
- SSID: 1–32 bytes. PSK: empty (open network) or 8–63 characters.
- Double-quote and backslash characters in either value → `ERROR`.
- 64-character hexadecimal PSK → rejected (`ERROR`).
- Empty SSID with a non-empty PSK → `ERROR`.
- Empty `""` arguments reuse the stored credentials; with none stored the
  command fails. `AT+CWJAP="",""` is the "use stored credentials" form.
- Stored credentials loaded at boot are validated with the same rules; an
  invalid stored pair is treated as no stored credentials.

### 2.4 `AT+CWJAP` behaviour and responses

Credential resolution (normative behaviour):

| Stored pair | Arguments | Situation | Behaviour |
|---|---|---|---|
| Any | Non-empty, equals stored | Wi-Fi up | Accept and answer `OK`. |
| Any | Non-empty, equals stored | Wi-Fi joining with the same pair | Coalesce with the join in progress: no immediate reply; one eventual outcome answers the request. |
| Any | Non-empty, differs from stored, or none stored | Any | Disconnect and join with the argument pair. Success: accept and replace stored pair. Failure: reject; keep old stored pair. |
| Present | Empty | — | Use stored credentials as above. |
| None | Empty | — | Reject. |

Duplicate join: while a join with effective pair P is in progress, a repeated
`AT+CWJAP` whose effective credentials equal P produces no immediate response
and no second join; one eventual `OK` or failure frame answers every
coalesced request, preserving the pending credential-store intent. A user
command coalescing into a quiet boot join clears quiet mode.

Responses and state behaviour:

| Situation | Response |
|---|---|
| Join succeeds | `OK` (`ok` outcome for a coalesced group). |
| Join fails (non-boot) | `+CWJAP:FAIL,<stage>` then `ERROR`. Stages: `timeout`, `assoc`, `dhcp`. |
| Boot join (stored credentials) | No unsolicited response. |
| Dial (`ATD`) while joining | `NO CARRIER`. |
| Other commands while joining | `BUSY` (except `AT`, `ATE0/1`, `ATI`, `ATZ`, `AT+CWJAP?`, `AT+CWJAP` which query/coalesce/replace). |
| Probe running or result pending | `BUSY` for `AT+CWJAP`, `ATD`, `AT+NETTEST`. |
| Dial succeeds | `CONNECT`, then PPP starts; state becomes DATA. |
| Dial fails (PPP start failure) | `ERROR`, stays in COMMAND, no `CONNECT`. |
| Dial without Wi-Fi joined | `NO CARRIER`. |
| Peer ends PPP / carrier loss | `NO CARRIER` after teardown; at command mode. |

Persistence semantics: after a successful join with a new pair, `AT+CWJAP`
answers `OK` even if the Settings/NVS save fails. The failure is logged with
SSID and error code (never the PSK); the active session keeps the joined pair
until reboot; the previous durable pair remains until a later successful save.

### 2.5 Dial and data mode

- `ATD*99#` and `ATDT ppp` are equivalent.
- Preconditions: Wi-Fi joined. Otherwise `NO CARRIER`.
- On PPP start failure: `ERROR`, stay in COMMAND, no `CONNECT` is sent.
- On success: PPP is started first, then `CONNECT` is written, then input is
  reset and state becomes DATA. No PPP byte may precede `CONNECT`.
- DATA ends only on peer LCP termination/failure or carrier loss
  (`NET_EVENT_PPP_PHASE_DEAD`), after which the UART is reclaimed for AT
  commands and `NO CARRIER` is sent. `ATH`, `+++` and all AT commands have no
  effect in DATA.

### 2.6 `AT+NETTEST` reachability probe

- Syntax: `AT+NETTEST="&lt;ip&gt;",<port>`, command mode only.
- Token rule: only the exact token `AT+NETTEST` followed by `=` or end of line
  reaches the validator. `AT+NETTESTX`, `AT+NETTEST?`, etc. are unknown
  commands answering `ERROR` only. Bare `AT+NETTEST` or `AT+NETTEST=` answers
  `+NETTEST:FAIL,BAD_ARGS` then `ERROR`.
- In JOINING the command answers `BUSY`. In DATA it is ignored as PPP payload.
- Behaviour: one probe at a time; one non-blocking TCP connect over Wi-Fi with
  a 3 s bound, on its own thread; never touches PPP or NAT.
- Responses:

| Situation | Response |
|---|---|
| Valid parameters, connect succeeds | `+NETTEST:OK` then `OK` |
| Valid parameters, connect fails | `+NETTEST:FAIL,<reason>` then `ERROR` |
| Invalid arguments | `+NETTEST:FAIL,BAD_ARGS` then `ERROR` |
| No Wi-Fi IPv4 address | `+NETTEST:FAIL,NO_IP` then `ERROR` |
| No gateway set by DHCP | `+NETTEST:FAIL,NO_GATEWAY` then `ERROR` |
| Connect timed out | `+NETTEST:FAIL,CONNECT_TIMEOUT` then `ERROR` |
| Connection refused | `+NETTEST:FAIL,CONNECT_REFUSED` then `ERROR` |
| Other connect failure | `+NETTEST:FAIL,CONNECT_FAILED` then `ERROR` |

- While a probe runs or its result is pending, `ATD` and `AT+CWJAP` answer
  `BUSY`; every other command behaves as before. A result is never dropped:
  it is always written when taken.
- Always compiled into release builds, no Kconfig gate. Threat model in
  [06-security-and-threat-model.md](06-security-and-threat-model.md).

## 3. PPP and network interface

### 3.1 PPP link

| Property | Value |
|---|---|
| Role | Device is PPP server; peer dials in. |
| Transport | Same UART as AT commands (`uart1`), 8N1, no flow control, baud from devicetree (115200 default). |
| Framing | PPP over asynchronous HDLC-like framing provided by Zephyr PPP L2. |
| LCP/IPCP | LCP link establishment, IPCP address negotiation. Device offers `0.0.0.0` and assigns server `192.168.11.1` (`CONFIG_ESP_PPP_SERVER_ADDR`) to itself and `192.168.11.2` (`CONFIG_ESP_PPP_PEER_ADDR`) to the peer. |
| Authentication | None. PAP/CHAP unavailable (`CONFIG_NET_L2_PPP_PAP=n`). |
| DNS | Not negotiated; peer must use a fixed resolver or IP literals. |
| Echo | Device answers LCP Echo-Requests; it does not originate keepalives. Peer should configure `lcp-echo-interval` and `lcp-echo-failure` (e.g. 10 s, 3) to detect a silent device. |
| Termination | Peer sends LCP Terminate-Request (graceful close) or carrier drops. The device then returns to command mode with `NO CARRIER` after roughly one restart timeout (~3 s). A peer that dies silently without Terminate-Request leaves the device in DATA until power-cycle. |
| Redial | Allowed after teardown; `net_if_down()`/`net_if_up()` restarts LCP. Zephyr's LCP STOPPING timer fires about 3 s after phase-dead; wait about 4.5 s (simulator) or 5 s (`NO CARRIER`) before redial. |
| Server address route | Peer `/32` route installed on the PPP interface; persists across sessions. |

### 3.2 Wi-Fi station

- 2.4 GHz station, security `WIFI_SECURITY_TYPE_PSK` for non-empty PSK,
  `WIFI_SECURITY_TYPE_NONE` for empty PSK (open network).
- Join deadline 45 s (30 s connect timeout + 15 s DHCP grace); association,
  DHCP and timeout stages reported as `assoc`, `dhcp`, `timeout`.
- Retry: up to `CONFIG_ESP_PPP_WIFI_MAX_RETRY` attempts (default 5), delay
  attempt × 1000 ms; budget resets on every new join.
- On DHCP bind, installs interface gateway and default router with lease
  lifetime; removes on disconnect, replaces on renewal.
- IPv4 only for forwarding. IPv6 stays enabled in config for two interfaces
  but is not routed.

### 3.3 NAT forwarding

- Direction: outbound from PPP peer to Wi-Fi only; unsolicited inbound to the
  peer is not forwarded.
- Protocols: TCP, UDP and ICMP, three NAT rules from PPP input to Wi-Fi
  output, source server `/24`, priority 5, installed on `PHASE_RUNNING`,
  removed on `PHASE_DEAD` and Wi-Fi interface down, re-installed on Wi-Fi
  interface up when wanted.
- Conntrack: 32 entries; unreplied timeout 5 s, replied timeout 60 s;
  matching packets refresh; FIN/RST do not free entries.
- Untranslated forwarded packets (no match, pool full, non-TCP/UDP/ICMP such
  as GRE) are dropped by the IPv4 send filter so they cannot loop back out
  PPP. An explicit accept-all rule terminates the filter chain.
- Diagnostics: post-NAT tuple and drop logging only in the NAT diagnostic
  build (release builds compile them out).

## 4. Devicetree contract

No hardware identifiers are hard-coded. The board overlay declares:

| Element | Contract | Committed value |
|---|---|---|
| Console | Board default `zephyr,console`; never carries PPP. | Board default. |
| PPP UART | `chosen { zephyr,ppp-uart = &uart1; }`, node enabled with pinctrl group and `current-speed`. The PPP driver reads no baud/pinctrl from the chosen node. | `&uart1`, `current-speed = <115200>`, `pinctrl-0 = <&uart1_default>`. |
| Pinctrl | Use the installed board pinctrl group named per the board dtsi. | `uart1_default` (board pinctrl `UART1_TX_GPIO17` / `UART1_RX_GPIO18` in the pinned tree; verify against board docs). |
| Status LED | Optional `gpio-leds` child with alias `esp-ppp-led`; polarity via `GPIO_ACTIVE_LOW`/`GPIO_ACTIVE_HIGH` flag only. Absent alias or `status = "disabled"` means LED code compiles to no-ops. | Enabled by default on provisional `gpio0` pin 10, `GPIO_ACTIVE_HIGH`. |
| Overlay naming | `boards/<board-target-normalised>.overlay`; build log must report "Found devicetree overlay". | `boards/esp32s3_devkitc_procpu.overlay`. |

Overlay pin values are provisional starter values and must be marked
`/* PROVISIONAL pin: verify against board docs */`; verify them against board
documentation before wiring. A local overlay may change pins or disable the
LED.

## 5. Application Kconfig

Declared in `Kconfig` under `menu "esp_ppp"`:

| Symbol | Type | Default | Range | Meaning |
|---|---|---|---|---|
| `ESP_PPP_DEV_SSID` | string | `""` | — | Development Wi-Fi SSID, set in `prj.local.conf`; used at boot only when the credential store is empty; never persisted. |
| `ESP_PPP_DEV_PSK` | string | `""` | — | Development PSK paired with `ESP_PPP_DEV_SSID`; must stay empty in the tracked file. |
| `ESP_PPP_WIFI_MAX_RETRY` | int | 5 | 1–100 | Maximum Wi-Fi join attempts before retries are exhausted. |
| `ESP_PPP_SERVER_ADDR` | string | `"192.168.11.1"` | — | PPP server IPv4 address. |
| `ESP_PPP_PEER_ADDR` | string | `"192.168.11.2"` | — | PPP peer IPv4 address. |
| `ESP_PPP_LED_FAST_MS` | int | 100 | 1–60000 | Fast blink period. |
| `ESP_PPP_LED_SLOW_MS` | int | 500 | 1–60000 | Slow blink period. |
| `ESP_PPP_AT_RX_BUF_LEN` | int | 256 | 129–4096 | Modem RX ring size; must hold a 128-byte line + CR and headroom. |
| `ESP_PPP_AT_THREAD_STACK_SIZE` | int | 2048 | 1024–8192 | AT command thread stack. |
| `ESP_PPP_AT_THREAD_PRIORITY` | int | 7 | 0–15 | AT command thread preemptible priority. |

Project-relevant Zephyr options set in `prj.conf`:

| Option | Value | Purpose |
|---|---|---|
| `CONFIG_LOG`, `CONFIG_REBOOT` | y | Deferred logging; `sys_reboot()` for fatal init failures. |
| `CONFIG_NETWORKING`, `CONFIG_NET_IPV4` | y | IPv4 networking. |
| `CONFIG_NET_IPV4_FORWARDING`, `CONFIG_NET_IPV4_NAT` | y | NAT forwarding path. |
| `CONFIG_NET_IPV4_CONN_TRACK_MAX_NUM` | 32 | Conntrack pool sized for observed peak (default upstream 10). |
| `CONFIG_NET_DHCPV4` | y | Wi-Fi IPv4 lease and gateway. |
| `CONFIG_NET_SOCKETS`, `CONFIG_NET_TCP` | y | TCP probe. |
| `CONFIG_NET_MGMT`, `CONFIG_NET_L2_WIFI_MGMT`, `CONFIG_WIFI_NM`, `CONFIG_WIFI` | y | Wi-Fi station management. |
| `CONFIG_NET_PPP`, `CONFIG_NET_L2_PPP`, `CONFIG_NET_L2_PPP_OPTION_SERVE_IP`, `CONFIG_NET_L2_PPP_MGMT` | y | PPP server, IPCP server role, PPP phase events. |
| `CONFIG_NET_L2_PPP_PAP` | n | No PAP authentication. |
| `CONFIG_PPP_NET_IF_NO_AUTO_START` | y | PPP starts only on dial. |
| `CONFIG_SETTINGS`, `CONFIG_SETTINGS_NVS`, `CONFIG_NVS`, `CONFIG_FLASH`, `CONFIG_FLASH_MAP`, `CONFIG_FLASH_PAGE_LAYOUT` | y | Persistent credential store. |
| `CONFIG_NET_IF_MAX_IPV4_COUNT`, `CONFIG_NET_IF_MAX_IPV6_COUNT` | 2 | Two network interfaces (Wi-Fi + PPP); IPv6 defaults on in the pinned tree so the IPv6 count is active configuration. |
| `CONFIG_UART_INTERRUPT_DRIVEN`, `CONFIG_NET_DRIVERS` | y | IRQ-driven modem UART and network drivers. |

Local development overrides live in `prj.local.conf` (tracked with empty PSK;
untracked edits are local only).

## 6. Persistent storage interface

| Item | Value |
|---|---|
| Subsystem | Zephyr Settings over NVS (`CONFIG_SETTINGS_NVS=y`). |
| Subtree | `esp_ppp/wifi` |
| Keys | `esp_ppp/wifi/ssid`, `esp_ppp/wifi/psk` |
| Encoding | Plaintext bytes; an empty SSID means no stored pair; an SSID with empty/deleted PSK means an open network. |
| Write order and rollback | SSID written first; PSK written next (empty PSK deletes the key). If the PSK write fails, restore the previous SSID (or delete it) preserving the original error. |
| Read validation | Oversized SSID, PSK-only storage, short/oversized PSK, quote/backslash, or PSK with empty SSID → rejected and snapshot cleared. |
| Init | `settings_subsys_init()` before any save. |
| Test doubles | NVS on simulated flash in integration tests; wrapped Settings calls in unit tests. |

## 7. Diagnostics interface

Diagnostic logging, diagnostic builds, the manual serial bridge and the
hardware runner CLI are described in
[10-operations-and-diagnostics.md](10-operations-and-diagnostics.md). The
acceptance row mapping and pass criteria are in
[09-acceptance-procedure.md](09-acceptance-procedure.md).
