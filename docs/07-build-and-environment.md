# Build and Environment

## 1. Purpose

This document describes host prerequisites, workspace provisioning, build and
test commands, workspace layout, pin maintenance and documentation
generation. Contribution rules and agent workflow are in
[13-development-workflow.md](13-development-workflow.md).

## 2. Host prerequisites

- Debian or Ubuntu Linux host, or a derivative such as Linux Mint (the
  `make deps` check supports these only).
- Required tools: `git`, `cmake`, `ninja`, `dtc` (device-tree-compiler),
  `gcc`, `g++`, `python3` with `venv`, `wget`, `curl`, `rustup` (Rust 1.87 or
  newer, stable), `xz`, `make`, `doxygen`, Graphviz `dot`, `pdflatex`,
  `makeindex`.
  - Rust 1.87+ is required for esp32sim (`is_multiple_of`).
  - `doxygen`, `dot`, `pdflatex` and `makeindex` are required for
    `make doxygen` (TeX Live packages such as `texlive-latex-base`,
    `texlive-latex-recommended`, `texlive-fonts-recommended`,
    `texlive-latex-extra`).
- `make deps` checks the tools and prints the `apt-get` command and the
  `rustup default stable` hint; it never runs privileged commands. Install
  packages as root, then set the default toolchain.

## 3. Workspace layout and provisioning

- `zephyr/` is the ignored west workspace and Zephyr manifest repository
  (`zephyr/zephyr`). `zephyr/.venv` is the single Python environment (west,
  pyserial, Zephyr dependencies); there is no root `.venv`.
- `zephyr/tmp/` holds local logs, bundles and scratch evidence; scripts write
  their output under it.
- `third_party/esp32sim/` is a Git submodule with the test-only simulator.
  `make setup` initializes it, runs `cargo build --release --locked`, then
  `tools/fetch-demo-assets.sh --no-linux` to fetch the mask ROMs.
- `third_party/lwip/` is a Git submodule with the test-only host lwIP source
  used by `tests/lwip-peer/`. It is not a firmware dependency.
- `scripts/pins.env` pins the Zephyr revision, SDK version, SDK toolchain,
  west version and module list. The esp32sim and lwIP commits are pinned by
  the parent Git commit (gitlinks).
- `board.txt` selects the board target (`esp32s3_devkitc/esp32s3/procpu` by
  default).
- A plain `git clone` does not fetch submodules; use
  `git clone --recurse-submodules` or run `make setup`.

`make setup` provisions the workspace: it initializes missing submodules from
`.gitmodules`, adopts components already present when their revisions and
versions match `scripts/pins.env` and the gitlinks (only when the venv and SDK
were installed at this repository root, recorded by
`zephyr/.stamps/install-root`), otherwise reinstalls them; it fetches
Espressif Wi-Fi blobs, builds esp32sim, fetches mask ROMs, and verifies
submodule revisions. `scripts/setup.sh --dry-run` prints the stage plan
without changing files.

`make doctor` reports host tools, setup stamps, lwIP checkout and esp32sim
checkout, binary and mask ROM hashes; it fails when pins or submodule commits
changed since the last setup stamp refresh.

## 4. Command reference

Every Make target wraps the pinned tool environment under `zephyr/`. Set
`ESP_PPP_NO_AUTOSETUP=1` before automation runs to prevent implicit setup.

### 4.1 Build and device commands

| Command | Purpose | Run by |
|---|---|---|
| `make build [BOARD=...]` | Incremental build of the board in `board.txt` into `build/BOARD/`. | Developer / agent |
| `make rebuild` | Pristine build (also restores the release image after diagnostic builds). | Developer / agent |
| `make diag-build` | Build with the Wi-Fi join diagnostic configuration (`scripts/diag.conf`); reuses the normal build directory. | Owner |
| `make nat-diag-build` | Build with the NAT diagnostic configuration (`scripts/prj.nat-diag.conf`); deferred logging, NAT-only debug. | Owner |
| `make flash [PORT=...]` | Flash the board over the given serial device. | Owner |
| `make monitor PORT=...` | Open the serial monitor at 115200 baud (requires pyserial). | Owner |
| `make menuconfig` | Open Kconfig configuration. | Owner |
| `make clean` | Remove `build*/` (including generated `build/doxygen/`), `twister-out*/`, `.pytest_cache/`. Does not touch `zephyr/tmp/` or `third_party/`. | Developer / agent |
| `make distclean` | `clean` plus removal of `zephyr/.stamps/`. | Owner |
| `make nuke-workspace CONFIRM=yes` | Delete the whole `zephyr/` workspace; submodules stay. | Owner |

### 4.2 Provisioning and verification commands

