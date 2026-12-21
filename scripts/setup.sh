#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Owner-run workspace provisioning invoked by make setup
# (docs/07-build-and-environment.md).
#
# Stages: host-check, venv, west-install, west-init, project-filter,
# west-update, python-deps, sdk, blobs, lwip, esp32sim.  Inputs are
# scripts/pins.env, .gitmodules and the checked-out submodule gitlinks.
# Side effects stay inside the repository workspace: zephyr/.venv,
# zephyr/.stamps, zephyr/.logs/<stage>.log, zephyr/sdk, the zephyr/ west tree
# and modules, submodule content under third_party/, and the esp32sim build
# and mask ROMs.  Stages may fetch from the network and may adopt or replace
# stale toolchain components.  The script never uses sudo and changes no
# system path.  Progress goes to stdout; a failed stage prints its log tail
# to stderr and exits 1.  --dry-run prints the stage plan without changing
# files; --check verifies stage stamps and submodule state without writing;
# usage errors exit 2.

set -Eeuo pipefail
export PYTHONDONTWRITEBYTECODE=1

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
source "$SCRIPT_DIR/setup-common.sh"

TREE="$WORKSPACE/zephyr"
VENV="$WORKSPACE/.venv"
STAMP_DIR="$WORKSPACE/.stamps"
LOG_DIR="$WORKSPACE/.logs"
SDK_BASE="$WORKSPACE/sdk"
SDK_DIR="$SDK_BASE/zephyr-sdk-$SDK_VERSION"
SDK_DTC="$SDK_DIR/hosttools/sysroots/x86_64-pokysdk-linux/usr/bin/dtc"
TOOLCHAIN_BIN="$SDK_DIR/gnu/$SDK_TOOLCHAINS/bin/$SDK_TOOLCHAINS-gcc"
INSTALL_ROOT_FILE="$STAMP_DIR/install-root"
PROJECT_FILTER="-.*, +$(printf '%s' "$MODULES" | sed 's/,/,+/g')"

host_check() {
	local failed=0
	local cmake_version rustc_version

	for tool in "${HOST_TOOLS[@]}"; do
		if ! command -v "$tool" >/dev/null 2>&1; then
			printf 'missing host tool: %s\n' "$tool" >&2
			failed=1
		fi
	done
	if command -v rustc >/dev/null 2>&1; then
		rustc_version=$(rustc --version | awk '{ print $2 }')
		if [[ "$(printf '%s\n' "$RUST_MIN_VERSION" "$rustc_version" | sort -V | head -n1)" != "$RUST_MIN_VERSION" ]]; then
			printf 'rustc >= %s required (found %s); run rustup default stable\n' \
				"$RUST_MIN_VERSION" "$rustc_version" >&2
			failed=1
		fi
	else
		printf 'missing host tool: rustc\n' >&2
		failed=1
	fi
	if command -v cmake >/dev/null 2>&1; then
		cmake_version=$(cmake --version | awk 'NR == 1 { print $3 }')
		if [[ "$(printf '%s\n' 3.20 "$cmake_version" | sort -V | head -n1)" != 3.20 ]]; then
			printf 'cmake >= 3.20 required (found %s)\n' "$cmake_version" >&2
			failed=1
		fi
	fi
	if command -v python3 >/dev/null 2>&1 && ! python3 -m venv --help >/dev/null 2>&1; then
		printf 'python3 venv module is unavailable\n' >&2
		failed=1
	fi
	return "$failed"
}

west_cmd() {
	(
		cd "$WORKSPACE"
		ZEPHYR_BASE="$TREE" \
		ZEPHYR_SDK_INSTALL_DIR="$SDK_DIR" \
		ZEPHYR_TOOLCHAIN_VARIANT=zephyr \
			"$VENV/bin/python3" -m west "$@"
	)
}

install_root_ok() {
	local installed

	[[ -f "$INSTALL_ROOT_FILE" ]] || {
		printf 'missing install root stamp %s\n' "$INSTALL_ROOT_FILE" >&2
		return 1
	}
	IFS= read -r installed < "$INSTALL_ROOT_FILE" || return 1
	[[ "$installed" == "$ROOT" ]] || {
		printf 'install root %s does not match %s\n' "$installed" "$ROOT" >&2
		return 1
	}
}

install_root_stale() {
	local installed

	[[ -f "$INSTALL_ROOT_FILE" ]] || return 1
	IFS= read -r installed < "$INSTALL_ROOT_FILE" || return 1
	[[ "$installed" != "$ROOT" ]]
}

