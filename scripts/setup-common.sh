#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Shared pins, workspace paths, stage list and dependency checks for
# setup.sh, doctor.sh and env-check.sh.
#
# Inputs: scripts/pins.env (sourced) and the repository root derived from this
# script. Side effects: sets shell variables and defines helper functions only;
# no files are written and no privileged commands run. Helpers read git state,
# submodule contents and the esp32sim tree, and print failure diagnostics to
# stderr. Results are returned as shell status or stdout values where noted.

ROOT=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
WORKSPACE="$ROOT/zephyr"
PINS_FILE="$ROOT/scripts/pins.env"

set -a
source "$PINS_FILE"
set +a

PINS_HASH=$(awk '/^[A-Za-z_][A-Za-z0-9_]*=/ { print }' "$PINS_FILE" | sha256sum | cut -d' ' -f1)
STAGES=(host-check venv west-install west-init project-filter west-update python-deps sdk blobs lwip esp32sim)
HOST_TOOLS=(git ninja dtc gcc g++ python3 xz make cargo curl doxygen dot pdflatex makeindex)
RUST_MIN_VERSION=1.87
SIM_REL="third_party/esp32sim"
LWIP_REL="third_party/lwip"
SIM_DIR="$ROOT/$SIM_REL"
SIM_BIN="$SIM_DIR/target/release/esp32sim"
SIM_ROM_DIR="$SIM_DIR/web/wasm/fw"
LWIP_DIR="$ROOT/$LWIP_REL"

# Return 0 when the submodule at dir matches the gitlink at HEAD:rel.
submodule_revision_ok() {
	local rel=$1 dir=$2 expected actual

	[[ -e "$dir/.git" ]] || return 1
	expected=$(git -C "$ROOT" rev-parse --verify "HEAD:$rel" 2>/dev/null) || return 1
	actual=$(git -C "$dir" rev-parse --verify HEAD 2>/dev/null) || return 1
	[[ -n "$expected" && "$actual" == "$expected" ]]
}

# Return 0 when the esp32sim submodule matches its pinned gitlink commit.
esp32sim_revision_ok() {
	submodule_revision_ok "$SIM_REL" "$SIM_DIR"
}

# Return 0 when the esp32sim binary exists, is executable and responds to
# --help without writing to the workspace.
esp32sim_binary_ok() {
	[[ -x "$SIM_BIN" ]] && "$SIM_BIN" --help >/dev/null 2>&1
}

# Print "<name> <sha256>" mask ROM entries from the esp32sim asset script.
esp32sim_rom_hashes() {
	awk '
		/^ROMS="/ { in_roms = 1; sub(/^ROMS="/, "") }
		in_roms {
			line = $0
			done = sub(/"$/, "", line)
			print line
			if (done) exit
		}
	' "$SIM_DIR/tools/fetch-rom-elfs.sh" 2>/dev/null
}

# Return 0 when every expected mask ROM exists with its pinned SHA-256.
esp32sim_roms_ok() {
	local name hash actual count=0

	while read -r name hash; do
		[[ -n "$name" && -n "$hash" ]] || continue
		[[ -f "$SIM_ROM_DIR/$name" ]] || return 1
		actual=$(sha256sum "$SIM_ROM_DIR/$name" 2>/dev/null | awk '{ print $1 }') || return 1
		[[ "$actual" == "$hash" ]] || return 1
		count=$((count + 1))
	done < <(esp32sim_rom_hashes)
	[[ $count -gt 0 ]]
}

# Return 0 when the esp32sim checkout, binary and mask ROMs are valid; print a
# reason to stderr on the first failure.
esp32sim_ok() {
	esp32sim_revision_ok || {
		printf 'esp32sim checkout missing or revision mismatch at %s\n' "$SIM_DIR" >&2
		return 1
	}
	esp32sim_binary_ok || {
		printf 'esp32sim binary missing or cannot run at %s\n' "$SIM_BIN" >&2
		return 1
	}
	esp32sim_roms_ok || {
		printf 'esp32sim mask ROMs missing or hash mismatch in %s\n' "$SIM_ROM_DIR" >&2
		return 1
	}
}

# Return 0 when the lwIP submodule matches its pinned gitlink commit.
lwip_revision_ok() {
	submodule_revision_ok "$LWIP_REL" "$LWIP_DIR"
}

# Return 0 when the lwIP checkout is pinned and contains required test sources;
# print the failure reason to stderr.
lwip_ok() {
	lwip_revision_ok || {
		printf 'lwIP checkout missing or revision mismatch at %s\n' "$LWIP_DIR" >&2
		return 1
	}
	[[ -f "$LWIP_DIR/src/Filelists.cmake" &&
	   -f "$LWIP_DIR/src/netif/ppp/pppos.c" ]] || {
		printf 'lwIP source files missing in %s\n' "$LWIP_DIR" >&2
		return 1
	}
}
