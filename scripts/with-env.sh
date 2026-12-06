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
source "$ROOT/zephyr/.venv/bin/activate"
export VIRTUAL_ENV="$ROOT/zephyr/.venv"
export PATH="$VIRTUAL_ENV/bin:$PATH"
export ZEPHYR_BASE="$ROOT/zephyr/zephyr"
export ZEPHYR_SDK_INSTALL_DIR="$ROOT/zephyr/sdk/zephyr-sdk-$SDK_VERSION"
export ZEPHYR_TOOLCHAIN_VARIANT=zephyr
if [[ "$1" == west ]]; then
	shift
	exec "$VIRTUAL_ENV/bin/python3" -m west "$@"
fi
exec "$@"
