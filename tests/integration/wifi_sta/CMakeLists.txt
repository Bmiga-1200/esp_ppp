# SPDX-License-Identifier: GPL-3.0-only

cmake_minimum_required(VERSION 3.20)

set(KCONFIG_ROOT ${CMAKE_CURRENT_LIST_DIR}/../../../Kconfig)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(wifi_sta_integration)

target_sources(app PRIVATE
	src/main.c
	../../../src/net/wifi_sta.c
	../../../src/net/wifi_retry.c
)

target_include_directories(app PRIVATE
	${CMAKE_CURRENT_LIST_DIR}/../../../src
	${CMAKE_CURRENT_LIST_DIR}/../../../src/modem
	${CMAKE_CURRENT_LIST_DIR}/../../../src/net
)
