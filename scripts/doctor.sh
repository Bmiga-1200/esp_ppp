#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Read-only workspace diagnostics.
#
# Checks host tools, version requirements, setup stamps, the recorded install
# root, venv/west/SDK health, hal_espressif blobs, lwIP and esp32sim artifacts.
# Takes no arguments, writes no files and runs no privileged commands. Prints
# one PASS/FAIL line per check with an apt or recovery hint to stdout and exits
# with status 1 when any check fails (0 otherwise).

set -u
SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
source "$SCRIPT_DIR/setup-common.sh"

VENV="$WORKSPACE/.venv"
SDK_DIR="$WORKSPACE/sdk/zephyr-sdk-$SDK_VERSION"
SDK_DTC="$SDK_DIR/hosttools/sysroots/x86_64-pokysdk-linux/usr/bin/dtc"
TOOLCHAIN_BIN="$SDK_DIR/gnu/$SDK_TOOLCHAINS/bin/$SDK_TOOLCHAINS-gcc"
INSTALL_ROOT_FILE="$WORKSPACE/.stamps/install-root"
FIX='rm -rf zephyr/.venv zephyr/sdk zephyr/.stamps zephyr/.logs && make setup'
SIM_FIX='run make setup to provision or repair esp32sim'
FAILED=0

# Print one PASS/FAIL diagnostic line and latch FAILED on failure.
report() {
	local label=$1 hint=$2 result=$3
	if [[ "$result" == pass ]]; then
		printf 'PASS %-22s apt/recovery: %s\n' "$label" "$hint"
	else
		printf 'FAIL %-22s apt/recovery: %s\n' "$label" "$hint"
		FAILED=1
	fi
}

for tool in "${HOST_TOOLS[@]}"; do
	case "$tool" in
		ninja) package=ninja-build ;;
		dtc) package=device-tree-compiler ;;
		xz) package=xz-utils ;;
		cargo) package=rustup ;;
		dot) package=graphviz ;;
		pdflatex) package=texlive-latex-base ;;
		makeindex) package=texlive-binaries ;;
		*) package=$tool ;;
	esac
	if command -v "$tool" >/dev/null 2>&1; then
		report "$tool" "apt-get install $package (as root)" pass
	else
		report "$tool" "apt-get install $package (as root)" fail
	fi
done

if command -v rustc >/dev/null 2>&1; then
	rustc_version=$(rustc --version | awk '{ print $2 }')
	if [[ "$(printf '%s\n' "$RUST_MIN_VERSION" "$rustc_version" | sort -V | head -n1)" == "$RUST_MIN_VERSION" ]]; then
		report "rustc >= $RUST_MIN_VERSION" 'rustup default stable' pass
	else
		report "rustc >= $RUST_MIN_VERSION" "rustup default stable (found $rustc_version)" fail
	fi
else
	report "rustc >= $RUST_MIN_VERSION" 'install rustup (as root) or run rustup default stable' fail
fi

if command -v cmake >/dev/null 2>&1; then
	cmake_version=$(cmake --version | awk 'NR == 1 { print $3 }')
	if [[ "$(printf '%s\n' 3.20 "$cmake_version" | sort -V | head -n1)" == 3.20 ]]; then
		report "cmake >= 3.20" 'apt-get install cmake (as root)' pass
	else
		report "cmake >= 3.20" 'upgrade cmake (apt-get install cmake as root)' fail
	fi
else
	report "cmake >= 3.20" 'apt-get install cmake (as root)' fail
fi

if command -v python3 >/dev/null 2>&1 && python3 -m venv --help >/dev/null 2>&1; then
	report 'python3 + venv' 'apt-get install python3 python3-venv (as root)' pass
else
	report 'python3 + venv' 'apt-get install python3 python3-venv (as root)' fail
fi
stamps_ok=1
for stage in "${STAGES[@]}"; do
	if [[ ! -f "$WORKSPACE/.stamps/$stage" ]] ||
	   [[ "$(<"$WORKSPACE/.stamps/$stage")" != "$PINS_HASH" ]]; then
		stamps_ok=0
	fi
done
if [[ $stamps_ok -eq 1 ]] && "$ROOT/scripts/setup.sh" --check >/dev/null 2>&1; then
	report 'setup stamps' 'run make setup to provision or adopt the workspace' pass
else
	report 'setup stamps' 'run make setup to provision or adopt the workspace' fail
fi

installed_root=
if [[ -f "$INSTALL_ROOT_FILE" ]] && IFS= read -r installed_root < "$INSTALL_ROOT_FILE" &&
	[[ "$installed_root" == "$ROOT" ]]; then
	report 'install root' "$FIX" pass
else
	report 'install root' "$FIX" fail
fi

if [[ -x "$VENV/bin/python3" ]] &&
	"$VENV/bin/python3" --version >/dev/null 2>&1 &&
	PYTHONDONTWRITEBYTECODE=1 "$VENV/bin/python3" -c \
	'import sys; raise SystemExit(sys.prefix == sys.base_prefix)' >/dev/null 2>&1; then
	report 'venv python3' "$FIX" pass
else
	report 'venv python3' "$FIX" fail
fi

if [[ -x "$VENV/bin/west" ]] && "$VENV/bin/west" --version >/dev/null 2>&1; then
	report 'venv west' "$FIX" pass
else
	report 'venv west' "$FIX" fail
fi

west_shebang=
if [[ -f "$VENV/bin/west" ]]; then
	IFS= read -r west_shebang < "$VENV/bin/west" || west_shebang=
	west_shebang=${west_shebang#\#!}
fi
if [[ "$west_shebang" == "$ROOT/"* ]]; then
	report 'west shebang' "$FIX" pass
else
	report 'west shebang' "$FIX" fail
fi

if [[ -x "$TOOLCHAIN_BIN" ]] && "$TOOLCHAIN_BIN" --version >/dev/null 2>&1; then
	report 'SDK gcc' "$FIX" pass
else
	report 'SDK gcc' "$FIX" fail
fi

if [[ -x "$SDK_DTC" ]] && "$SDK_DTC" --version >/dev/null 2>&1; then
	report 'SDK dtc' "$FIX" pass
else
	report 'SDK dtc' "$FIX" fail
fi

if blob_rows=$("$ROOT/scripts/with-env.sh" west blobs list hal_espressif 2>/dev/null); then
	if [[ -n "$blob_rows" ]] && ! awk '$2 != "A" { bad = 1 } END { exit !bad }' <<< "$blob_rows"; then
		report 'hal_espressif blobs' 'run make setup to fetch hal_espressif blobs' pass
	else
		report 'hal_espressif blobs' 'run make setup to fetch hal_espressif blobs' fail
	fi
else
	report 'hal_espressif blobs' 'run make setup to fetch hal_espressif blobs' fail
fi

if esp32sim_revision_ok; then
	report 'esp32sim checkout' "$SIM_FIX" pass
else
	report 'esp32sim checkout' "$SIM_FIX" fail
fi

if lwip_ok >/dev/null 2>&1; then
	report 'lwIP checkout' 'run make setup to provision or repair lwIP' pass
else
	report 'lwIP checkout' 'run make setup to provision or repair lwIP' fail
fi

if esp32sim_binary_ok; then
	report 'esp32sim binary' "$SIM_FIX" pass
else
	report 'esp32sim binary' "$SIM_FIX" fail
fi

if esp32sim_roms_ok; then
	report 'esp32sim mask ROMs' "$SIM_FIX" pass
else
	report 'esp32sim mask ROMs' "$SIM_FIX" fail
fi

exit "$FAILED"
