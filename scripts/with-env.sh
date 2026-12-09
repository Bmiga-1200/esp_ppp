#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only

set -euo pipefail
if [[ $# -eq 0 ]]; then
	echo 'Usage: with-env.sh <command...>' >&2
	exit 2
fi

ROOT=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
set -a
source "$ROOT/scripts/pins.env"
set +a
VENV="$ROOT/zephyr/.venv"
SDK_DTC="$ROOT/zephyr/sdk/zephyr-sdk-$SDK_VERSION/hosttools/sysroots/x86_64-pokysdk-linux/usr/bin/dtc"
FIX='rm -rf zephyr/.venv zephyr/sdk zephyr/.stamps zephyr/.logs && make setup'
if [[ ! -x "$VENV/bin/python3" ]] ||
	! PYTHONDONTWRITEBYTECODE=1 "$VENV/bin/python3" --version >/dev/null 2>&1; then
	printf 'with-env: venv python3 is missing or broken at %s\nRun: %s\n' "$VENV/bin/python3" "$FIX" >&2
	exit 1
fi
if [[ ! -x "$SDK_DTC" ]] || ! "$SDK_DTC" --version >/dev/null 2>&1; then
	printf 'with-env: SDK dtc is missing or broken at %s\nRun: %s\n' "$SDK_DTC" "$FIX" >&2
	exit 1
fi
source "$VENV/bin/activate"
export VIRTUAL_ENV="$VENV"
export PATH="$VIRTUAL_ENV/bin:$PATH"
export ZEPHYR_BASE="$ROOT/zephyr/zephyr"
export ZEPHYR_SDK_INSTALL_DIR="$ROOT/zephyr/sdk/zephyr-sdk-$SDK_VERSION"
export ZEPHYR_TOOLCHAIN_VARIANT=zephyr
if [[ "$1" == west ]]; then
	shift
	exec "$VIRTUAL_ENV/bin/python3" -m west "$@"
fi
exec "$@"
