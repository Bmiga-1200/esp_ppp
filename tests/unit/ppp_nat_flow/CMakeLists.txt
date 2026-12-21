# SPDX-License-Identifier: GPL-3.0-only

cmake_minimum_required(VERSION 3.20)

# The repo Kconfig is needed for CONFIG_ESP_PPP_WIFI_MAX_RETRY in wifi_sta.c.
set(KCONFIG_ROOT ${CMAKE_CURRENT_LIST_DIR}/../../../Kconfig)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(ppp_nat_flow_test)

target_sources(app PRIVATE
	src/main.c
	../../../src/net/nat.c
	../../../src/net/nat_plan.c
	../../../src/net/ppp_server.c
	../../../src/net/wifi_sta.c
	../../../src/net/wifi_retry.c
)

target_include_directories(app PRIVATE
	${CMAKE_CURRENT_LIST_DIR}/../../../src
	${CMAKE_CURRENT_LIST_DIR}/../../../src/modem
	${CMAKE_CURRENT_LIST_DIR}/../../../src/net
	${ZEPHYR_BASE}/subsys/net/ip
	${ZEPHYR_BASE}/subsys/net/l2/ppp
)
