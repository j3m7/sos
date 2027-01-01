#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of tools/board/perm-soak.py without a board: its pure parts against fake board output
# (tools/test/perm-soak-test.py: the model, the seed, the refusal classifier, the readers, the CSV),
# and its guards before any connection: --who required, the board's slot held under that exact
# name. Exits with the number of failed checks.
#
# Usage: tools/test/perm-soak-test.sh

set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
soak=$root/tools/board/perm-soak.py
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
export TMPDIR=$tmp        # the soaks the checks make, never closed, go with it
export SOS_BOARD_SLOTS=$tmp/slots SOS_BOARDS_CONF=$tmp/boards.conf
printf '[CCCCCCCCCCCCCCCC]\nname = bench\nshared = yes\nopen = yes\nhost = board.invalid\n' > "$SOS_BOARDS_CONF"
unset SOS_BOARD_LOCK_NOW
failed=0
fail() { echo "FAIL: $*"; failed=$((failed + 1)); }

timeout 60 python3 -I "$root/tools/test/perm-soak-test.py" || failed=$((failed + $?))

out=$(timeout 30 python3 -I "$soak" --out "$tmp/o1" 2>&1); status=$?
[[ $status -eq 2 && $out == *"--who is required"* ]] || fail "no --who: status $status: $out"
out=$(timeout 30 python3 -I "$soak" --who Alice --board bench --out "$tmp/o2" 2>&1); status=$?
[[ $status -eq 2 && $out == *"is free"* ]] || fail "free slot: status $status: $out"
[[ ! -e $tmp/o2 ]] || fail "a refused run made its output directory"
"$root/tools/board/lock.sh" take --who "Alice Smith" --expect 5 --note t --board bench >/dev/null
out=$(timeout 30 python3 -I "$soak" --who Alice --board bench --out "$tmp/o3" 2>&1); status=$?
[[ $status -eq 2 && $out == *"held by 'Alice Smith', not 'Alice'"* ]] || fail "another holder: status $status: $out"
# A run that ends before its first round removes its temporary directory too.
mkdir "$tmp/o4" "$tmp/t4"
echo '{"seed": "1", "failed": null}' > "$tmp/o4/state.json"
out=$(TMPDIR=$tmp/t4 timeout 30 python3 -I "$soak" --who "Alice Smith" --board bench --seed 2 --out "$tmp/o4" 2>&1); status=$?
[[ $status -eq 2 && $out == *"was started with seed 1"* ]] || fail "another seed: status $status: $out"
[[ -z $(ls -A "$tmp/t4") ]] || fail "left in the temporary directory: $(ls -A "$tmp/t4")"

if [[ $failed -eq 0 ]]; then
    echo "perm soak: all passed"
fi
exit "$failed"