venv_basic_ok() {
	[[ -x "$VENV/bin/python3" && -f "$VENV/pyvenv.cfg" ]] || {
		printf 'venv missing at %s\n' "$VENV" >&2
		return 1
	}
	PYTHONDONTWRITEBYTECODE=1 "$VENV/bin/python3" --version >/dev/null 2>&1 || {
		printf 'venv python3 cannot run\n' >&2
		return 1
	}
	PYTHONDONTWRITEBYTECODE=1 "$VENV/bin/python3" -c \
		'import sys; raise SystemExit(sys.prefix == sys.base_prefix)' || {
		printf 'venv python3 is not an isolated environment\n' >&2
		return 1
	}
}

venv_ok() {
	local shebang

	install_root_ok || return 1
	venv_basic_ok || return 1
	[[ -x "$VENV/bin/west" ]] || {
		printf 'venv west missing at %s\n' "$VENV/bin/west" >&2
		return 1
	}
	"$VENV/bin/west" --version >/dev/null 2>&1 || {
		printf 'venv west cannot run\n' >&2
		return 1
	}
	IFS= read -r shebang < "$VENV/bin/west" || return 1
	shebang=${shebang#\#!}
	[[ "$shebang" == "$ROOT/"* ]] || {
		printf 'west shebang %s is outside %s\n' "$shebang" "$ROOT" >&2
		return 1
	}
}

west_install_ok() {
	install_root_ok || return 1
	[[ -x "$VENV/bin/python3" ]] || {
		printf 'venv python3 missing\n' >&2
		return 1
	}
	"$VENV/bin/python3" -m west --version | grep -Fqx "West version: v$WEST_VERSION" || {
		printf 'west %s is not installed\n' "$WEST_VERSION" >&2
		return 1
	}
}

zephyr_revision_ok() {
	[[ -d "$TREE/.git" ]] &&
		[[ "$(git -C "$TREE" rev-parse HEAD 2>/dev/null)" == "$ZEPHYR_REV" ]]
}

west_init_ok() {
	zephyr_revision_ok &&
		[[ -f "$WORKSPACE/.west/config" ]] &&
		grep -Eq '^[[:space:]]*path[[:space:]]*=[[:space:]]*zephyr[[:space:]]*$' "$WORKSPACE/.west/config" &&
		grep -Eq '^[[:space:]]*file[[:space:]]*=[[:space:]]*west\.yml[[:space:]]*$' "$WORKSPACE/.west/config"
}

project_filter_ok() {
	{
		[[ -f "$WORKSPACE/.west/config" ]] &&
			grep -Fqx "project-filter = $PROJECT_FILTER" "$WORKSPACE/.west/config"
	} || west_update_ok
}

west_update_ok() {
	local module expected path actual

	IFS=, read -ra modules <<< "$MODULES"
	for module in "${modules[@]}"; do
		expected=$(west_cmd list -f '{revision}' "$module" 2>/dev/null) || return 1
		path=$(west_cmd list -f '{path}' "$module" 2>/dev/null) || return 1
		[[ -n "$expected" && -d "$WORKSPACE/$path/.git" ]] || return 1
		actual=$(git -C "$WORKSPACE/$path" rev-parse HEAD 2>/dev/null) || return 1
		[[ "$actual" == "$expected" ]] || return 1
	done
}

python_deps_ok() {
	install_root_ok || return 1
	[[ -x "$VENV/bin/python3" ]] || {
		printf 'venv python3 missing\n' >&2
		return 1
	}
	if west_cmd help packages >/dev/null 2>&1; then
		PIP_NO_CACHE_DIR=1 PIP_DISABLE_PIP_VERSION_CHECK=1 \
			west_cmd packages pip --install -- --dry-run --no-index >/dev/null 2>&1
	else
		PIP_NO_CACHE_DIR=1 PIP_DISABLE_PIP_VERSION_CHECK=1 \
			"$VENV/bin/python3" -m pip install --dry-run --no-index \
			-r "$TREE/scripts/requirements.txt" >/dev/null 2>&1
	fi
}

sdk_ok() {
	install_root_ok || return 1
	[[ -f "$SDK_DIR/sdk_version" ]] &&
		[[ "$(tr -d '[:space:]' < "$SDK_DIR/sdk_version")" == "$SDK_VERSION" ]] || {
		printf 'SDK %s missing or version mismatch\n' "$SDK_DIR" >&2
		return 1
	}
	[[ -x "$TOOLCHAIN_BIN" ]] || {
		printf 'SDK gcc missing at %s\n' "$TOOLCHAIN_BIN" >&2
		return 1
	}
	"$TOOLCHAIN_BIN" --version >/dev/null 2>&1 || {
		printf 'SDK gcc cannot run at %s\n' "$TOOLCHAIN_BIN" >&2
		return 1
	}
	[[ -x "$SDK_DTC" ]] || {
		printf 'SDK dtc missing at %s\n' "$SDK_DTC" >&2
		return 1
	}
	"$SDK_DTC" --version >/dev/null 2>&1 || {
		printf 'SDK dtc cannot run at %s\n' "$SDK_DTC" >&2
		return 1
	}
}

blobs_ok() {
	local rows
	rows=$(west_cmd blobs list hal_espressif 2>/dev/null) || return 1
	[[ -n "$rows" ]] && ! awk '$2 != "A" { found = 1 } END { exit !found }' <<< "$rows"
}

stage_ok() {
	case "$1" in
		host-check) host_check ;;
		venv) venv_ok ;;
		west-install) west_install_ok ;;
		west-init) west_init_ok ;;
		project-filter) project_filter_ok ;;
		west-update) west_update_ok ;;
		python-deps) python_deps_ok ;;
		sdk) sdk_ok ;;
		blobs) blobs_ok ;;
		lwip) lwip_ok ;;
		esp32sim) esp32sim_ok ;;
		*) return 2 ;;
	esac
}

