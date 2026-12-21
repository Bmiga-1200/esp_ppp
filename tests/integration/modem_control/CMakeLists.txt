# SPDX-License-Identifier: GPL-3.0-only

cmake_minimum_required(VERSION 3.20)

set(KCONFIG_ROOT ${CMAKE_CURRENT_LIST_DIR}/../../../Kconfig)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(modem_control_integration)

target_sources(app PRIVATE
	src/main.c
	../../../src/modem/modem_control.c
	../../../src/modem/modem_fsm.c
	../../../src/modem/at_parser.c
	../../../src/modem/cred_store.c
	../../../src/led/led_logic.c
)

target_include_directories(app PRIVATE
	${CMAKE_CURRENT_LIST_DIR}/../../../src
	${CMAKE_CURRENT_LIST_DIR}/../../../src/modem
	${CMAKE_CURRENT_LIST_DIR}/../../../src/net
	${CMAKE_CURRENT_LIST_DIR}/../../../src/led
)

target_link_options(app PUBLIC
	"LINKER:--wrap=net_if_get_wifi_sta"
)
