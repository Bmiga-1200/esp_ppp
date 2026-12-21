# SPDX-License-Identifier: GPL-3.0-only

cmake_minimum_required(VERSION 3.20)

set(KCONFIG_ROOT ${CMAKE_CURRENT_LIST_DIR}/../../../Kconfig)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(ppp_server_integration)

target_sources(app PRIVATE
	src/main.c
	../../../src/net/ppp_server.c
)

target_include_directories(app PRIVATE
	${CMAKE_CURRENT_LIST_DIR}/../../../src/net
)

target_link_options(app PUBLIC
	"LINKER:--wrap=net_if_get_first_by_type"
	"LINKER:--wrap=net_if_ipv4_addr_add"
	"LINKER:--wrap=net_if_ipv4_set_netmask_by_addr"
	"LINKER:--wrap=net_if_up"
	"LINKER:--wrap=net_if_down"
)
