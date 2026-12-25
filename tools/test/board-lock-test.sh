#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# tools/board/lock.sh, on a slots directory of its own (ctest `board_lock`), with a boards.conf
# of its own whose one shared board, "dev-1", is lock.sh's default without --board.

set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
lock=$root/tools/board/lock.sh
tmp=$(mktemp -d)
trap 'kill $(jobs -p) 2>/dev/null; rm -rf "$tmp"' EXIT
export SOS_BOARD_SLOTS=$tmp/slots SOS_BOARD_LOCK_POLL=1 SOS_BOARDS_CONF=$tmp/boards.conf
printf '[0123456789ABCDEF]\nname = dev-1\nshared = yes\nopen = yes\n' > "$SOS_BOARDS_CONF"
unset SOS_BOARD_LOCK_NOW
failed=0

fail() { echo "FAIL: $*"; failed=$((failed + 1)); }

# expect <status> <text the output must hold> <what> -- <lock.sh args>
expect() {
    local want=$1 text=$2 what=$3 out status
    shift 4
    out=$("$lock" "$@" 2>&1)
    status=$?
    if [[ $status -ne $want || $out != *"$text"* ]]; then
        fail "$what: status $status (want $want), output: $out"
    fi
}

# ended <pid>...: waits up to 30 s for each process to end, so that the `wait` after it can't
# hang on one that never will (a waiter for a slot that an earlier failure left held). One still
# there is a failure, and is stopped.
ended() {
    local p _
    for p; do
        for _ in $(seq 1 600); do
            kill -0 "$p" 2>/dev/null || break
            sleep 0.05
        done
        if kill -0 "$p" 2>/dev/null; then
            fail "process $p never ended: $(ps -o args= -p "$p" | cut -c1-120)"
            kill -9 "$p" 2>/dev/null
        fi
    done
}

# until_holder <name>: waits up to 30 s for <name> to hold the slot (generous: ctest -j loads
# the machine).
until_holder() {
    local _
    for _ in $(seq 1 150); do
        [[ $("$lock" holder 2>/dev/null) == "$1" ]] && return 0
        sleep 0.2
    done
    fail "$1 never got the slot (holder: $("$lock" holder 2>/dev/null))"
}

# until_queued <n>: waits up to 30 s for the queue to hold <n> waiters.
until_queued() {
    local _
    for _ in $(seq 1 150); do
        [[ $(grep -c . "$SOS_BOARD_SLOTS/dev-1.queue" 2>/dev/null) == "$1" ]] && return 0
        sleep 0.2
    done
    fail "the queue never reached $1"
}

# The basics.
expect 0 "dev-1: free" "a new board is free" -- status
expect 3 "" "holder of a free board" -- holder
expect 2 "take needs --who" "take needs a name" -- take --expect 10 --note t
expect 2 "needs --expect TIME" "take needs an expected time" -- take --who A
expect 2 "needs --note TEXT" "take needs a note" -- take --who A --expect 10
expect 2 "needs --note TEXT" "a blank note isn't one" -- take --who A --expect 10 --note " "
expect 2 "needs --note TEXT" "run needs a note" -- run --who A --expect 10 -- true
[[ ! -s $SOS_BOARD_SLOTS/dev-1 ]] || fail "a take without a note took the slot"
expect 2 "give minutes" "a bad expected time" -- take --who A --expect soon --note t
expect 2 "up to 24 h" "too long" -- take --who A --expect 25h --note t
expect 0 "held by A, PR #12" "A takes it" -- take --who A --expect 40 --pr 12 --note "flash test"
expect 3 "(0 min of 40 min expected) - flash test" "status: held of expected" -- status
expect 0 "A" "holder prints the name" -- holder
expect 3 "flash test" "B can't take it, and sees A's note" -- take --who B --expect 5 --note t
# A second take by the holder is refused (#706: a second job under the same name), with or
# without --wait, and changes nothing; --refresh means it.
since_a=$(sed -n 's/^since_s=//p' "$SOS_BOARD_SLOTS/dev-1")
expect 5 "dev-1 is already yours (held since" "A takes it again: refused" -- \
    take --who A --pr 99 --expect 5 --note "second job"
