# SPDX-License-Identifier: GPL-3.0-only

cmake_minimum_required(VERSION 3.20)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(esp_ppp)

target_sources(app PRIVATE src/main.c
	src/led/led.c src/led/led_logic.c
	src/modem/at_parser.c src/modem/modem_fsm.c src/modem/modem_uart.c
	src/modem/modem_control.c src/modem/cred_store.c
	src/modem/cred_store_settings.c
	src/net/wifi_sta.c src/net/wifi_retry.c src/net/ppp_server.c
	src/net/nat.c src/net/nat_plan.c src/net/netprobe.c
	src/net/netprobe_flight.c)

target_include_directories(app PRIVATE
	src
	src/modem
	src/net
	src/led
)
