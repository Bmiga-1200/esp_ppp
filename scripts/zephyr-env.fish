# SPDX-License-Identifier: GPL-3.0-only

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