expect 5 "use \`extend\` to change the time or note, or \`take --refresh\`" "the refusal says what to do" -- \
    take --who A --expect 5 --note t
expect 5 "already yours" "--wait doesn't queue behind your own slot" -- take --who A --expect 5 --note t --wait
[[ ! -s $SOS_BOARD_SLOTS/dev-1.queue ]] || fail "a refused take by the holder left a queue line"
expect 3 "of 40 min expected) - flash test" "a refused take changes nothing" -- status
expect 0 "of 40 min expected) - flash test" "a refresh without a note keeps it" -- \
    take --who A --expect 40 --refresh
expect 0 "of 40 min expected) - flash test" "so does a run in the slot" -- run --who A --expect 40 -- true
expect 2 "needs --note TEXT" "someone else's --refresh has no note to keep" -- take --who B --expect 5 --refresh
expect 3 "isn't yours" "--refresh by someone else is refused" -- take --who B --expect 5 --note t --refresh
expect 0 "held by A" "A takes it again with --refresh" -- \
    take --who A --pr 12 --expect 1h30m --note "second" --refresh
[[ $(sed -n 's/^since_s=//p' "$SOS_BOARD_SLOTS/dev-1") == "$since_a" ]] || fail "--refresh moved the start"
expect 3 "of 1 h 30 min expected) - second" "the note and expected time are refreshed" -- status
start=$(sed -n 's/^since_s=//p' "$SOS_BOARD_SLOTS/dev-1")
SOS_BOARD_LOCK_NOW=$((start + 100 * 60)) expect 3 "(1 h 40 min of 1 h 30 min expected) OVERDUE by 10 min" \
    "overdue" -- status
grep -q OVERDUE < <(SOS_BOARD_LOCK_NOW=$((start + 30 * 60)) "$lock" status) && fail "not overdue at 30 min"
expect 4 "not yours" "B can't release it" -- release --who B
expect 0 "dev-2: free" "another board is separate" -- status --board dev-2
expect 2 "release takes no --note" "release refuses --note" -- release --who A --note x
expect 0 "released by A" "A releases it" -- release --who A
expect 0 "already free" "releasing a free board" -- release --who A
expect 2 "bad board name" "a board name with a slash" -- status --board ../x

# History: one line per release, every way a slot ends.
expect 0 "released" "history after a release" -- history
grep -qE '^A +#12 .* 1 h 30 min +0 min +released +second$' < <("$lock" history) ||
    fail "history line for A: $("$lock" history)"
"$lock" take --who C --expect 5 --note t >/dev/null
expect 0 "released by D" "--force releases another's slot" -- release --who D --force
grep -qE '^C .* forced ' < <("$lock" history) || fail "a forced release is logged as forced"
expect 7 "released by B" "run returns the command's status and releases" -- \
    run --who B --expect 5 --note t -- sh -c 'exit 7'
grep -qE '^B .* released ' < <("$lock" history | tail -1) || fail "run's release is logged"
"$lock" run --who H --expect 5 --note t -- sleep 1 >/dev/null 2>&1 &
pid=$!
until_holder H
kill -HUP "$pid"
ended "$pid"
wait "$pid"
status=$?
[[ $status -eq 130 ]] || fail "run after HUP: status $status (want 130)"
expect 0 "dev-1: free" "HUP during run releases the slot" -- status
grep -qE '^H .* signal ' < <("$lock" history | tail -1) || fail "a signal's release is logged as signal"
# ... and so does one that comes between the slot's writing and the command's start. lock.sh
# lets go of its file lock there (flock -u): this stand-in flock sends the HUP then.
mkdir "$tmp/hup"
# shellcheck disable=SC2016     # the stand-in's own $1, $PPID and $@
printf '#!/usr/bin/env bash\n[[ $1 == -u ]] && kill -HUP "$PPID"\nexec "%s" "$@"\n' "$(type -P flock)" \
    > "$tmp/hup/flock"
