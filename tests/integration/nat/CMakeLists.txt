# SPDX-License-Identifier: GPL-3.0-only

cmake_minimum_required(VERSION 3.20)

set(KCONFIG_ROOT ${CMAKE_CURRENT_LIST_DIR}/../../../Kconfig)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(nat_integration)

target_sources(app PRIVATE
	src/main.c
	../../../src/net/nat.c
	../../../src/net/nat_plan.c
)

target_include_directories(app PRIVATE
	${CMAKE_CURRENT_LIST_DIR}/../../../src/net
)

target_link_options(app PUBLIC
	"LINKER:--wrap=net_mgmt_add_event_callback"
	"LINKER:--wrap=net_if_get_wifi_sta"
	"LINKER:--wrap=net_if_get_first_by_type"
	"LINKER:--wrap=net_if_is_wifi"
	"LINKER:--wrap=net_if_ipv4_route_add"
	"LINKER:--wrap=net_ipv4_table_rule_add"
)
