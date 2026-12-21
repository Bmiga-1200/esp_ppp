# SPDX-License-Identifier: GPL-3.0-only

cmake_minimum_required(VERSION 3.20)

set(KCONFIG_ROOT ${CMAKE_CURRENT_LIST_DIR}/../../../Kconfig)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(netprobe_test)

target_sources(app PRIVATE src/main.c ../../../src/net/netprobe.c
	../../../src/net/netprobe_flight.c)
target_include_directories(app PRIVATE
	../../../src
	../../../src/modem
)
