# SPDX-License-Identifier: GPL-3.0-only

cmake_minimum_required(VERSION 3.20)

# The repo Kconfig is needed for CONFIG_ESP_PPP_WIFI_MAX_RETRY in wifi_sta.c.
set(KCONFIG_ROOT ${CMAKE_CURRENT_LIST_DIR}/../../../Kconfig)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(nat_route_forward_test)

# The host SYN fixture: exact bytes of a host TCP SYN on ppp0, turned into a
# C array here so the test cannot drift from the fixture file.
set(HOST_SYN_HEX ${CMAKE_CURRENT_LIST_DIR}/fixtures/host_syn_tcp443.hex)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${HOST_SYN_HEX})

if(NOT EXISTS ${HOST_SYN_HEX})
  message(FATAL_ERROR "missing fixture ${HOST_SYN_HEX}")
endif()

file(READ ${HOST_SYN_HEX} host_syn_raw)
string(REGEX REPLACE "#[^\n]*\n" "" host_syn_raw "${host_syn_raw}")
string(REGEX REPLACE "#[^\n]*$" "" host_syn_raw "${host_syn_raw}")
string(REGEX REPLACE "[ \t\r\n]" "" host_syn_hex "${host_syn_raw}")
string(LENGTH "${host_syn_hex}" host_syn_hex_len)
math(EXPR host_syn_len "${host_syn_hex_len} / 2")

if(host_syn_len LESS 20)
  message(FATAL_ERROR "fixture ${HOST_SYN_HEX} holds only ${host_syn_len} bytes")
endif()

math(EXPR host_syn_last "${host_syn_len} - 1")
set(host_syn_array "")
foreach(idx RANGE ${host_syn_last})
  math(EXPR off "${idx} * 2")
  string(SUBSTRING "${host_syn_hex}" ${off} 2 byte)
  string(APPEND host_syn_array " 0x${byte},")
  math(EXPR col "${idx} % 8")
  if(col EQUAL 7)
    string(APPEND host_syn_array "\n")
  endif()
endforeach()

file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/host_syn_fixture.h
"/* Generated from fixtures/host_syn_tcp443.hex at configure time. */
static const unsigned char host_syn_tcp443[] = {
${host_syn_array}};
#define HOST_SYN_TCP443_LEN ${host_syn_len}
")

target_sources(app PRIVATE
	src/main.c
	../../../src/net/nat.c
	../../../src/net/nat_plan.c
	../../../src/net/wifi_sta.c
	../../../src/net/wifi_retry.c
)

target_include_directories(app PRIVATE
	${CMAKE_CURRENT_LIST_DIR}/../../../src
	${CMAKE_CURRENT_LIST_DIR}/../../../src/modem
	${CMAKE_CURRENT_LIST_DIR}/../../../src/net
	${CMAKE_CURRENT_BINARY_DIR}
)
