# esp_ppp

ESP32-S3 firmware that joins a Wi-Fi network as a station, serves PPP over a
dedicated UART to a peer device, and forwards the peer's IPv4 traffic to the
Wi-Fi network through NAT. A small AT command port on the same UART is used for
Wi-Fi provisioning, status, a bounded TCP reachability probe and dial-up
before PPP starts.

The complete documentation set starts at [docs/index.md](docs/index.md).
Start with:

- [Project overview](docs/01-project-overview.md) — purpose, scope, hardware.
- [Software requirements](docs/02-software-requirements.md) — requirements, constraints, acceptance criteria.
- [Architecture](docs/03-architecture-description.md) and [design](docs/04-software-design-description.md).
- [Interface specification](docs/05-interface-specification.md) — AT contract, network, devicetree, Kconfig.
- [Build and environment](docs/07-build-and-environment.md) — prerequisites, targets, pins.
- [Test plan](docs/08-test-plan.md) and [acceptance procedure](docs/09-acceptance-procedure.md).
- [Operations and diagnostics](docs/10-operations-and-diagnostics.md).

## Quick start

Prerequisites and tool provisioning are detailed in
[docs/07-build-and-environment.md](docs/07-build-and-environment.md). In
short: a Linux host with the tools checked by `make doctor` (including Rust
1.87 or newer), and a workspace provisioned by `make setup`.

```sh
make setup        # provision workspace and submodules (owner-run)
make doctor       # check host tools and workspace
make build        # build the board in board.txt
make rebuild      # pristine build
make flash PORT=/dev/ttyUSB0
make monitor PORT=/dev/ttyUSB0
make test-all     # unit, integration and live esp32sim tests
make lint         # hardware/credential contract checks
make sim-smoke    # live esp32sim smoke test (auto-starts the simulator)
make sim-test     # full live esp32sim suite
make sim-lwip-proof # focused lwIP PPP proof against esp32sim
make doxygen      # generated HTML docs and build/doxygen/refman.pdf
```

For automated runs export `ESP_PPP_NO_AUTOSETUP=1`. `make setup`, `make ci`,
`make flash`, `make monitor`, `make distclean` and `make nuke-workspace` are
owner-run. Build outputs live under `build*/`; local logs belong under the
ignored `zephyr/tmp/`. The test-only simulator and host lwIP source are pinned
Git submodules under `third_party/`; a plain `git clone` does not fetch them.

## Hardware connections

- Console: the board default console UART, never shared with PPP.
- PPP/modem port: `uart1`, configured in
  `boards/esp32s3_devkitc_procpu.overlay` (`chosen { zephyr,ppp-uart = &uart1; }`,
  8N1, no flow control, 115200 baud by default, pins from the overlay). Wire a
  peer MCU or a 3.3 V USB-to-TTL adapter with TX/RX crossed and common ground.
- Status LED: optional, declared only in devicetree via alias `esp-ppp-led`.
  The committed overlay enables it by default on provisional GPIO10, active
  high; remove the alias or set `status = "disabled"` in a local overlay to
  build with no-ops. Verify GPIO10 against board documentation before wiring.

Overlay pin values are provisional. See
[docs/05-interface-specification.md](docs/05-interface-specification.md) for
the devicetree contract and [docs/10-operations-and-diagnostics.md](docs/10-operations-and-diagnostics.md)
for LED behaviour.

## Basic session

At boot the firmware joins Wi-Fi when credentials are stored in Zephyr
Settings/NVS, or seeds a RAM-only join from development credentials in
`prj.local.conf`. Before dial the PPP UART accepts AT commands; the full
contract is in [docs/05-interface-specification.md](docs/05-interface-specification.md):

```
AT
ATE0
AT+CWJAP="SSID","PSK"
AT+CWJAP?
ATD*99#
```

PPP uses fixed addresses: device `192.168.11.1`, peer `192.168.11.2`. There is
no PPP authentication and no DNS negotiation. The peer must originate LCP
echo requests to detect a silent device. Security posture and accepted risks
are in [docs/06-security-and-threat-model.md](docs/06-security-and-threat-model.md).

## Verification

Automated verification covers unit ztests (`tests/unit/`, 10 configurations),
integration ztests (`tests/integration/`, 8 configurations), host Python tests
(`tests/host/`, including the esp32sim live suite) and the lwIP PPP test peer
(`tests/lwip-peer/`). See [docs/08-test-plan.md](docs/08-test-plan.md).

Hardware-only behaviour (real radio, NVS, UART timing, over-the-air NAT) is
verified by the owner-run acceptance procedure T1–T12 in
[docs/09-acceptance-procedure.md](docs/09-acceptance-procedure.md), driven by
`scripts/lwip_peer_hw.py` over a 3.3 V USB-TTL adapter with no root access,
host interface, host route or `pppd`.

## Documentation

- [docs/index.md](docs/index.md) — documentation map.
- `make doxygen` renders HTML and PDF from `Doxyfile`; diagram sources are
  Graphviz DOT files under `docs/diagrams/`.
