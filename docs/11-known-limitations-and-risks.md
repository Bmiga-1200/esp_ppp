# Known Limitations and Risks

## 1. Purpose

This document lists limitations, constraints inherited from the pinned
platform and residual risks of `esp_ppp`. Each entry is a statement about the
current system, not a history item. Requirements are in
[02-software-requirements.md](02-software-requirements.md); security risks are
expanded in [06-security-and-threat-model.md](06-security-and-threat-model.md).

## 2. Limitations

| ID | Limitation | Impact | Mitigation / status |
|---|---|---|---|
| LIM-01 | Hardware acceptance T1–T12 has no recorded results. | Real ESP32 NVS, Wi-Fi radio, UART IRQ handoff timing, USB-TTL timing and over-the-air NAT are not proven. | Owner-run procedure in [09-acceptance-procedure.md](09-acceptance-procedure.md); automated suites prove logic only. |
| LIM-02 | The device answers LCP Echo-Requests but never originates keepalives. | A peer that dies silently in data mode leaves the device in DATA until a peer Terminate-Request or power-cycle. | Peer must set `lcp-echo-interval` and `lcp-echo-failure` (for example 10 s and 3). |
| LIM-03 | No `+++` escape and `ATH` is ignored in data mode. | The device cannot be hung up from the AT side. | Data mode ends only on peer LCP termination or carrier loss; power-cycle a stuck session. |
| LIM-04 | NAT is experimental in the pinned Zephyr tree and has no public API to free a conntrack entry or delete a route. | FIN/RST do not release slots; closed flows may hold entries up to 60 s. | Pool sized to 32 entries; entries expire on the stack timeouts (5 s unreply, 60 s reply); matching packets refresh. |
| LIM-05 | The conntrack pool holds 32 entries and the rule pool holds exactly 3 rules. | A burst above 32 concurrent flows fails until slots expire; adding a fourth rule fails. | Sized for observed peak (11 flows) with headroom; 3 rules are the complete TCP/UDP/ICMP set. |
| LIM-06 | An untranslated forwarded packet (no NAT match, full pool, or non-TCP/UDP/ICMP protocol such as GRE) cannot be forwarded. | Those flows fail while the link is up. | Dropped by the IPv4 send filter so they cannot loop back out PPP; documented behaviour, covered by tests. |
| LIM-07 | The PPP peer `/32` route has no public delete API. | The route survives `PHASE_DEAD` and a partial install failure. | Same peer address is reused on the next dial; route add is idempotent. |
| LIM-08 | `net_if_down()` against a silent peer can return `-EAGAIN` without stopping PPP. | Interface-down cannot be used as the recovery trigger. | UART reclaim is driven by `PHASE_DEAD`. |
| LIM-09 | The pinned Zephyr PPP driver's static `rx_ringbuf` is initialised once and not reset by `ppp_start()`/`ppp_stop()`. | Partial or late PPP bytes accepted just before teardown may remain across sessions. | Application stops UART RX promptly on `PHASE_DEAD`, drains the FIFO, resets its own AT ring and reinstalls its callback. Clearing the driver ring would require a Zephyr-tree change; owner decision is app-side hardening only. |
| LIM-10 | `k_sched_lock()` only stops preemption on the current CPU. | The dial ordering guarantee requires a single-CPU build. | `CONFIG_SMP` is rejected at compile time with `BUILD_ASSERT`; UP-only builds. |
| LIM-11 | A NAT initialisation failure starts the device in degraded mode. | Wi-Fi, PPP and the AT port work, but NAT forwarding is unavailable. | Warning logged; core init failures (Wi-Fi, PPP, modem control) still cold-reboot. |
| LIM-12 | The committed overlay enables the LED by default on provisional GPIO10, active high. | The pin may be wrong for a given board revision. | Verify GPIO10 against board docs before wiring; a local overlay may disable or remove the LED. |
| LIM-13 | PPP PAP and CHAP are not supported (`CONFIG_NET_L2_PPP_PAP=n`). | Anyone with UART access can use the gateway; there is no link authentication. | Trusted physical UART model; accepted residual risk. |
| LIM-14 | DNS is not negotiated. | The peer cannot discover a resolver through IPCP. | Peer uses a fixed resolver or IP literals. |
| LIM-15 | Wi-Fi credentials are stored in plaintext in Settings/NVS. | Flash read access reveals the PSK. | Accepted by design; credentials never logged; tracked configuration carries no PSK. |
| LIM-16 | The AT command port is unauthenticated and `AT+NETTEST` is unrestricted. | Anyone with UART access can replace credentials, dial and make TCP connect attempts from the device. | Accepted trust model; probe bounded to 3 s and single flight; see [06](06-security-and-threat-model.md). |
| LIM-17 | 64-character hexadecimal WPA PSKs are rejected; PSK length is 8–63 characters. | Some standard WPA passphrase forms cannot be used. | Documented policy; consistent for command and stored credentials; use a passphrase in the supported range. |
| LIM-18 | Credential persistence is best-effort. | `AT+CWJAP` answers `OK` even if the save fails; the previous durable pair remains until a later successful save or reboot. | Failure logged with SSID and error code without PSK; active session keeps the joined pair. |
| LIM-19 | IPv6 is enabled by Zephyr defaults but not forwarded or NATed. | Only IPv4 traffic from the peer is routed. | Interface counts set to 2 for IPv4 and IPv6; IPv6 is out of scope. |
| LIM-20 | Redial after hang-up must wait out Zephyr's LCP STOPPING timer (~3 s). | Redialing earlier silently kills the session. | Live test waits about 4.5 s after link dead; hardware runner waits 5 s after `NO CARRIER` and retries `ATE0` for 20 s; optional real pppd sessions need about 20 s. |
| LIM-21 | Stack budgets are static bounds, not runtime measurements. | `CONFIG_STACK_USAGE` `.su` frames are conservative; no runtime high-water measurement exists for the ESP32 target. | AT thread 2048 B with measured ~960 B worst path; probe thread 2048 B with ~1008 B worst path; probe runs on its own thread. |
| LIM-22 | Automated verification cannot prove real hardware behaviour. | `native_sim`/esp32sim prove logic and packet paths only. | Hardware acceptance remains owner-run. |
| LIM-23 | esp32sim has environment-specific behaviours. | It cannot forward to host loopback; it answers ICMP echo for any forwarded address; PTY timing is not ESP32 FIFO timing. | Tests bind non-loopback host IPv4, target the peer PPP address for ping timeout, and do not rely on PTY timing for ESP32 timing claims. |
| LIM-24 | The lwIP test peer supports up to 8 TCP flows plus one UDP flow per run and has no host-interface capture/PCAP output. | Large burst counts and packet captures are not covered by this peer. | Flow counts above 8 are covered by unit-level NAT tests (`nat_route`, `ppp_nat_flow`) and the 32-entry pool design. |
| LIM-25 | `wokwi/` is a visual reference only. | No automated coverage uses Wokwi. | No make target or test depends on it; esp32sim is the live simulator. |
| LIM-26 | The repository has no hosted CI workflow. | Verification runs through local Make targets. | `make all` / `make ci` are the complete pipelines; `make test-all` covers automated suites. |
| LIM-27 | Setup stamps must be refreshed after pin or submodule changes. | `make build`/`make doctor` fail until the owner runs `make setup`. | Documented pin update procedure in [07](07-build-and-environment.md). |
| LIM-28 | The AT command RX buffer minimum is 129 bytes and the default 256 bytes. | A 128-byte line plus CR and headroom must fit; smaller values are out of range. | Kconfig range enforced; default 256. |
| LIM-29 | A diagnostic build overwrites the normal firmware image. | The flashed image can be left in diagnostic mode. | Restore with `make rebuild`; live diagnostic runs use direct unittest with `ESP_PPP_SIM_LIVE=1`. |
| LIM-30 | Polling-based host connection logging cannot observe connections shorter than its poll interval. | Host-side traffic evidence is unreliable for short flows. | Use device logs and the NAT tuple diagnostic line; not part of product behaviour. |

## 3. Open risks

- The pinned Zephyr revision is a snapshot of `main`; upgrades may change
  PPP/UART, Wi-Fi driver or NAT behaviour documented in
  [04-software-design-description.md](04-software-design-description.md).
  Re-verify each platform fact when updating pins.
- The exact behaviour of a real access point under DHCP stalls, radio
  interference and long disconnects is only visible through the owner-run
  hardware tests.
- The LED pin and polarity are provisional until verified against the actual
  board documentation.
- The project license identifier for source files still requires owner
  confirmation (neighbouring files use `SPDX-License-Identifier: GPL-3.0-only`
  and `Apache-2.0` in Kconfig; new files carry a matching header).
