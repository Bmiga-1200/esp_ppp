# SPDX-License-Identifier: GPL-3.0-only
# Source this file to activate the pinned host environment in fish.
#
# Reads scripts/pins.env for SDK_VERSION, prepends zephyr/.venv/bin to PATH
# once and exports VIRTUAL_ENV, ZEPHYR_BASE, ZEPHYR_SDK_INSTALL_DIR and
# ZEPHYR_TOOLCHAIN_VARIANT. It writes no files and needs no sudo; the venv and
# SDK must already be provisioned by make setup. No output on success.

set -l _esp_ppp_script (status --current-filename)
set -l _esp_ppp_root (cd (dirname "$_esp_ppp_script")/..; and pwd)
set -l _esp_ppp_sdk_version (sed -n 's/^SDK_VERSION=//p' "$_esp_ppp_root/scripts/pins.env")
source "$_esp_ppp_root/zephyr/.venv/bin/activate.fish"
set -gx VIRTUAL_ENV "$_esp_ppp_root/zephyr/.venv"
contains -- "$VIRTUAL_ENV/bin" $PATH; or set -gx PATH "$VIRTUAL_ENV/bin" $PATH
set -gx ZEPHYR_BASE "$_esp_ppp_root/zephyr/zephyr"
set -gx ZEPHYR_SDK_INSTALL_DIR "$_esp_ppp_root/zephyr/sdk/zephyr-sdk-$_esp_ppp_sdk_version"
set -gx ZEPHYR_TOOLCHAIN_VARIANT zephyr
set -e _esp_ppp_script _esp_ppp_root _esp_ppp_sdk_version