stage_verify() {
	case "$1" in
		# west is installed by the next stage, so only check the interpreter here.
		venv) venv_basic_ok ;;
		*) stage_ok "$1" ;;
	esac
}

stamp_ok() {
	[[ -f "$STAMP_DIR/$1" ]] && [[ "$(<"$STAMP_DIR/$1")" == "$PINS_HASH" ]]
}

toolchain_stage() {
	case "$1" in
		venv | west-install | python-deps | sdk) return 0 ;;
		*) return 1 ;;
	esac
}

plan_stage() {
	local stage=$1 reason

	if stamp_ok "$stage"; then
		if toolchain_stage "$stage" && install_root_stale; then
			printf 'run'
			printf ' (install root changed)\n' >&2
		elif [[ "$stage" == lwip || "$stage" == esp32sim ]] &&
		     ! reason=$(stage_ok "$stage" 2>&1); then
			printf 'run'
			[[ -z "$reason" ]] || printf ' (%s)\n' "$reason" >&2
		else
			printf 'skip'
		fi
	elif reason=$(stage_ok "$stage" 2>&1); then
		printf 'adopt'
	else
		printf 'run'
		[[ -z "$reason" ]] || printf ' (%s)\n' "$reason" >&2
	fi
}

write_stamp() {
	local stage=$1
	mkdir -p "$STAMP_DIR"
	printf '%s\n' "$PINS_HASH" > "$STAMP_DIR/$stage.tmp"
	mv "$STAMP_DIR/$stage.tmp" "$STAMP_DIR/$stage"
}

write_install_root() {
	mkdir -p "$STAMP_DIR"
	printf '%s\n' "$ROOT" > "$INSTALL_ROOT_FILE.tmp"
	mv "$INSTALL_ROOT_FILE.tmp" "$INSTALL_ROOT_FILE"
}

run_west_init() {
	mkdir -p "$WORKSPACE"
	if [[ ! -d "$TREE/.git" ]]; then
		if [[ -e "$TREE" ]]; then
			printf 'Refusing to replace non-git Zephyr path: %s\n' "$TREE" >&2
			return 1
		fi
		git init "$TREE"
		git -C "$TREE" remote add origin "$ZEPHYR_URL"
	fi
	if ! zephyr_revision_ok; then
		if [[ -n "$(git -C "$TREE" status --porcelain)" ]]; then
			printf 'Refusing to change a dirty Zephyr checkout: %s\n' "$TREE" >&2
			return 1
		fi
		git -C "$TREE" fetch --depth=1 origin "$ZEPHYR_REV"
		git -C "$TREE" checkout --detach "$ZEPHYR_REV"
	fi
	if [[ ! -f "$WORKSPACE/.west/config" ]]; then
		(cd "$WORKSPACE" && "$VENV/bin/python3" -m west init -l zephyr)
	elif ! west_init_ok; then
		printf 'Existing .west/config does not match the pinned workspace layout.\n' >&2
		return 1
	fi
}

run_project_filter() {
	west_cmd config manifest.project-filter -- "$PROJECT_FILTER"
}

run_west_update() {
	west_cmd update --narrow -o=--depth=1
}

run_python_deps() {
	if west_cmd help packages >/dev/null 2>&1; then
		west_cmd packages pip --install
	else
		"$VENV/bin/python3" -m pip install -r "$TREE/scripts/requirements.txt"
	fi
}

