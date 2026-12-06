#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
#
# Rules: no numeric GPIO/pin/UART identifiers, GPIO_ACTIVE_* or UART names in
# C; no password/PSK logging; no enabled PPP PAP. Add lint-allow: with a reason
# only for an intentional, reviewed exception.

set -u
ROOT=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
FAILED=0

check_file() {
	local file=$1 pattern=$2 message=$3
	while IFS= read -r line; do
		[[ "$line" == *lint-allow:* ]] && continue
		printf 'FAIL %s: %s\n' "$file" "$line"
		printf '  rule: %s\n' "$message"
		FAILED=1
	done < <(grep -nE "$pattern" "$file" || true)
}

while IFS= read -r -d '' file; do
	check_file "$file" 'GPIO_ACTIVE_[A-Z0-9_]+' 'GPIO polarity belongs in devicetree'
	check_file "$file" '"[^"]*uart[0-9]+[^"]*"' 'UART device names belong in devicetree'
	check_file "$file" '\b(GPIO|PIN|UART)[_[:space:]]*[0-9]+\b|\b(pin|gpio|uart)[_[:space:]]*=[[:space:]]*[0-9]+' \
		'hardware indices and pin numbers must come from devicetree'
	check_file "$file" 'LOG_[A-Z]+[[:space:]]*\([^)]*(password|passwd|passphrase|psk|secret)' \
		'never log credentials'
done < <(find "$ROOT/src" -type f \( -name '*.c' -o -name '*.h' \) -print0)

while IFS= read -r file; do
	[[ -f "$ROOT/$file" ]] || continue
	if grep -nE '^[[:space:]]*CONFIG_NET_L2_PPP_PAP[[:space:]]*=[[:space:]]*(y|m|1)([[:space:]]|$)' "$ROOT/$file"; then
		printf 'FAIL %s: PPP PAP must remain disabled\n' "$file"
		FAILED=1
	fi
done < <(git -C "$ROOT" ls-files --cached --others --exclude-standard -- '*.conf' '*.overlay' 'prj.conf' 'Kconfig')

if [[ $FAILED -eq 0 ]]; then
	echo 'PASS contract lint'
fi
exit "$FAILED"