| Command | Purpose | Run by |
|---|---|---|
| `make deps` | Check host tools and print install hints; no privilege use. | Owner / developer |
| `make setup` | Provision pinned workspace, submodules, blobs, simulator and ROMs. | Owner |
| `make doctor` | Check tools, stamps and submodule state. | Developer / agent |
| `make env-check` | Environment wrapper check used by build/test targets. | Internal |
| `make lint` | Contract lint: hardware identifiers, credential logging, PAP disabled, tracked PSK empty. | Developer / agent |
| `make test-py` | Host Python tests under `tests/host/` with system `python3`; live tests skip unless `ESP_PPP_SIM_LIVE=1`. | Developer / agent |
| `make test` | `test-py` plus Twister `unit` tag on `native_sim/native/64`. | Developer / agent |
| `make itest` | Twister `integration` tag on `native_sim/native/64`. | Developer / agent |
| `make sim-smoke` | Build lwIP peer and firmware; run the live esp32sim smoke test. | Developer / agent |
| `make sim-test` | Build lwIP peer and firmware; run all live esp32sim tests. | Developer / agent |
| `make lwip-peer` | Build the host lwIP PPP test helper into `build/lwip-peer/`. | Developer / agent |
| `make sim-lwip-proof` | Build lwIP peer and firmware; run the focused lwIP proof tests. | Developer / agent |
| `make test-all` | `test` + `itest` + `sim-test` + `sim-lwip-proof`. | Developer / agent |
| `make doxygen` | Generate HTML docs and PDF manual under `build/doxygen/`. | Developer / agent |
| `make all` | `build` + `test-all` + `doxygen`. | Owner |
| `make ci` | `setup` + `lint` + `test-all` + `doxygen`. | Owner |

`make test-py` skips 19 live tests unless `ESP_PPP_SIM_LIVE=1` (16 live
esp32sim tests in `tests/host/sim/test_live_sim.py` and 3 live lwIP proof
tests in `tests/host/sim/test_lwip_peer.py`); optional tests skip when
pySerial (`tests/host/ppp/test_burst.py`) or `ss`
(`tests/host/tools/test_conn_owner.py`) is absent.

The live simulator and lwIP tests require the `third_party` submodules and
staged simulator from `make setup`. After a pins or submodule commit change,
run `make setup` again to refresh setup stamps before `make build` or
`make sim-test`.

## 5. Environment variables

| Variable | Effect |
|---|---|
| `ESP_PPP_NO_AUTOSETUP=1` | Disable implicit setup before commands (automation convention). |
| `ESP_PPP_SIM_LIVE=1` | Enable live esp32sim tests in direct `unittest` runs. |
| `BOARD` | Override the board target for build-related targets. |
| `PORT` | Serial device for `flash` and `monitor`. |
| `PY` | Python interpreter for host tests (default `python3`). |
| `LWIP_DIR` | Override lwIP source directory for `make lwip-peer` (default `third_party/lwip`). |
| `ESP_PPP_SIM_SSID`, `ESP_PPP_SIM_PSK` | Override the default simulator network (`ESP-PPP` / `esp32sim`). |
| `ESP_PPP_SIM_HOST_IP` | Override the detected non-loopback host IPv4 used as NAT target. |
| `ESP_PPP_SIM_STATION_IP`, `ESP_PPP_SIM_GATEWAY_IP`, `ESP_PPP_SIM_PPP_DEVICE_IP`, `ESP_PPP_SIM_PPP_PEER_IP`, `ESP_PPP_SIM_NET`, `ESP_PPP_SIM_SECONDS`, `ESP32SIM_BIN`, `ESP32SIM_ROM_ELF`, `ESP_PPP_SIM_FIRMWARE`, `ESP_PPP_SIM_ELF` | Central simulator settings defined in `tests/host/sim/config.py` for test runs. |

## 6. Updating pins and dependencies

1. Update `ZEPHYR_REV` to a verified Zephyr commit, `SDK_VERSION` to an
   available SDK release and `WEST_VERSION` to the intended west release in
   `scripts/pins.env`.
2. To change the test peer lwIP source or esp32sim, check out the new commit
   in `third_party/lwip` or `third_party/esp32sim`, then stage and commit the
   updated gitlink (`git add third_party/NAME`).
3. Re-check `MODULES` against the default board and native tests.
4. Re-verify the platform facts listed in
   [04-software-design-description.md](04-software-design-description.md)
   against the new tree.
5. Run `make setup` and `make ci`.

Any change to submodule commits or pins requires owner review.

## 7. Documentation build

`make doxygen` runs Doxygen with the repository `Doxyfile` and writes:

- HTML output: `build/doxygen/html/index.html` (main page is `README.md`,
  inputs are `README.md`, `docs/` and `src/`).
- PDF manual: `build/doxygen/refman.pdf` (LaTeX output compiled with
  `pdflatex` and `makeindex`, intermediate `build/doxygen/latex/` removed).

The build requires `doxygen`, Graphviz `dot` (architecture and flow diagrams
are rendered from Graphviz sources under `docs/diagrams/`), `pdflatex` and
`makeindex`. `make clean` removes generated documentation. Source comments are
documented in the generated API reference; the numbered documents in `docs/`
are the normative guide.

## 8. Continuous integration

The repository contains no hosted CI workflow; automation runs through the
local Make targets above. `make ci` is the full owner-run pipeline; the
agent-runnable subset is `make lint`, `make test-all`, `make build` and
`make doxygen`.
