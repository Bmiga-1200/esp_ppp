#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only

set -u
ROOT=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
set -a
source "$ROOT/scripts/pins.env"
set +a

WORKSPACE="$ROOT/zephyr"
VENV="$WORKSPACE/.venv"
SDK_DIR="$WORKSPACE/sdk/zephyr-sdk-$SDK_VERSION"
SDK_DTC="$SDK_DIR/hosttools/sysroots/x86_64-pokysdk-linux/usr/bin/dtc"
TOOLCHAIN_BIN="$SDK_DIR/gnu/$SDK_TOOLCHAINS/bin/$SDK_TOOLCHAINS-gcc"
INSTALL_ROOT_FILE="$WORKSPACE/.stamps/install-root"
FIX='rm -rf zephyr/.venv zephyr/sdk zephyr/.stamps zephyr/.logs && make setup'
PINS_HASH=$(sha256sum "$ROOT/scripts/pins.env" | cut -d' ' -f1)
FAILED=0

report() {
	local label=$1 hint=$2 result=$3
	if [[ "$result" == pass ]]; then
		printf 'PASS %-22s apt/recovery: %s\n' "$label" "$hint"
	else
		printf 'FAIL %-22s apt/recovery: %s\n' "$label" "$hint"
		FAILED=1
	fi
}

for tool in git ninja dtc gcc g++ xz make; do
	case "$tool" in
		ninja) package=ninja-build ;;
		dtc) package=device-tree-compiler ;;
		xz) package=xz-utils ;;
		*) package=$tool ;;
	esac
	if command -v "$tool" >/dev/null 2>&1; then
		report "$tool" "sudo apt-get install $package" pass
	else
		report "$tool" "sudo apt-get install $package" fail
	fi
done

if command -v cmake >/dev/null 2>&1; then
	cmake_version=$(cmake --version | awk 'NR == 1 { print $3 }')
	if [[ "$(printf '%s\n' 3.20 "$cmake_version" | sort -V | head -n1)" == 3.20 ]]; then
		report "cmake >= 3.20" 'sudo apt-get install cmake' pass
	else
		report "cmake >= 3.20" 'upgrade cmake (sudo apt-get install cmake)' fail
	fi
else
	report "cmake >= 3.20" 'sudo apt-get install cmake' fail
fi

if command -v python3 >/dev/null 2>&1 && python3 -m venv --help >/dev/null 2>&1; then
	report 'python3 + venv' 'sudo apt-get install python3 python3-venv' pass
else
	report 'python3 + venv' 'sudo apt-get install python3 python3-venv' fail
fi
if command -v wget >/dev/null 2>&1 || command -v curl >/dev/null 2>&1; then
	report 'wget or curl' 'sudo apt-get install wget (or curl)' pass
else
	report 'wget or curl' 'sudo apt-get install wget (or curl)' fail
fi

stamps_ok=1
for stage in host-check venv west-install west-init project-filter west-update python-deps sdk blobs; do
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

exit "$FAILED"
