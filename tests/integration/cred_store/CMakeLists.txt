# SPDX-License-Identifier: GPL-3.0-only

cmake_minimum_required(VERSION 3.20)

set(KCONFIG_ROOT ${CMAKE_CURRENT_LIST_DIR}/../../../Kconfig)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(cred_store_integration)

target_sources(app PRIVATE
	src/main.c
	../../../src/modem/cred_store.c
	../../../src/modem/cred_store_settings.c
)

target_include_directories(app PRIVATE
	${CMAKE_CURRENT_LIST_DIR}/../../../src
	${CMAKE_CURRENT_LIST_DIR}/../../../src/modem
)

target_link_options(app PUBLIC
	"LINKER:--wrap=settings_save_one"
	"LINKER:--wrap=settings_load_subtree_direct"
)
