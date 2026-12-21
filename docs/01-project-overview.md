# Project Overview

## 1. Purpose

This document defines the purpose, context and boundaries of the `esp_ppp`
firmware. It is the entry point for the requirement, architecture, design and
verification documents listed in [index.md](index.md).

## 2. Product summary

`esp_ppp` is firmware for an ESP32-S3 that turns the board into a
Wi-Fi-to-PPP gateway:

- The board joins a Wi-Fi network as a station (client).
- Before PPP starts, a dedicated UART exposes a small AT command port used for
  configuration (Wi-Fi credentials), status queries, a bounded TCP reachability
  probe and dial-up.
- After dial-up the same UART carries a PPP link to a peer device (for example
  another MCU). The board acts as the PPP server.
- IPv4 traffic from the PPP peer is forwarded to the Wi-Fi network through NAT.
- An optional status LED shows the service state.

The peer receives a fixed address (`192.168.11.2`), the device is
`192.168.11.1`. There is no PPP authentication and no DNS negotiation.

## 3. System context

The system boundary and external actors are shown in the system context
diagram in the architecture description ([03-architecture-description.md](03-architecture-description.md)).

| Actor / system | Relationship |
|---|---|
| Wi-Fi access point and upstream network | Provides station association, DHCP address, gateway and internet reachability. |
| PPP peer | External MCU or serial host that dials over the dedicated UART and exchanges IPv4 traffic through the gateway. It must originate LCP echo requests to detect a silent device. |
| Owner / operator with UART access | Trusted physical operator who may send AT commands, replace stored credentials and run the TCP probe. |
| Developer / test harness | Builds the firmware, runs the automated test levels and the owner-run hardware acceptance procedure. |
| Host PC | Runs the toolchain, the host lwIP PPP test peer, the esp32sim simulator and the hardware acceptance runner. |

## 4. Scope

### 4.1 In scope

- Firmware image for the selected ESP32-S3 board: boot initialisation, Wi-Fi
  station join, credential handling, modem command port, PPP server, IPv4 NAT
  forwarding and optional status LED.
- Devicetree overlay and Kconfig configuration of the firmware.
- Host-side tooling in the repository: unit and integration ztests, Python
  host tests, the host lwIP PPP test peer, the esp32sim live test suite, the
  manual serial bridge, the hardware acceptance runner and the documentation
  build.
- Build and environment provisioning scripts pinned to exact upstream
  revisions.

### 4.2 Out of scope

- The PPP peer implementation on the other MCU; only the wire protocol and
  addressing that the peer must follow are specified.
- PAP and CHAP authentication, PPP multilink and DNS negotiation.
- The `+++` escape sequence and hang-up from within data mode.
- IPv6 forwarding or NAT. IPv6 stays enabled by Zephyr defaults but is not
  routed.
- Wi-Fi access-point mode, multiple stations, Wi-Fi roaming or roaming
  triggers.
- Provisioning through a console prompt, Bluetooth, OTA update or any network
  management interface other than the AT command port.
- Host network configuration, root operations, `pppd` or a TAP interface for
  automated tests.

## 5. Operating environment

- Target: ESP32-S3 development board `esp32s3_devkitc/esp32s3/procpu`, selected
  in `board.txt`.
- Console: board default console UART, never shared with PPP.
- Modem/PPP port: `uart1`, configured in the board overlay, 8N1, no flow
  control, 115200 baud by default.
- Wi-Fi: 2.4 GHz station, WPA2-PSK or open network.
- Peer addressing: PPP server `192.168.11.1`, peer `192.168.11.2`, no DNS.
- Toolchain and pins: `scripts/pins.env` and [07-build-and-environment.md](07-build-and-environment.md).

## 6. Key characteristics

- Single-threaded ownership of the modem UART: the command thread owns all UART
  reconfiguration; the UART interrupt handler only fills a ring buffer.
- All hardware identifiers (UART, pins, polarity) come from devicetree; the
  command port, baud rate and LED are declared there, not in C.
- An optional LED can be disabled at build time without code changes.
- Core initialisation failures reboot; a NAT initialisation failure starts the
  device in a degraded mode without NAT forwarding.
- Hardware-dependent behaviour is verified only by the owner-run acceptance
  tests; automated tests cover compilation, state machines and packet paths on
  `native_sim` and esp32sim.

## 7. Baseline and replacements

The firmware replaces an earlier ESP-IDF implementation. Behaviour retained
from that baseline:

- Station join with credentials saved only after a successful join.
- PPP server over a UART separate from the console, fixed addressing
  `192.168.11.1` / `192.168.11.2`, no DNS negotiation, no PPP authentication.
- Bounded join retry count (default 5).
- Four LED states: waiting for credentials or retry exhaustion, Wi-Fi joined
  without PPP, PPP connected, PPP link lost.

Behaviour changed relative to that baseline:

- NAT is native Zephyr IPv4 NAT on the PPP-to-Wi-Fi path; the legacy
  link-level NAPT enable call is replaced.
- Credentials are entered through an AT command port on the PPP UART instead
  of a console prompt; the console prompt is dropped.
- UART selection, baud rate and pin functions moved from Kconfig to
  devicetree; only retry count, LED timings, AT buffer/thread settings, fixed
  addresses and development credentials remain in Kconfig.
- The legacy `eppp_link` dependency is replaced by the Zephyr PPP stack.
- The PPP link uses no authentication (PAP disabled).

## 8. Related documents

| Document | Content |
|---|---|
| [02-software-requirements.md](02-software-requirements.md) | Functional and non-functional requirements, constraints, assumptions. |
| [03-architecture-description.md](03-architecture-description.md) | System context, component, runtime and deployment views. |
| [04-software-design-description.md](04-software-design-description.md) | Detailed design, state machines, data and error handling, rationale. |
| [05-interface-specification.md](05-interface-specification.md) | AT contract, network, devicetree, Kconfig and storage interfaces. |
| [06-security-and-threat-model.md](06-security-and-threat-model.md) | Assets, trust boundaries, threats and residual risk. |
| [07-build-and-environment.md](07-build-and-environment.md) | Toolchain pins, workspace, commands, documentation build. |
| [08-test-plan.md](08-test-plan.md) | Verification strategy, suites, coverage and traceability. |
| [09-acceptance-procedure.md](09-acceptance-procedure.md) | Owner-run hardware acceptance tests T1–T12. |
| [10-operations-and-diagnostics.md](10-operations-and-diagnostics.md) | LED, logs, diagnostics builds, troubleshooting. |
| [11-known-limitations-and-risks.md](11-known-limitations-and-risks.md) | Known limitations and residual risks. |
| [12-glossary.md](12-glossary.md) | Terms and abbreviations. |
| [13-development-workflow.md](13-development-workflow.md) | Contribution, coding, testing and hand-off rules. |
