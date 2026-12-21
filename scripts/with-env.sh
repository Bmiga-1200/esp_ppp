#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Run a command inside the pinned workspace environment.
#
# Usage: with-env.sh <command...> (exit status 2 when no command is given).
# Inputs: scripts/pins.env and repository paths derived from this script.
# Validates the pinned venv python3 and SDK dtc, activates the venv and exports
# ZEPHYR_BASE, ZEPHYR_SDK_INSTALL_DIR and ZEPHYR_TOOLCHAIN_VARIANT before
# executing the command (west runs as ``python3 -m west``). It writes no files
# itself and needs no sudo; errors go to stderr with a recovery hint and exit 1.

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
