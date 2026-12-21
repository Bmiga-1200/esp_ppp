# SPDX-License-Identifier: GPL-3.0-only

cmake_minimum_required(VERSION 3.20)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(wifi_retry_test)

target_sources(app PRIVATE src/main.c ../../../src/net/wifi_retry.c)
