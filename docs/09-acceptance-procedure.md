# Acceptance Procedure (Owner-Run Hardware)

## 1. Purpose

This procedure is the owner-run acceptance test for real hardware. It proves
the behaviours that `native_sim` and esp32sim cannot: ESP32 UART IRQ handoff
timing, the real Wi-Fi radio, real ESP32 NVS, USB-TTL serial timing and
end-to-end NAT over the air. Automated verification is in
[08-test-plan.md](08-test-plan.md).

Pass or fail results and evidence are recorded in a separate owner log; this
document defines the procedure and criteria only. The PPP rows use the host
lwIP peer in `tests/lwip-peer/` over a 3.3 V USB-TTL serial adapter wired to
the PPP UART. They need no root access, host interface, host route or extra
PPP daemon package. The runner does not log, print or store the PSK in its AT
transcript.

## 2. Setup

- ESP32-S3 board on its console USB port, plus a 3.3 V USB-TTL adapter wired to
  the PPP UART pins from the overlay (TX/RX crossed, common GND). The UART is
  8N1, no flow control, 115200 baud by default (`current-speed` in the
  overlay). Verify the pins against board documentation first: overlay pins
  are provisional.
- Flash the firmware (`make flash PORT=...`) and watch the console on its own
  USB port (`make monitor PORT=...`).
- Build the host lwIP peer once with `make lwip-peer` (uses the pinned lwIP
  submodule at `third_party/lwip`, initialized by `make setup`).
- Leave the USB-TTL adapter on the PC for T11 even when the board loses power.
- For rows marked hardware with a visual or manual step, a serial terminal on
  the PPP UART at 115200 8N1 is sufficient.

Run the hardware runner from the repository root:

```sh
python3 scripts/lwip_peer_hw.py MODE --port /dev/ttyUSB0 \
  --ssid SSID --psk PSK
```

Defaults: `/dev/ttyUSB0`, 115200 baud, test network `ESP-PPP` / `esp32sim`.
Pass `--ssid` and `--psk` for another access point; an empty `--psk` selects
an open network. For T4b/T9 pass `--wrong-psk` (default `wrong-psk`) as the
bad password.

Each run creates
`zephyr/tmp/hw-acceptance-runs/<run-id>-<mode>/` with `summary.txt`, the
redacted AT transcript (`at-transcript.txt`) and the lwIP peer log
(`lwip-peer*.log`). The runner retries `ATE0` first, so the device must be in
AT command mode. If a previous session left the device in DATA, power-cycle it
before the next mode.

## 3. Runner modes

| Mode | Test rows | What the runner does |
|---|---|---|
| `smoke` | T3, T4 | Join, query `AT+CWJAP?`, dial, run the lwIP peer ping to the device, close PPP gracefully and wait for `NO CARRIER`. |
| `wrong-psk` | T4b, T9 | Join with the wrong PSK, expect `ERROR`, dial and expect `NO CARRIER`, then check `AT` still answers `OK`. |
| `no-join` | T10 | Dial without a join, expect `NO CARRIER`, then check `AT` still answers `OK`. |
| `nat` | T7 | Join, dial, run an off-link ping and/or TCP flow through NAT, then close gracefully. |
| `redial` | T7b | Run one off-link session, close it, wait for `NO CARRIER` and the LCP stop timer, then join, dial and run a second off-link session without a reboot. |
| `link-loss` | T11 | Join, dial, complete a ping, then wait for LCP echo failure within `--link-loss-wait` seconds (default 45). |
| `kill-peer` | T12 | Join, dial, reach hold mode, kill the peer process, check the device stays in DATA with no AT reply. |

`wrong-psk` and `no-join` expect `ATD*99#` to answer `NO CARRIER`, so run them
on a device with an empty credential store and no active Wi-Fi association
(for example after a clean flash, before any successful join). A boot join
with stored credentials would let `ATD` return `CONNECT` instead.

## 4. Acceptance tests

