SHELL := /bin/bash
.DEFAULT_GOAL := help

include scripts/pins.env

BOARD ?= $(shell tr -d '[:space:]' < board.txt)
BUILD_DIR := build/$(subst /,_,$(BOARD))
PORT ?=
PY ?= python3

HOST_TEST_DIR := tests/host
SIM_DISCOVER := -s $(HOST_TEST_DIR) -t .
LWIP_DIR ?= third_party/lwip
LWIP_PEER_DIR := tests/lwip-peer
LWIP_PEER_BUILD := build/lwip-peer
DIAG_CONF := scripts/diag.conf
NAT_DIAG_CONF := scripts/prj.nat-diag.conf

.PHONY: help deps doctor setup env-check all ci build rebuild diag-build \
	nat-diag-build clean distclean nuke-workspace flash monitor menuconfig \
	test itest test-all lint test-py sim-smoke sim-test sim-build lwip-peer sim-lwip-proof \
	doxygen

help:
	@printf '%s\n' \
	  'Targets: deps doctor setup all ci build rebuild diag-build nat-diag-build clean distclean nuke-workspace' \
	  '         flash monitor menuconfig test itest test-all lint test-py sim-smoke sim-test' \
	  '         lwip-peer sim-lwip-proof doxygen' \
	  'make deps checks host tools and prints install commands (no privilege use).' \
	  'make setup auto-provisions Zephyr, SDK, blobs, lwIP and esp32sim.' \
	  'test-all includes the live esp32sim suite (sim-test); sim-smoke is the quick subset.' \
	  'diag-build and nat-diag-build add diagnostic configs to the normal build directory.' \
	  'make doxygen generates API and guide docs in build/doxygen/html/ and a PDF manual.'

deps:
	@. /etc/os-release; \
	if [[ "$$ID" != debian && "$$ID" != ubuntu && "$${ID_LIKE:-}" != *debian* && "$${ID_LIKE:-}" != *ubuntu* ]]; then \
	  echo 'make deps supports Debian/Ubuntu (or derivatives) only.' >&2; exit 1; \
	fi; \
	missing=(); \
	for tool in git cmake ninja dtc gcc g++ python3 wget curl rustup xz make doxygen dot pdflatex makeindex; do \
	  if ! command -v "$$tool" >/dev/null 2>&1; then \
	    missing+=("$$tool"); \
	  fi; \
	done; \
	if [[ $${#missing[@]} -eq 0 ]]; then \
	  echo 'Host tools are present.'; \
	  exit 0; \
	fi; \
	echo 'make deps never runs privileged commands. Missing host tools:' >&2; \
	printf '  %s\n' "$${missing[@]}" >&2; \
	echo 'Install as root with:'; \
	echo '  apt-get update'; \
	echo '  apt-get install -y git cmake ninja-build device-tree-compiler gcc g++ python3 python3-venv wget curl rustup xz-utils make doxygen graphviz texlive-latex-base texlive-latex-recommended texlive-fonts-recommended texlive-latex-extra'; \
	echo 'Then run: rustup default stable'; \
	exit 1

doctor:
	@scripts/doctor.sh

setup:
	@scripts/setup.sh

env-check:
	@scripts/env-check.sh

all: build test-all doxygen

ci:
	@$(MAKE) setup
	@$(MAKE) lint
	@$(MAKE) test-all
	@$(MAKE) doxygen

build: env-check
	scripts/with-env.sh west build -p auto -b "$(BOARD)" -d "$(BUILD_DIR)" .

rebuild: env-check
	scripts/with-env.sh west build -p always -b "$(BOARD)" -d "$(BUILD_DIR)" .

# Both diagnostic targets reuse the normal build directory. Restore the release
# image with `make rebuild` afterwards.
diag-build: env-check
	scripts/with-env.sh west build -p always -b "$(BOARD)" -d "$(BUILD_DIR)" . \
		-- -DEXTRA_CONF_FILE="$(DIAG_CONF)"

nat-diag-build: env-check
	scripts/with-env.sh west build -p always -b "$(BOARD)" -d "$(BUILD_DIR)" . \
		-- -DEXTRA_CONF_FILE="$(NAT_DIAG_CONF)"

clean:
	rm -rf build*/ twister-out*/ .pytest_cache/

# Generates API and guide docs in build/doxygen/html/ and build/doxygen/refman.pdf
# (cleaned by `make clean`).
doxygen:
	@command -v doxygen >/dev/null 2>&1 || { \
	  echo 'doxygen is not installed; run make deps for install commands' >&2; exit 1; \
	}
	@doxygen Doxyfile
	@command -v pdflatex >/dev/null 2>&1 && command -v makeindex >/dev/null 2>&1 || { \
	  echo 'pdflatex/makeindex not installed; install TeX Live (for example texlive-latex-extra) to build the PDF' >&2; exit 1; \
	}
	@$(MAKE) -C build/doxygen/latex >/dev/null
	@mv build/doxygen/latex/refman.pdf build/doxygen/refman.pdf
	@rm -rf build/doxygen/latex
	@echo 'Docs generated in build/doxygen/html/index.html and build/doxygen/refman.pdf'

distclean: clean
	rm -rf zephyr/.stamps/

# Deletes the whole zephyr/ workspace, including zephyr/.venv and zephyr/tmp/.
# third_party/ submodules stay in place.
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

test-py:
	@$(PY) -m unittest discover -s $(HOST_TEST_DIR) -t . -p 'test_*.py' -v

# Live esp32sim tests. These start and stop the simulator themselves and need
# no visible window or human input.
sim-build:
	@$(MAKE) lwip-peer
	@$(MAKE) build

sim-smoke: sim-build
	@ESP_PPP_SIM_LIVE=1 $(PY) -m unittest discover $(SIM_DISCOVER) \
	  -p 'test_live_sim.py' -k smoke -v

sim-test: sim-build
	@ESP_PPP_SIM_LIVE=1 $(PY) -m unittest discover $(SIM_DISCOVER) \
	  -p 'test_live_sim.py' -v

lwip-peer: env-check
	@cmake -S $(LWIP_PEER_DIR) -B $(LWIP_PEER_BUILD) \
	  -DLWIP_DIR="$(abspath $(LWIP_DIR))"
	@cmake --build $(LWIP_PEER_BUILD) --parallel

sim-lwip-proof: sim-build
	@ESP_PPP_SIM_LIVE=1 $(PY) -m unittest discover $(SIM_DISCOVER) \
	  -p 'test_lwip_peer.py' -v

test: env-check test-py
	scripts/with-env.sh west twister -T tests --tag unit -p native_sim/native/64 --inline-logs

itest: env-check
	scripts/with-env.sh west twister -T tests --tag integration -p native_sim/native/64 --inline-logs

test-all: test itest sim-test sim-lwip-proof

lint:
	@scripts/lint-contract.sh
