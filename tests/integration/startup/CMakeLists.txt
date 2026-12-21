# SPDX-License-Identifier: GPL-3.0-only

cmake_minimum_required(VERSION 3.20)

set(KCONFIG_ROOT ${CMAKE_CURRENT_LIST_DIR}/../../../Kconfig)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(startup_integration)

set(MAIN_SRC ${CMAKE_CURRENT_LIST_DIR}/../../../src/main.c)
set_source_files_properties(${MAIN_SRC} PROPERTIES
	COMPILE_DEFINITIONS "main=esp_ppp_main")

target_sources(app PRIVATE
	src/main.c
	${MAIN_SRC}
)

target_include_directories(app PRIVATE
	${CMAKE_CURRENT_LIST_DIR}/../../../src
	${CMAKE_CURRENT_LIST_DIR}/../../../src/modem
	${CMAKE_CURRENT_LIST_DIR}/../../../src/net
	${CMAKE_CURRENT_LIST_DIR}/../../../src/led
)

target_link_options(app PUBLIC
	"LINKER:--wrap=sys_reboot"
)