chmod +x "$tmp/hup/flock"
PATH="$tmp/hup:$PATH" "$lock" run --who H2 --expect 5 --note t -- touch "$tmp/h2-ran" >/dev/null 2>&1
status=$?
[[ $status -eq 130 ]] || fail "run after a HUP before its command: status $status (want 130)"
[[ ! -e $tmp/h2-ran ]] || fail "run after a HUP before its command: the command ran"
expect 0 "dev-1: free" "a HUP before run's command releases the slot" -- status
grep -qE '^H2 .* signal ' < <("$lock" history | tail -1) || fail "that release is logged as signal"
"$lock" release --who H2 --force >/dev/null 2>&1         # for the tests below, had it failed
# ... and one that comes after the command, before run's own release: the stand-in sends it at
# the second taking of the file lock (the first is the script's start), once.
mkdir "$tmp/hup2"
# shellcheck disable=SC2016     # the stand-in's own $1, $PPID and $@
printf '#!/usr/bin/env bash\nif [[ $1 != -u ]]; then\n    echo >> "%s"\n    [[ $(wc -l < "%s") -eq 2 ]] && kill -HUP "$PPID"\nfi\nexec "%s" "$@"\n' \
    "$tmp/hup2/calls" "$tmp/hup2/calls" "$(type -P flock)" > "$tmp/hup2/flock"
chmod +x "$tmp/hup2/flock"
PATH="$tmp/hup2:$PATH" "$lock" run --who H3 --expect 5 --note t -- touch "$tmp/h3-ran" >/dev/null 2>&1
status=$?
[[ $status -eq 130 ]] || fail "run after a HUP after its command: status $status (want 130)"
[[ -e $tmp/h3-ran ]] || fail "run after a HUP after its command: the command didn't run"
expect 0 "dev-1: free" "a HUP after run's command releases the slot" -- status
grep -qE '^H3 .* signal ' < <("$lock" history | tail -1) || fail "that release is logged as signal too"
"$lock" release --who H3 --force >/dev/null 2>&1
expect 0 "recent:" "status lists recent releases" -- status
[[ $("$lock" history -n 2 | wc -l) -eq 3 ]] || fail "history -n 2: a header and two lines"

# run while you hold the slot keeps it; run by someone else is refused.
"$lock" take --who A --expect 10 --note t >/dev/null
expect 0 "held by A" "run while A holds it keeps A's slot" -- run --who A --expect 10 --note t -- true
expect 3 "held by A" "still A's after the run" -- status
expect 3 "held by A" "run by B is refused" -- run --who B --expect 5 --note t -- true
expect 5 "already yours" "a take inside A's run is refused" -- \
    run --who A --expect 10 --note t -- "$lock" take --who A --expect 5 --note t
expect 3 "held by A" "and the slot is still A's" -- status

# The queue: first come, first served, with estimated starts.
SOS_BOARD_LOCK_POLL=1 "$lock" take --who W1 --expect 20 --note t --pr 7 --wait >/dev/null 2>&1 &
w1=$!
until_queued 1
SOS_BOARD_LOCK_POLL=1 "$lock" take --who W2 --expect 15 --note t --wait >/dev/null 2>&1 &
w2=$!
until_queued 2
start=$(sed -n 's/^since_s=//p' "$SOS_BOARD_SLOTS/dev-1")
t1=$(date -u -d "@$((start + 10 * 60))" +%H:%M) t2=$(date -u -d "@$((start + 30 * 60))" +%H:%M)
out=$(SOS_BOARD_LOCK_NOW=$start "$lock" queue)
[[ $out == *"1. W1, PR #7, 20 min expected"*"est. start $t1 UTC"*"2. W2, 15 min expected"*"est. start $t2 UTC"* ]] ||
    fail "queue order and estimated starts: $out"
expect 3 "waiting:" "status lists the queue" -- status
expect 0 "released by A" "A releases" -- release --who A
expect 3 "" "a take without --wait while others wait is refused" -- take --who C --expect 5 --note t
until_holder W1
expect 3 "1. W2" "W2 is still waiting" -- status
"$lock" release --who W1 >/dev/null
until_holder W2
ended "$w1" "$w2"
wait "$w1" "$w2"
"$lock" release --who W2 >/dev/null

