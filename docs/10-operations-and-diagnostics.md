# Operations and Diagnostics

## 1. Purpose

This document covers runtime operation of the device: status LED, logs,
diagnostic builds, manual serial tooling, the hardware acceptance runner and
troubleshooting guidance. Requirements and behaviour are specified in
[02-software-requirements.md](02-software-requirements.md) and
[05-interface-specification.md](05-interface-specification.md); acceptance
rows are in [09-acceptance-procedure.md](09-acceptance-procedure.md).

## 2. Status LED

The status LED is optional and configured only through devicetree. The
committed overlay enables it by default: alias `esp-ppp-led` points at a
`gpio-leds` child on provisional GPIO10, active high. Verify GPIO10 against
board docs before wiring. Remove the alias or set `status = "disabled"` in a
local overlay to build without the LED; `src/led/led.c` then compiles to
no-ops.

| State | LED behavior |
|---|---|
| Waiting for credentials / join retries exhausted | Fast blink (100 ms) |
| Wi-Fi joined, no PPP client yet | Slow blink (500 ms) |
| PPP client connected | Solid on |
| PPP link lost | Slow blink (500 ms) |

Timings come from `CONFIG_ESP_PPP_LED_FAST_MS` and `CONFIG_ESP_PPP_LED_SLOW_MS`.
The policy is protected by `tests/host/contracts/test_led_policy.py` across
overlay, lint, this document, `README.md` and the T6/T6b acceptance rows.

## 3. Logs

- One `LOG_MODULE_REGISTER` per source file; logging is Zephyr logging.
- Deferred logging is used so fatal paths can call `log_flush()` before
  `sys_reboot()`.
- The PSK is never logged. SSID may be logged.
- Useful messages: Wi-Fi joined with SSID; DHCP gateway / default router
  install; join failure with stage; `waiting for PPP client on UART` and
  `PPP client connected, waiting for IP`; `NAT enabled: PPP -> Wi-Fi, 3 rules`;
  teardown and reclaim messages; `Failed to add nat4 entry` when the conntrack
  pool is full; NAT send-filter debug tuples and drops (diagnostic builds
  only).

## 4. Diagnostic builds

| Target | Configuration | Behaviour |
|---|---|---|
| `make diag-build` | `scripts/diag.conf` | Wi-Fi join diagnostic; immediate logging. |
| `make nat-diag-build` | `scripts/prj.nat-diag.conf` | NAT diagnostic: deferred logging (16 KiB buffer) with `CONFIG_LOG_DEFAULT_LEVEL` left at release; `src/net/nat.c` raises only its own log module, logging forwarded IPv4 TCP/UDP post-NAT tuples and dropped untranslated forwards under `CONFIG_NET_IPV4_LOG_LEVEL_DBG`. |

Both targets reuse the normal build directory and overwrite the release image;
restore it with `make rebuild`. Use deferred logging for NAT debug: immediate
logging with IPv4 debug crashed under `native_sim` during the NAT
investigation.

To run live tests against a diagnostic image: build it, run the live suite
directly with `ESP_PPP_SIM_LIVE=1` (do not use `make sim-test`, whose
`sim-build` rebuilds the release image), then restore with `make rebuild`.

## 5. Manual tooling

- `scripts/ppp/bridge.py` exposes a raw TCP URL (`socket://HOST:PORT` or
  `tcp://HOST:PORT`) or RFC2217 as a PTY for manual serial tools. Use
  `--url socket://HOST:PORT` for esp32sim and point a serial tool at the PTY
  symlink (`--link`). Raw TCP does not require pySerial.
- `scripts/ppp/wire.py` holds shared PPPoS framing, control and transports;
  `scripts/ppp/decode_trace.py` decodes traces. Host tests for these live in
  `tests/host/ppp/`.
- `scripts/netprobe_busy_test.py` exercises `AT+NETTEST` BUSY behaviour over a
  raw TCP target (`--target socket://HOST:PORT`), with `--ssid`, `--psk` and
  `--probe`. Probing `192.0.2.1:443` consistently times out at 3 s and gives
  deterministic BUSY overlap without external network access.
- `wokwi/` (`diagram.json`, `wokwi.toml`) is a visual reference only; no make
  target or test depends on Wokwi. The old Wokwi smoke runner and the
  pppd-based owner diagnostics were removed.

