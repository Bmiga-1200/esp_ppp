# SPDX-License-Identifier: GPL-3.0-only

cmake_minimum_required(VERSION 3.20)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(led_logic_test)

target_sources(app PRIVATE src/main.c ../../../src/led/led_logic.c)
target_include_directories(app PRIVATE ../../../src/led)
