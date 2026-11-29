#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# tools/board/lock.sh, on a slots directory of its own (ctest `board_lock`).

set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
lock=$root/tools/board/lock.sh
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
export SOS_BOARD_SLOTS=$tmp/slots SOS_BOARD_LOCK_POLL=1
failed=0

# expect <status> <text the output must hold> <what> -- <lock.sh args>
expect() {
    local want=$1 text=$2 what=$3 out status
    shift 4
    out=$("$lock" "$@" 2>&1)
    status=$?
    if [[ $status -ne $want || $out != *"$text"* ]]; then
        echo "FAIL: $what: status $status (want $want), output: $out"
        failed=$((failed + 1))
    fi
}

expect 0 "dev-1: free" "a new board is free" -- status
expect 3 "" "holder of a free board" -- holder
expect 2 "take needs --who" "take needs a name" -- take
expect 0 "held by A, PR #12" "A takes it" -- take --who A --pr 12 --note "flash test"
expect 3 "held by A, PR #12" "status says who" -- status
expect 0 "A" "holder prints the name" -- holder
expect 3 "flash test" "B can't take it, and sees A's note" -- take --who B
expect 0 "held by A" "A takes it again (refresh)" -- take --who A --pr 12 --note "second run"
expect 3 "second run" "the note is refreshed" -- status
expect 4 "not yours" "B can't release it" -- release --who B
expect 0 "dev-2: free" "another board is separate" -- status --board dev-2
expect 0 "released by A" "A releases it" -- release --who A
expect 0 "already free" "releasing a free board" -- release --who A
expect 2 "bad board name" "a board name with a slash" -- status --board ../x

# run: the slot only for the command, and the command's status.
expect 7 "released by B" "run returns the command's status and releases" -- \
    run --who B -- sh -c 'exit 7'
expect 0 "dev-1: free" "free after run" -- status
"$lock" take --who A >/dev/null
expect 0 "held by A" "run while A holds it keeps A's slot" -- run --who A -- true
expect 3 "held by A" "still A's after the run" -- status
expect 3 "held by A" "run by B is refused" -- run --who B -- true
expect 0 "released by B" "--force releases it" -- release --who B --force

# A hangup (the session's terminal closing) during run frees the slot run took, once the command
# ends: exit 130.
"$lock" run --who H -- sleep 1 >/dev/null 2>&1 &
pid=$!
for _ in 1 2 3 4 5 6 7 8 9 10; do      # until run has the slot
    if ! "$lock" status >/dev/null; then break; fi
    sleep 0.1
done
kill -HUP "$pid"
wait "$pid"
status=$?
[[ $status -eq 130 ]] || { echo "FAIL: run after HUP: status $status (want 130)"; failed=$((failed + 1)); }
expect 0 "dev-1: free" "HUP during run releases the slot" -- status

# --wait: B gets the slot once A releases it (checked every second here).
"$lock" take --who A >/dev/null
( sleep 1; "$lock" release --who A >/dev/null ) &
start=$(date +%s)
expect 0 "held by B" "--wait takes it after A's release" -- take --who B --wait
wait
(( $(date +%s) - start <= 10 )) || { echo "FAIL: --wait took too long"; failed=$((failed + 1)); }
"$lock" release --who B >/dev/null

# Two takers at once: exactly one gets it.
for who in X Y Z; do
    ( "$lock" take --who "$who" >/dev/null 2>&1; echo $? >"$tmp/$who" ) &
done
wait
won=$(grep -lx 0 "$tmp"/X "$tmp"/Y "$tmp"/Z | wc -l)
[[ $won -eq 1 ]] || { echo "FAIL: $won of 3 simultaneous takers got the slot"; failed=$((failed + 1)); }

if [[ $failed -gt 0 ]]; then
    echo "$failed failed"
    exit 1
fi
echo "board lock: all passed"