| ID | Test | Procedure | Pass criteria | Result |
|---|---|---|---|---|
| T1 | Boot, watch console | Flash, open console, boot. | Logs appear on the console UART; no PPP bytes on it. | |
| T2 | Dev-credential boot join | Build with dev SSID/PSK (`prj.local.conf`), boot with an empty store. | Wi-Fi joins at boot; console logs joining/joined SSID and DHCP default router; retry path logs on wrong PSK; optional `AT+CWJAP?` reports `+CWJAP:0/1,0/1,GATEWAY`. | |
| T3 | PPP smoke | `python3 scripts/lwip_peer_hw.py smoke --port SERIALDEV --ssid SSID --psk PSK` | Runner logs `T3/T4 passed`; lwIP log shows IPCP up and an ICMP echo reply from `192.168.11.1`. | |
| T4 | AT commands and PPP session | Same `smoke` command as T3. | `AT+CWJAP` returns `OK`; `AT+CWJAP?` reports associated and IPv4 up; `ATD*99#` returns `CONNECT`; IPCP and ping pass; PPP closes gracefully. | |
| T4b | Wrong PSK rejection | `python3 scripts/lwip_peer_hw.py wrong-psk --port SERIALDEV --ssid SSID` on a fresh device with an empty store. | Runner logs `T4b/T9 passed`; `AT+CWJAP` returns `ERROR`; dial answers `NO CARRIER`; device stays alive and answers `AT`. | |
| T9 | Wrong PSK after fresh boot | Same `wrong-psk` command as T4b after a fresh boot with an empty store. | `ERROR`, no Wi-Fi join; following `ATD*99#` returns `NO CARRIER`; `AT` returns `OK`. | |
| T10 | Dial without join | `python3 scripts/lwip_peer_hw.py no-join --port SERIALDEV` after a fresh boot with an empty store. | Runner logs `T10 passed`; `ATD*99#` returns `NO CARRIER`, no PPP starts; following `AT` returns `OK`. | |
| T11 | Link loss on device power loss | `python3 scripts/lwip_peer_hw.py link-loss --port SERIALDEV --ssid SSID --psk PSK`; when prompted, remove power from the ESP32 only and keep the USB-TTL adapter connected. | Runner logs `T11 passed`; peer reports link loss within 45 s of starting its hold wait (`PASS: link lost err=...`); power-cycle the board afterwards. | |
| T12 | Peer death | `python3 scripts/lwip_peer_hw.py kill-peer --port SERIALDEV --ssid SSID --psk PSK` | Runner kills the peer in hold mode and reports `T12 observed` with no AT reply. The device stays in DATA (known limitation); confirm it and power-cycle the board manually. | |
| T5 | Stored-credential boot join | Finish T4 (join returns `OK`), power-cycle the ESP, watch the console before dialing. | Console logs the stored SSID and joins Wi-Fi before any dial-in; no unsolicited `OK` is sent for the boot join. | |
| T5b | Credential replacement | After T5, dial with a different valid SSID/PSK in `AT+CWJAP` from a serial terminal. | Rejoins and answers `OK`; after a reboot the device joins the new network. | |
| T5c | Failed credential replacement keeps old pair | After T5b, send `AT+CWJAP="SSID","wrong-psk"` for another SSID. | `ERROR`; a reboot still joins the T5b network. | |
| T6 | LED absent or disabled | Build with the LED alias deleted or disabled in a throwaway local overlay, then run T1. | Builds; boots and serves `AT`/PPP with no LED errors on the console. | |
| T6b | Default LED indication | Default committed overlay has the LED enabled (`status = "okay"` on provisional GPIO10, active high); reboot through the states. | Fast blink before credentials or after retries are exhausted, slow blink when joined with no session, solid during PPP, slow blink after carrier loss. Verify GPIO10 against board docs before wiring. | |
| T7 | NAT forwarding | `python3 scripts/lwip_peer_hw.py nat --port SERIALDEV --ssid SSID --psk PSK` (default off-link ping `8.8.8.8`). | Runner logs `T7 passed` after an off-link flow; console logs `NAT enabled: PPP -> Wi-Fi, 3 rules` when the link reaches DATA. | |
| T7b | Redial with NAT | `python3 scripts/lwip_peer_hw.py redial --port SERIALDEV --ssid SSID --psk PSK`. | Both off-link sessions pass; the second join and dial work without a reboot; the residual peer `/32` route is reused (expected; no public delete API). | |
| T8 | Clean-flash full regression | Run T1 to T7 on a clean flash. | All pass. | |

## 5. Notes and preconditions

- T6b uses the default committed overlay and validates the provisional GPIO10.
  Verify GPIO10 against board docs before wiring; if the provisional pin is
  wrong, record the finding and report before changing the default overlay.
- Rows that need the board, radio or visual observation are the hardware-only
  rows. `native_sim` covers only logic (credential behavior, boot join,
  credential store, LED mapping). T5, T5b and T5c use any 115200 8N1 serial
  terminal on the PPP UART for the manual `AT+CWJAP` commands. Empty-argument
  forms (`AT+CWJAP="",""` and its no-stored-credentials rejection) are covered
  by unit tests and can be sent from the same terminal.
- T7/T7b need a target outside the PPP `/24` (`192.168.11.0/24`) so the
  DHCP-installed default router is exercised. The default `--ping 8.8.8.8` is
  off-link; alternatively pass an off-link TCP echo target with
  `--ping 192.168.11.1 --tcp HOST:PORT` (plus `--tcp-send`/`--tcp-expect` if
  the server does not use the default payloads). The runner rejects modes
  whose only targets are on-link. A TCP service on the PC's Wi-Fi LAN address
  is only a supplementary on-link NAT rewrite check, not a replacement for
  T7/T7b. Watch the console for the NAT log line and provide a reachable
  external target.
- T11/T12 depend on the peer's LCP keepalive: the device answers Echo-Requests
  but does not originate them, so the peer detects a dead device (T11) and the
  device cannot detect a killed peer (T12). `link-loss` uses LCP echo interval
  10 s and 3 failures by default (`--lcp-echo-interval`,
  `--lcp-echo-failure`) and starts its 45 s bound when the peer begins waiting
  after the ping. Remove power promptly when prompted: keepalive detection can
  take about 30–40 s after power loss, so a slow unplug can exceed the bound.
  `kill-peer` leaves the board in DATA until a manual power-cycle.
- T11/T12 and the runner modes use the lwIP peer's `--hold` and
  `--wait-link-loss`; the PPP rows assume the runner redacts the PSK from the
  transcript and stores logs under `zephyr/tmp/hw-acceptance-runs/`.
