#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Environment readiness gate for build and test targets.
#
# Inputs: ESP_PPP_NO_AUTOSETUP (1 blocks implicit provisioning) and repository
# paths derived from this script. Exits 0 when setup stamps, west, Zephyr
# VERSION and the pinned SDK directory are ready. When not ready it either
# prints an error to stderr and exits 1, or with autosetup enabled execs
# scripts/setup.sh, which provisions the workspace. It writes no files itself
# and needs no sudo.

set -u
SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
source "$SCRIPT_DIR/setup-common.sh"

if "$ROOT/scripts/setup.sh" --check >/dev/null 2>&1 &&
	"$ROOT/scripts/with-env.sh" west --version >/dev/null 2>&1 &&
	[[ -f "$ROOT/zephyr/zephyr/VERSION" ]] &&
	[[ -d "$ROOT/zephyr/sdk/zephyr-sdk-$SDK_VERSION" ]]; then
	exit 0
fi

if [[ "${ESP_PPP_NO_AUTOSETUP:-0}" == 1 ]]; then
	printf '%s\n' 'Environment is not ready; run make setup (or unset ESP_PPP_NO_AUTOSETUP).' >&2
	exit 1
fi

exec "$ROOT/scripts/setup.sh"
