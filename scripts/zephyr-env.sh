#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Source this file to activate the pinned host environment in a shell.
#
# Reads scripts/pins.env for SDK_VERSION, prepends zephyr/.venv/bin to PATH
# once and exports VIRTUAL_ENV, ZEPHYR_BASE, ZEPHYR_SDK_INSTALL_DIR and
# ZEPHYR_TOOLCHAIN_VARIANT. It writes no files and needs no sudo; the venv and
# SDK must already be provisioned by make setup. No output on success.

_ESP_PPP_ROOT=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
_ESP_PPP_SDK_VERSION=$(sed -n 's/^SDK_VERSION=//p' "$_ESP_PPP_ROOT/scripts/pins.env")
source "$_ESP_PPP_ROOT/zephyr/.venv/bin/activate"
export VIRTUAL_ENV="$_ESP_PPP_ROOT/zephyr/.venv"
case ":$PATH:" in
	*":$VIRTUAL_ENV/bin:"*) ;;
	*) export PATH="$VIRTUAL_ENV/bin:$PATH" ;;
esac
export ZEPHYR_BASE="$_ESP_PPP_ROOT/zephyr/zephyr"
export ZEPHYR_SDK_INSTALL_DIR="$_ESP_PPP_ROOT/zephyr/sdk/zephyr-sdk-$_ESP_PPP_SDK_VERSION"
export ZEPHYR_TOOLCHAIN_VARIANT=zephyr
unset _ESP_PPP_ROOT _ESP_PPP_SDK_VERSION
