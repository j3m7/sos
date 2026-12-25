#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of tools/board/torture.py without a board: whole runs against a board in memory
# (tools/test/torture-test.py), and its guards before any connection: --who required, the board's
# slot held under that exact name, levels and lanes that aren't built refused. Exits with the
# number of failed checks.
#
# Run by hand after a change to the harness: not in the host tests, CI or pr-ready, since the load test
# is for sizing the board's limits.
#
# Usage: tools/test/torture-test.sh

set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
torture=$root/tools/board/torture.py
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
export SOS_BOARD_SLOTS=$tmp/slots SOS_BOARDS_CONF=$tmp/boards.conf
printf '[CCCCCCCCCCCCCCCC]\nname = bench\nshared = yes\nopen = yes\nhost = board.invalid\n' > "$SOS_BOARDS_CONF"
unset SOS_BOARD_LOCK_NOW
failed=0
fail() { echo "FAIL: $*"; failed=$((failed + 1)); }

timeout 120 python3 -I "$root/tools/test/torture-test.py" || failed=$((failed + $?))

out=$(timeout 30 python3 -I "$torture" run --out "$tmp/o1" 2>&1); status=$?
[[ $status -eq 2 && $out == *"--who"* ]] || fail "no --who: status $status: $out"
out=$(timeout 30 python3 -I "$torture" run --who Alice --board bench --out "$tmp/o2" 2>&1); status=$?
[[ $status -eq 2 && $out == *"is free"* ]] || fail "free slot: status $status: $out"
[[ ! -e $tmp/o2 ]] || fail "a refused run made its output directory"
"$root/tools/board/lock.sh" take --who "Alice Smith" --expect 5 --note t --board bench >/dev/null
out=$(timeout 30 python3 -I "$torture" run --who Alice --board bench --out "$tmp/o3" 2>&1); status=$?
[[ $status -eq 2 && $out == *"held by 'Alice Smith', not 'Alice'"* ]] || fail "another holder: status $status: $out"
for args in "--level 3" "--only mail" "--users root,claude"; do
    # shellcheck disable=SC2086
    out=$(timeout 30 python3 -I "$torture" run --who Alice --board bench $args 2>&1); status=$?
    [[ $status -eq 2 ]] || fail "$args: status $status: $out"
done

if [[ $failed -eq 0 ]]; then
    echo "torture: all passed"
fi
exit "$failed"