# --force goes ahead of the queue for a free slot (never for a held one).
"$lock" take --who A --expect 10 --note t >/dev/null
# W3 polls slowly: C's --force must find the slot free before W3's next look (with a 1 s poll,
# a loaded machine let W3 take it first; #399's two unexplained failures).
SOS_BOARD_LOCK_POLL=10 "$lock" take --who W3 --expect 10 --note t --wait >/dev/null 2>&1 &
w3=$!
until_queued 1
expect 3 "held by A" "--force doesn't take a held slot" -- take --who C --expect 5 --note t --force
"$lock" release --who A >/dev/null
expect 0 "held by C" "--force takes a free slot ahead of the queue" -- take --who C --expect 5 --note t --force
"$lock" release --who C >/dev/null
until_holder W3
ended "$w3"
wait "$w3"
"$lock" release --who W3 >/dev/null

# A waiter whose process is gone leaves the queue.
"$lock" take --who A --expect 10 --note t >/dev/null
SOS_BOARD_LOCK_POLL=1 "$lock" take --who GONE --expect 10 --note t --wait >/dev/null 2>&1 &
gone=$!
until_queued 1
kill -9 "$gone"
wait "$gone" 2>/dev/null
expect 0 "queue: empty" "a dead waiter is removed" -- queue
# A waiter stopped (TERM here: a background job ignores INT; Ctrl-C at a terminal takes the
# same path) takes itself out.
SOS_BOARD_LOCK_POLL=30 "$lock" take --who INT --expect 10 --note t --wait >/dev/null 2>"$tmp/int.err" &
intw=$!
until_queued 1
t0=$(date +%s)
kill -TERM "$intw"
ended "$intw"
wait "$intw" 2>/dev/null
intrc=$?
# Well under its 30 s poll, with room for a loaded machine.
(( $(date +%s) - t0 <= 15 )) || fail "a stopped waiter took more than 15 s to leave (it waited out its poll)"
[[ $(grep -c . "$SOS_BOARD_SLOTS/dev-1.queue") == 0 ]] ||
    fail "an interrupted waiter leaves the queue (exit $intrc; queue: $(tr '\037' '|' <"$SOS_BOARD_SLOTS/dev-1.queue"); pid $intw; stderr: $(tr '\n' ' ' <"$tmp/int.err"))"
"$lock" release --who A >/dev/null

# A waiter whose own name gets the slot meanwhile (another job under that name went ahead
# with --force) is refused too, and leaves the queue.
"$lock" take --who B --expect 10 --note t >/dev/null
SOS_BOARD_LOCK_POLL=1 "$lock" take --who Q --expect 10 --note t --wait >/dev/null 2>"$tmp/q.err" &
qpid=$!
until_queued 1
"$lock" release --who B >/dev/null
"$lock" take --who Q --expect 10 --note t --force >/dev/null || fail "Q --force on the free slot"
ended "$qpid"
wait "$qpid"
qstatus=$?
[[ $qstatus -eq 5 ]] || fail "the queued Q: status $qstatus (want 5)"
grep -q "already yours" "$tmp/q.err" || fail "the queued Q wasn't told why: $(cat "$tmp/q.err")"
[[ ! -s $SOS_BOARD_SLOTS/dev-1.queue ]] || fail "the refused waiter stayed in the queue"
"$lock" release --who Q >/dev/null

# The log stays bounded.
for _ in $(seq 1 650); do printf '1\0372\0375\037X\037\037released\037\n'; done \
    >>"$SOS_BOARD_SLOTS/dev-1.log"
"$lock" take --who A --expect 1 --note t >/dev/null
"$lock" release --who A >/dev/null
n=$(wc -l <"$SOS_BOARD_SLOTS/dev-1.log")
((n <= 600)) || fail "the log has $n lines after trimming"

# extend: the holder needs more time, from now; others can't; history says so.
"$lock" release --who X --force >/dev/null 2>&1
"$lock" release --who Y --force >/dev/null 2>&1
"$lock" release --who Z --force >/dev/null 2>&1
start=$(date +%s)
SOS_BOARD_LOCK_NOW=$start expect 0 "held by E" "E takes it" -- take --who E --expect 20 --note "batch"
SOS_BOARD_LOCK_NOW=$((start + 30 * 60)) expect 3 "OVERDUE by 10 min" "E is overdue" -- status
expect 4 "only the holder extends" "F can't extend E's slot" -- extend --who F --expect 15
expect 2 "needs --expect TIME" "extend needs a time" -- extend --who E
SOS_BOARD_LOCK_NOW=$((start + 30 * 60)) expect 0 "(30 min of 45 min expected) - batch" \
    "E extends by 15 min from now: 45 in all, note kept" -- extend --who E --expect 15