## 6. Hardware acceptance runner

`scripts/lwip_peer_hw.py` is the owner-run hardware acceptance runner. It
drives `ATE0`, joins Wi-Fi, dials, relays PPP to the lwIP peer, and writes a
redacted transcript and peer log to
`zephyr/tmp/hw-acceptance-runs/<run-id>-<mode>/`. Modes, commands and pass
criteria are in [09-acceptance-procedure.md](09-acceptance-procedure.md).

## 7. Troubleshooting

| Symptom / situation | Explanation and action |
|---|---|
| Redial fails silently right after a hang-up | Zephyr's LCP STOPPING timer fires about 3 s after the first phase-dead event and silently kills an early redial. Wait about 4.5 s (simulator) or 5 s after `NO CARRIER` (hardware runner); the runner retries `ATE0` for up to 20 s. Optional real pppd sessions need about 20 s before the next modem command. |
| `ATH` does not hang up; device stays in DATA after peer death | There is no `+++` escape, `ATH` is a no-op in data mode, and the device does not originate LCP keepalives. Recovery needs a peer LCP Terminate-Request or a power-cycle. Configure the peer's echo interval/failure. |
| Peer dies silently; nothing recovers the device | Same as above; documented limitation. The peer should detect a silent device with its own keepalive settings. |
| esp32sim NAT test fails with a loopback target | esp32sim cannot forward to `127.0.0.1` (the device treats loopback as local). Services bind `0.0.0.0` and tests target a non-loopback host IPv4; set `ESP_PPP_SIM_HOST_IP` to override the detected address. NAT tests fail instead of skipping. |
| Ping-timeout test behaves unexpectedly | esp32sim answers ICMP echo for any address forwarded to its virtual network; the timeout test targets the peer's own PPP address (`192.168.11.2`), which the untranslated-loop send filter drops. |
| Console lines mixed with modem responses | Use separate streams: esp32sim `--uart-tcp` (UART0 console) and `--uart1-tcp` (UART1 modem/PPP); never `--console all`. On a merged wiring, wait for the console marker to go quiet, then resend the same command. |
| First modem command after boot gets no reply | Bytes sent before UART1 initialises are dropped. Retry `ATE0` until `OK`; start simulator sessions with `ATE0`. |
| LED timing test fails or trace truncated | GPIO timing uses `--buslog`; `tests/host/sim/gpio_trace.py` parses `gNN^`/`v` edges, rejects truncation markers, expects 50 ms fast and 250 ms slow half-periods and then a solid plateau. The simulator must exit naturally for a complete bus log; `--vcd` is also available. |
| Twister case order causes NAT test interference | Ztest runs cases alphabetically and tests share the global conntrack table; wait out the 5 s unreply timeout or ensure free slots before adding flows. |
| Diagnostic build breaks or differs from release | Diagnostic targets overwrite the normal image; restore with `make rebuild`. For live diagnostic runs use direct `ESP_PPP_SIM_LIVE=1`, not `make sim-test`. |
| `make build` refuses after pin/submodule change | Setup stamps are stale; the owner runs `make setup` to refresh. |
| `make sim-smoke` or `make sim-test` cannot find the simulator | The pinned `third_party/esp32sim` submodule, its binary and mask ROMs must be staged by `make setup`; check with `make doctor`. |
| Connection logger misses short connections | Polling-based host logging (for example `ss -tnp` snapshots) misses connections shorter than the poll interval and TIME-WAIT entries without `-a`; use device logs, the NAT tuple diagnostic line and peer logs instead. |
| LED not lighting | The committed overlay enables it on provisional GPIO10 active high; verify the pin against board documentation. An absent alias or disabled node compiles to no-ops. |
| Bridge PTY not available | `scripts/ppp/bridge.py --url socket://HOST:PORT` exposes the raw TCP endpoint as a PTY; pass `--link` to choose the symlink path. No pySerial is needed for raw TCP. |

## 8. Evidence and logs

- Live test temporary directories hold simulator console output, the modem
  transcript (PSK redacted) and the lwIP peer log; assertion messages include
  the tail of the peer log on failure.
- Local logs and scratch evidence belong under the ignored `zephyr/tmp/`.
- Hardware acceptance logs live under `zephyr/tmp/hw-acceptance-runs/` and are
  not committed.
