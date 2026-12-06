SHELL := /bin/bash
.DEFAULT_GOAL := help

include scripts/pins.env

BOARD ?= $(shell tr -d '[:space:]' < board.txt)
BUILD_DIR := build/$(subst /,_,$(BOARD))
PORT ?=

.PHONY: help deps doctor setup env-check all ci build rebuild clean distclean \
	nuke-workspace flash monitor menuconfig test itest test-all lint

help:
	@printf '%s\n' \
	  'Targets: deps doctor setup all ci build rebuild clean distclean nuke-workspace' \
	  '         flash monitor menuconfig test itest test-all lint' \
	  'Use make deps explicitly on Debian/Ubuntu to install host packages.'

deps:
	@. /etc/os-release; \
	if [[ "$$ID" != debian && "$$ID" != ubuntu ]]; then \
	  echo 'make deps supports Debian/Ubuntu only.' >&2; exit 1; \
	fi
	sudo -A apt-get update
	sudo -A apt-get install -y git cmake ninja-build device-tree-compiler gcc g++ \
		python3 python3-venv wget xz-utils make

doctor:
	@scripts/doctor.sh

setup:
	@scripts/setup.sh

env-check:
	@if scripts/setup.sh --check >/dev/null 2>&1 \
	  && scripts/with-env.sh west --version >/dev/null 2>&1 \
	  && test -f "$$PWD/zephyr/zephyr/VERSION" \
	  && test -d "$$PWD/zephyr/sdk/zephyr-sdk-$(SDK_VERSION)"; then \
	  :; \
	elif [[ "$${ESP_PPP_NO_AUTOSETUP:-0}" == 1 ]]; then \
	  printf '%s\n' 'Environment is not ready; run make setup (or unset ESP_PPP_NO_AUTOSETUP).' >&2; \
	  exit 1; \
	else \
	  scripts/setup.sh; \
	fi

all: build test-all

ci:
	@$(MAKE) setup
	@$(MAKE) lint
	@$(MAKE) test-all
	@$(MAKE) build

build: env-check
	scripts/with-env.sh west build -p auto -b "$(BOARD)" -d "$(BUILD_DIR)" .

rebuild: env-check
	scripts/with-env.sh west build -p always -b "$(BOARD)" -d "$(BUILD_DIR)" .

clean:
	rm -rf build/ twister-out*/

distclean: clean
	rm -rf zephyr/.stamps/

nuke-workspace:
	@test "$(CONFIRM)" = yes || { echo 'Set CONFIRM=yes to delete zephyr/.' >&2; exit 1; }
	rm -rf zephyr/

flash: env-check
	@if [[ -n "$(PORT)" ]]; then \
	  scripts/with-env.sh west flash --esp-device "$(PORT)"; \
	else \
	  scripts/with-env.sh west flash; \
	fi

monitor: env-check
	@if scripts/with-env.sh python -c 'import serial.tools.miniterm' >/dev/null 2>&1; then \
	  if [[ -n "$(PORT)" ]]; then \
	    scripts/with-env.sh python -m serial.tools.miniterm "$(PORT)" 115200; \
	  else \
	    echo 'Usage: make monitor PORT=/dev/ttyUSB0'; exit 2; \
	  fi; \
	else \
	  echo 'pyserial is not installed; run scripts/with-env.sh python -m pip install pyserial' >&2; \
	  exit 1; \
	fi

menuconfig: env-check
	scripts/with-env.sh west build -t menuconfig -b "$(BOARD)" -d "$(BUILD_DIR)" .

test: env-check
	scripts/with-env.sh west twister -T tests --tag unit -p native_sim/native/64 --inline-logs

itest: env-check
	scripts/with-env.sh west twister -T tests --tag integration -p native_sim/native/64 --inline-logs

test-all: test itest

lint:
	@scripts/lint-contract.sh