run_sdk() {
	local sdk_home

	mkdir -p "$SDK_BASE"
	# Hide the user's CMake package registry so west installs the pinned SDK
	# into this workspace instead of reusing an SDK from another checkout.
	sdk_home=$(mktemp -d "$WORKSPACE/.sdk-home.XXXXXX")
	if ! (
		cd "$WORKSPACE"
		HOME="$sdk_home" \
		ZEPHYR_BASE="$TREE" \
		ZEPHYR_SDK_INSTALL_DIR="$SDK_DIR" \
		ZEPHYR_TOOLCHAIN_VARIANT=zephyr \
			"$VENV/bin/python3" -m west sdk install --version "$SDK_VERSION" \
				--install-base "$SDK_BASE" \
				--gnu-toolchains "$SDK_TOOLCHAINS"
	); then
		rm -rf "$sdk_home"
		return 1
	fi
	rm -rf "$sdk_home"
}

run_blobs() {
	west_cmd blobs fetch hal_espressif
}

ensure_submodule() {
	local rel=$1 dir=$2 label=$3

	if [[ -e "$dir/.git" ]]; then
		if ! git -C "$dir" rev-parse --git-dir >/dev/null 2>&1; then
			printf 'Refusing to replace non-submodule %s path: %s\n' "$label" "$dir" >&2
			return 1
		fi
		if [[ -n "$(git -C "$dir" status --porcelain --untracked-files=no)" ]]; then
			printf 'Refusing to change a dirty %s submodule: %s\n' "$label" "$dir" >&2
			return 1
		fi
	elif [[ -e "$dir" ]]; then
		if [[ ! -d "$dir" || -n "$(find "$dir" -mindepth 1 -maxdepth 1 -print -quit)" ]]; then
			printf 'Refusing to replace non-submodule %s path: %s\n' "$label" "$dir" >&2
			return 1
		fi
	fi
	git -C "$ROOT" submodule update --init --depth 1 -- "$rel"
}

run_lwip() {
	ensure_submodule "$LWIP_REL" "$LWIP_DIR" lwIP
}

run_esp32sim() {
	ensure_submodule "$SIM_REL" "$SIM_DIR" esp32sim
	(cd "$SIM_DIR" && cargo build --release --locked --bin esp32sim)
	(cd "$SIM_DIR" && tools/fetch-demo-assets.sh --no-linux)
}

run_stage() {
	case "$1" in
		host-check) host_check ;;
		venv) python3 -m venv "$VENV" ;;
		west-install) "$VENV/bin/python3" -m pip install "west==$WEST_VERSION" ;;
		west-init) run_west_init ;;
		project-filter) run_project_filter ;;
		west-update) run_west_update ;;
		python-deps) run_python_deps ;;
		sdk) run_sdk ;;
		blobs) run_blobs ;;
		lwip) run_lwip ;;
		esp32sim) run_esp32sim ;;
		*) return 2 ;;
	esac
}

if [[ "${1:-}" == --check ]]; then
	[[ $# -eq 1 ]] || { echo 'Usage: setup.sh --check' >&2; exit 2; }
	for stage in "${STAGES[@]}"; do
		stamp_ok "$stage" || exit 1
	done
	lwip_ok >/dev/null 2>&1 || exit 1
	esp32sim_ok >/dev/null 2>&1 || exit 1
	exit 0
fi

if [[ "${1:-}" == --dry-run ]]; then
	[[ $# -eq 1 ]] || { echo 'Usage: setup.sh --dry-run' >&2; exit 2; }
	for stage in "${STAGES[@]}"; do
		printf '%s: %s\n' "$stage" "$(plan_stage "$stage")"
	done
	exit 0
fi

[[ $# -eq 0 ]] || { echo 'Usage: setup.sh [--dry-run|--check]' >&2; exit 2; }
for stage in "${STAGES[@]}"; do
	action=$(plan_stage "$stage")
	printf '%s: %s\n' "$stage" "$action"
	if [[ "$action" == skip ]]; then
		continue
	fi
	mkdir -p "$LOG_DIR"
	if [[ "$action" == adopt ]]; then
		printf 'Adopted existing stage; pins sha256=%s\n' "$PINS_HASH" > "$LOG_DIR/$stage.log"
	else
		if toolchain_stage "$stage"; then
			write_install_root
		fi
		if ! run_stage "$stage" > "$LOG_DIR/$stage.log" 2>&1; then
			printf 'FAILED stage %s; log: %s\n' "$stage" "$LOG_DIR/$stage.log" >&2
			tail -n 40 "$LOG_DIR/$stage.log" >&2
			exit 1
		fi
		if ! stage_verify "$stage" >> "$LOG_DIR/$stage.log" 2>&1; then
			printf 'FAILED verification for stage %s; log: %s\n' "$stage" "$LOG_DIR/$stage.log" >&2
			tail -n 40 "$LOG_DIR/$stage.log" >&2
			exit 1
		fi
	fi
	write_stamp "$stage"
done
write_install_root
