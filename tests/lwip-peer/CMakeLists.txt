# SPDX-License-Identifier: GPL-3.0-only
cmake_minimum_required(VERSION 3.16)
project(lwip_ppp_peer C)

set(LWIP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/lwip"
    CACHE PATH "Path to the lwIP source tree")
get_filename_component(LWIP_DIR "${LWIP_DIR}" ABSOLUTE)
if(NOT EXISTS "${LWIP_DIR}/src/netif/ppp/pppos.c")
  message(FATAL_ERROR "lwIP source not found at ${LWIP_DIR}; run make setup, git submodule update --init third_party/lwip, or pass -DLWIP_DIR=...")
endif()

set(LWIP_CORE_SOURCES
  ${LWIP_DIR}/src/core/def.c
  ${LWIP_DIR}/src/core/inet_chksum.c
  ${LWIP_DIR}/src/core/init.c
  ${LWIP_DIR}/src/core/ip.c
  ${LWIP_DIR}/src/core/mem.c
  ${LWIP_DIR}/src/core/memp.c
  ${LWIP_DIR}/src/core/netif.c
  ${LWIP_DIR}/src/core/pbuf.c
  ${LWIP_DIR}/src/core/raw.c
  ${LWIP_DIR}/src/core/stats.c
  ${LWIP_DIR}/src/core/sys.c
  ${LWIP_DIR}/src/core/udp.c
  ${LWIP_DIR}/src/core/tcp.c
  ${LWIP_DIR}/src/core/tcp_in.c
  ${LWIP_DIR}/src/core/tcp_out.c
  ${LWIP_DIR}/src/core/timeouts.c
  ${LWIP_DIR}/src/core/ipv4/icmp.c
  ${LWIP_DIR}/src/core/ipv4/ip4.c
  ${LWIP_DIR}/src/core/ipv4/ip4_addr.c
  ${LWIP_DIR}/src/core/ipv4/ip4_frag.c
)

file(GLOB LWIP_PPP_SOURCES "${LWIP_DIR}/src/netif/ppp/*.c")

add_executable(lwip-ppp-peer
  main.c
  ${LWIP_CORE_SOURCES}
  ${LWIP_PPP_SOURCES}
)

set_target_properties(lwip-ppp-peer PROPERTIES
  C_STANDARD 99
  C_STANDARD_REQUIRED ON
)
target_include_directories(lwip-ppp-peer PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${LWIP_DIR}/src/include
  ${LWIP_DIR}/contrib/ports/unix/port/include
)
target_compile_options(lwip-ppp-peer PRIVATE
  -Wall
  -Wextra
  -Wno-unused-parameter
)