grep -q OVERDUE < <(SOS_BOARD_LOCK_NOW=$((start + 30 * 60)) "$lock" status) && fail "still overdue after extend"
SOS_BOARD_LOCK_NOW=$((start + 31 * 60)) expect 0 "two more PRs" "a new note" \
    -- extend --who E --expect 30 --note "two more PRs"
expect 0 "extended" "history records the extension" -- history -n 3
SOS_BOARD_LOCK_NOW=$((start + 40 * 60)) expect 0 "released by E" "E releases" -- release --who E
expect 3 "free: take it" "extend on a free slot" -- extend --who E --expect 5

# Two takers at once: exactly one gets it.
for who in X Y Z; do
    ( "$lock" take --who "$who" --expect 5 --note t >/dev/null 2>&1; echo $? >"$tmp/$who" ) &
done
# shellcheck disable=SC2046     # the takers' process ids, one word each
ended $(jobs -p)
wait
won=$(grep -lx 0 "$tmp"/X "$tmp"/Y "$tmp"/Z | wc -l)
[[ $won -eq 1 ]] || fail "$won of 3 simultaneous takers got the slot"

# Several boards listed: status, queue and history without --board show each board, in the
# file's order, and one that isn't shared gets one line; the commands that change a slot still
# need --board when several are shared. With one board listed (everything above), as before.
"$lock" release --who nobody --force >/dev/null 2>&1
single=$SOS_BOARDS_CONF
export SOS_BOARDS_CONF=$tmp/boards2.conf
printf '[0123456789ABCDEF]\nname = dev-1\nshared = yes\nopen = yes\n[FEDCBA9876543210]\nname = dev-2\nopen = yes\n' \
    > "$SOS_BOARDS_CONF"
out=$("$lock" status 2>&1) st=$?
[[ $st -eq 0 && $out == "dev-1: free"*$'\n'"dev-2: not shared (no slot)" ]] ||
    fail "two boards, one shared, both free: status $st, output: $out"
"$lock" take --who A --expect 5 --note t >/dev/null            # dev-1 is still the default to take
out=$("$lock" status 2>&1) st=$?
[[ $st -eq 3 && $out == "dev-1: held by A"*"dev-2: not shared (no slot)" ]] ||
    fail "dev-1 held: status $st, output: $out"
expect 0 $'dev-1:\n  queue: empty\ndev-2: not shared (no slot)' "queue of two boards" -- queue
out=$("$lock" history 2>&1)
[[ $out == "dev-1:"$'\n'"  who "*"dev-2: not shared (no slot)" ]] || fail "history of two boards: $out"
expect 3 "dev-1: held by A" "status --board on two boards" -- status --board dev-1
printf '[0123456789ABCDEF]\nname = dev-1\nshared = yes\nopen = yes\n[FEDCBA9876543210]\nname = dev-2\nshared = yes\nopen = yes\n' \
    > "$SOS_BOARDS_CONF"
out=$("$lock" status 2>&1) st=$?
[[ $st -eq 3 && $out == "dev-1: held by A"*"dev-2: free"* ]] || fail "two shared, one held: status $st, output: $out"
expect 2 "name the board" "take with two shared boards and no --board" -- take --who B --expect 5 --note t
expect 2 "name the board" "holder with two shared boards and no --board" -- holder
expect 2 "name the board" "release with two shared boards and no --board" -- release --who A
expect 0 "" "take dev-2 by name" -- take --who B --expect 5 --note t --board dev-2
expect 0 "" "release dev-1 by name" -- release --who A --board dev-1
out=$("$lock" status 2>&1) st=$?
[[ $st -eq 3 && $out == "dev-1: free"*"dev-2: held by B"* ]] || fail "dev-2 held: status $st, output: $out"
expect 0 "" "release dev-2 by name" -- release --who B --board dev-2
expect 0 "dev-2: free" "both free" -- status
export SOS_BOARDS_CONF=$single

if [[ $failed -gt 0 ]]; then
    echo "$failed failed"
    exit 1
fi
echo "board lock: all passed"
