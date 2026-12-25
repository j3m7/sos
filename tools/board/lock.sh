#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Who has a test board, for how long, who is waiting, and who had it: one slot per board, from
# `take` to `release`, across as many commands and sessions as the work needs. Every checkout
# of this clone (each worktree) sees the same slots (docs/development.md, "Boards and board slots").
#
#   tools/board/lock.sh status [--board B]
#   tools/board/lock.sh holder [--board B] [--times]
#   tools/board/lock.sh queue [--board B]
#   tools/board/lock.sh history [--board B] [-n N]
#   tools/board/lock.sh take --who NAME --expect TIME --note TEXT [--pr N] [--board B]
#                           [--wait] [--force] [--refresh]
#   tools/board/lock.sh release --who NAME [--board B] [--force]
#   tools/board/lock.sh extend --who NAME --expect TIME [--note TEXT] [--board B]
#   tools/board/lock.sh run --who NAME --expect TIME --note TEXT [--pr N] [--board B]
#                          [--wait] -- CMD...
#
# TIME: how long you expect to hold the slot: 40 (minutes), 40m, 2h or 1h30m.
# --note: the test or task the slot is for. A slot is held only while that uses the board
# (docs/testing.md, "Holding a board"). Refreshing your own slot keeps its note if none is given.
#
# take: exit 0 with the slot, 3 when it isn't free for you (status printed). A free slot goes
# to the first in the queue: a take without --wait while others wait is refused, unless
# --force (which never takes a slot someone holds). --wait joins the queue and waits for your
# turn, checking every 30 s ($SOS_BOARD_LOCK_POLL); first come, first served, and a waiter
# whose process is gone leaves the queue. A take by the slot's holder is refused (5): a second
# job under the same name must not share the board (#706); `extend` changes the time and note.
# --refresh: only rewrite a slot you hold (its PR, note and expected time; the start is kept),
# 3 when it isn't yours. --wait doesn't queue behind your own slot: the lock can't tell a
# second job from the first one re-taking, and that one would wait for itself.
# release: 4 when someone else holds the slot, unless --force.
# extend: the holder needs TIME more, from now: the slot's expected time becomes what it has held
# so far plus TIME (the queue's estimates follow), and history gets an "extended" line. Refused
# (4) when NAME isn't the holder, 3 when the slot is free.
# run: take, run CMD, release (also on HUP, INT or TERM), and exit with CMD's status. When the
# slot was already yours, run refreshes it, runs CMD and leaves it yours.
# status: the holder (time held, of the time expected; OVERDUE past it), the queue with
# estimated starts, and the last releases; exit 0 when the board is free, 3 when held.
# holder: only the holder's name (tools/board/boards.sh reads it); with --times, then a tab, the
# minutes held, a tab and the minutes expected; exit 3 when free.
# queue: the waiters in order, each with an estimated start. history: the last N (10) slots.
#
# --board: a board's name in this machine's boards.conf (tools/board/boards.sh). Without it, the
# one board that file lists as shared; with none or several, --board is needed. Except for
# status, queue and history when the file lists several boards: without --board they show every
# board, one block each in the file's order, and a board that isn't shared gets one line, "<name>:
# not shared (no slot)"; status then exits 3 when any of them is held. With one board listed,
# nothing changes.
#
# Files, in <git common dir>/board-slots/ or $SOS_BOARD_SLOTS: <board> (the slot),
# <board>.queue, <board>.log (one line per release, trimmed to the last 500). A flock on the
# directory keeps every change atomic. The slot is a record: only tools/flash.sh and
# tools/provision.sh (for a shared board, through tools/board/boards.sh) check it before using
# the board.

set -euo pipefail

usage() {
    sed -n '9,20p' "$0" | sed 's/^# \{0,1\}//' >&2
    exit 2
}

[[ $# -ge 1 ]] || usage
cmd=$1
shift
board='' who='' pr='' note='' expect='' wait=false force=false count=10 note_given=false times=false
refresh=false
held_trap=''        # run's: what a HUP, INT or TERM does once the slot is taken
run_cmd=()
while [[ $# -gt 0 ]]; do
    case $1 in
        --board) board=${2:?}; shift 2 ;;
        --who) who=${2:?}; shift 2 ;;
        --pr) pr=${2:?}; shift 2 ;;
        --note) note=${2:?}; note_given=true; shift 2 ;;
        --expect) expect=${2:?}; shift 2 ;;
        -n) count=${2:?}; shift 2 ;;
        --wait) wait=true; shift ;;
        --force) force=true; shift ;;
        --refresh) refresh=true; shift ;;
        --times) times=true; shift ;;
        --) shift; run_cmd=("$@"); break ;;
        *) usage ;;
    esac
done
# Reading commands with no --board and several boards listed: each board in turn (see above).
if [[ -z $board && $cmd =~ ^(status|queue|history)$ ]]; then
    listed=$("$(dirname "$0")/boards.sh" list) || exit 2
    if (($(grep -c . <<<"$listed") > 1)); then
        rc=0
        while IFS=$'\t' read -r _ name shared _; do
            if [[ $shared != yes ]]; then
                echo "$name: not shared (no slot)"
                continue
            fi
            case $cmd in
            status)
                "$0" status --board "$name" || { r=$?; ((r == 3)) || exit "$r"; rc=3; } ;;
            queue)
                echo "$name:"
                "$0" queue --board "$name" | sed 's/^/  /' ;;
            history)
                echo "$name:"
                "$0" history --board "$name" -n "$count" | sed 's/^/  /' ;;
            esac
        done <<<"$listed"
        exit "$rc"
    fi
fi
if [[ -z $board ]] && ! board=$("$(dirname "$0")/boards.sh" default); then
    echo "lock: name the board: --board <name>. This machine's boards.conf (docs/development.md," >&2
    echo "  \"Boards and board slots\") doesn't list exactly one shared board." >&2
    exit 2
fi
[[ $board =~ ^[A-Za-z0-9._-]+$ ]] || { echo "lock: bad board name: $board" >&2; exit 2; }
[[ $count =~ ^[0-9]+$ ]] || { echo "lock: -n wants a number" >&2; exit 2; }
if [[ $cmd == release ]] && $note_given; then   # the history keeps the note given at take
    echo "lock: release takes no --note: the history keeps the slot's note; change it before" >&2
    echo "  releasing with: lock.sh extend --who NAME --expect TIME --note TEXT" >&2
    exit 2
fi
# The queue and the log keep a record per line, its fields separated by US (0x1f, which read
# splits on without merging empty fields, as it would tabs): none in the fields, no newlines.
US=$'\x1f'
who=${who//[$US$'\n']/ } pr=${pr//[$US$'\n']/ } note=${note//[$US$'\n']/ }

if [[ -n ${SOS_BOARD_SLOTS:-} ]]; then
    dir=$SOS_BOARD_SLOTS
else
    dir=$(git -C "$(dirname "$0")" rev-parse --path-format=absolute --git-common-dir)/board-slots
fi
mkdir -p "$dir"
slot=$dir/$board queue=$dir/$board.queue log=$dir/$board.log
touch "$queue" "$log"

# Holds the directory's flock for the rest of the script (released around waits).
exec 9>"$dir/.lock"
flock 9

now() { echo "${SOS_BOARD_LOCK_NOW:-$(date +%s)}"; }        # the test sets the clock

# minutes <TIME>: TIME in minutes, or nothing when it isn't one.
minutes() {
    local t=$1
    if [[ $t =~ ^([0-9]+)m?$ ]]; then
        echo $((10#${BASH_REMATCH[1]}))
    elif [[ $t =~ ^([0-9]+)h(([0-9]+)m?)?$ ]]; then
        echo $((10#${BASH_REMATCH[1]} * 60 + 10#${BASH_REMATCH[3]:-0}))
    fi
}

# span <minutes>: "40 min", "2 h", "1 h 30 min".
span() {
    local m=$1
    if ((m < 60)); then echo "$m min"
    elif ((m % 60 == 0)); then echo "$((m / 60)) h"
    else echo "$((m / 60)) h $((m % 60)) min"; fi
}

hhmm() { date -u -d "@$1" +%H:%M; }
field() { sed -n "s/^$1=//p" "$slot" 2>/dev/null || true; }
holder() { field who; }

# The slot's start (epoch), from since_s, or since for a slot an older script wrote.
since_s() {
    local s
    s=$(field since_s)
    [[ -n $s ]] || s=$(date -d "$(field since)" +%s 2>/dev/null || now)
    echo "$s"
}

# Waiters whose process is gone leave the queue.
prune() {
    local line pid kept=()
    while IFS= read -r line; do
        [[ -n $line ]] || continue
        pid=${line%%"$US"*}
        if kill -0 "$pid" 2>/dev/null; then kept+=("$line"); fi
    done <"$queue"
    if ((${#kept[@]})); then printf '%s\n' "${kept[@]}" >"$queue.new"; else : >"$queue.new"; fi
    mv "$queue.new" "$queue"
}
queue_head_pid() { head -1 "$queue" | cut -d "$US" -f1; }
queue_len() { grep -c . "$queue" || true; }
dequeue() {     # dequeue <pid>
    grep -v "^$1$US" "$queue" >"$queue.new" || true
    mv "$queue.new" "$queue"
}

# The line about the holder, or "free".
holder_line() {
    if [[ ! -s $slot ]]; then
        echo "$board: free"
        return
    fi
    local start exp held line
    start=$(since_s) exp=$(field expect)
    held=$((($(now) - start) / 60))
    line="$board: held by $(holder)"
    [[ -n $(field pr) ]] && line+=", PR #$(field pr)"
    line+=", since $(hhmm "$start") UTC"
    if [[ -n $exp ]]; then
        line+=" ($(span "$held") of $(span "$exp") expected)"
        ((held > exp)) && line+=" OVERDUE by $(span $((held - exp)))"
    else
        line+=" ($(span "$held"), no expected time)"
    fi
    [[ -n $(field note) ]] && line+=" - $(field note)"
    echo "$line"
}

# The queue, each waiter with an estimated start: when the holder's expected time ends (now,
# if it is past or the slot is free), plus the expected times of those ahead.
show_queue() {
    local t=$1 at line pid queued exp qwho qpr qnote n=0
    at=$(now)
    if [[ -s $slot && -n $(field expect) ]]; then
        local end
        end=$(($(since_s) + $(field expect) * 60))
        ((end > at)) && at=$end
    fi
    while IFS=$US read -r pid queued exp qwho qpr qnote; do
        [[ -n $pid ]] || continue
        n=$((n + 1))
        printf '%s%d. %s%s, %s expected, queued %s UTC, est. start %s UTC%s\n' "$t" "$n" "$qwho" \
            "${qpr:+, PR #$qpr}" "$(span "$exp")" "$(hhmm "$queued")" "$(hhmm "$at")" \
            "${qnote:+ - $qnote}"
        at=$((at + exp * 60))
    done <"$queue"
    ((n)) || echo "${t}queue: empty"
}

history_lines() {      # history_lines <n>
    local start end exp hwho hpr how hnote
    printf '%-20s %-6s %-12s %-10s %-10s %-9s %s\n' who PR start expected held ended note
    tail -n "$1" "$log" | while IFS=$US read -r start end exp hwho hpr how hnote; do
        [[ -n $start ]] || continue
        printf '%-20s %-6s %-12s %-10s %-10s %-9s %s\n' "$hwho" "${hpr:+#$hpr}" \
            "$(date -u -d "@$start" +'%m-%d %H:%M')" \
            "$( [[ -n $exp ]] && span "$exp" || echo -)" "$(span $(((end - start) / 60)))" \
            "$how" "$hnote"
    done
}

status() {
    holder_line
    if [[ -s $queue ]]; then
        echo "waiting:"
        show_queue "  "
    fi
    if [[ -s $log ]]; then
        echo "recent:"
        history_lines 3 | sed 's/^/  /'
    fi
}

# Appends the released slot to the log, then keeps the log to its last 500 lines.
log_release() {     # log_release <how>
    local start
    start=$(since_s)
    printf "%s$US%s$US%s$US%s$US%s$US%s$US%s\n" "$start" "$(now)" "$(field expect)" "$(holder)" \
        "$(field pr)" "$1" "$(field note)" >>"$log"
    if (($(wc -l <"$log") > 600)); then
        tail -n 500 "$log" >"$log.new"
        mv "$log.new" "$log"
    fi
}

need_expect() {
    [[ -n $who ]] || { echo "lock: $cmd needs --who" >&2; exit 2; }
    if [[ -z $expect ]]; then
        echo "lock: $cmd needs --expect TIME: how long you expect to hold the board" >&2
        echo "  (40, 40m, 2h, 1h30m); others in the queue see it as your estimated end" >&2
        exit 2
    fi
    exp_min=$(minutes "$expect")
    if [[ -z $exp_min ]] || ((exp_min < 1 || exp_min > 24 * 60)); then
        echo "lock: --expect $expect: give minutes (40, 40m) or hours (2h, 1h30m), up to 24 h" >&2
        exit 2
    fi
}

# take and run: what the slot is for. A refresh of your own slot keeps the note it has.
need_note() {
    if [[ -z ${note// /} ]] && $refresh && [[ -s $slot && $(holder) == "$who" ]]; then
        note=$(field note)
    fi
    [[ -n ${note// /} ]] && return
    echo "lock: $cmd needs --note TEXT: the test or task you hold $board for; release it when" >&2
    echo "  that is done (docs/testing.md, \"Holding a board\")" >&2
    exit 2
}

write_slot() {
    local since
    since=$(field since_s)
    [[ -n $since && $(holder) == "$who" ]] || since=$(now)
    {
        echo "who=$who"
        echo "pr=$pr"
        echo "note=$note"
        echo "expect=$exp_min"
        echo "since_s=$since"
        echo "since=$(date -u -d "@$since" +%FT%TZ)"
        echo "checkout=$(git -C "$(dirname "$0")" rev-parse --show-toplevel 2>/dev/null || pwd)"
    } >"$slot.new"
    mv "$slot.new" "$slot"
}

take() {
    need_expect
    need_note
    local me=$$ queued=false
    while true; do
        prune
        if [[ -s $slot && $(holder) == "$who" ]]; then
            $refresh && break                           # yours, and meant: refresh it
            if $queued; then
                dequeue "$me"
                trap - HUP INT TERM
            fi
            echo "lock: $board is already yours (held since $(hhmm "$(since_s)") UTC): use" \
                 "\`extend\` to change the time or note, or \`take --refresh\`" >&2
            holder_line >&2
            exit 5
        fi
        if $refresh; then
            status >&2
            echo "lock: --refresh: $board isn't yours (only its holder refreshes a slot)" >&2
            exit 3
        fi
        if [[ ! -s $slot ]]; then
            local head
            head=$(queue_head_pid)
            if [[ -z $head || $head == "$me" ]] || { $force && ! $queued; }; then
                break
            fi
        fi
        if ! $wait; then
            status >&2
            if [[ ! -s $slot ]]; then
                echo "lock: $(queue_len) waiting for $board; take --wait joins the queue," >&2
                echo "  --force goes ahead of it" >&2
            fi
            exit 3
        fi
        if ! $queued; then
            # The trap first: a signal right after the line is written must still remove it.
            # ${!:-}: a signal before the first sleep has no $! yet, and set -u would end the
            # trap there, leaving the line behind.
            trap '[[ -n ${!:-} ]] && kill "$!" 2>/dev/null; flock 9; dequeue '"$me"'; exit 130' \
                HUP INT TERM
            printf "%s$US%s$US%s$US%s$US%s$US%s\n" "$me" "$(now)" "$exp_min" "$who" "$pr" "$note" \
                >>"$queue"
            queued=true
            status >&2
        fi
        flock -u 9
        # In the background, so that a signal's trap runs at once rather than after the sleep.
        sleep "${SOS_BOARD_LOCK_POLL:-30}" 9>&- &
        wait $! || true
        flock 9
    done
    if $queued; then
        dequeue "$me"
        trap - HUP INT TERM
    fi
    # Before the slot is written: a signal between its writing and a trap set after it would end
    # the script with the slot held.
    # shellcheck disable=SC2064     # the variable holds the trap's commands
    [[ -z $held_trap ]] || trap "$held_trap" HUP INT TERM
    write_slot
    holder_line
}

release() {     # release [how]
    [[ -n $who ]] || { echo "lock: release needs --who" >&2; exit 2; }
    if [[ ! -s $slot ]]; then
        echo "$board: already free"
        return
    fi
    local how=${1:-released}
    if [[ $(holder) != "$who" ]]; then
        if ! $force; then
            holder_line >&2
            echo "lock: not yours; --force releases it anyway" >&2
            exit 4
        fi
        how=forced
    fi
    log_release "$how"
    rm -f "$slot"
    echo "$board: released by $who"
}

extend() {
    need_expect
    if [[ ! -s $slot ]]; then
        echo "$board: free: take it (lock.sh take)" >&2
        exit 3
    fi
    if [[ $(holder) != "$who" ]]; then
        holder_line >&2
        echo "lock: not yours: only the holder extends" >&2
        exit 4
    fi
    local held more=$exp_min
    held=$((($(now) - $(since_s)) / 60))
    $note_given || note=$(field note)
    pr=$(field pr)
    log_release "extended"              # the slot so far, in history
    exp_min=$((held + more))
    write_slot
    holder_line
}

case $cmd in
    status)
        prune
        status
        [[ -s $slot ]] && exit 3
        exit 0 ;;
    holder)
        [[ -s $slot ]] || exit 3
        if $times; then
            printf '%s\t%s\t%s\n' "$(holder)" "$((($(now) - $(since_s)) / 60))" "$(field expect)"
        else
            holder
        fi ;;
    queue)
        prune
        show_queue "" ;;
    history)
        history_lines "$count" ;;
    take) take ;;
    release) release ;;
    extend) extend ;;
    run)
        [[ ${#run_cmd[@]} -gt 0 ]] || usage
        need_expect
        mine_before=false
        [[ -s $slot && $(holder) == "$who" ]] && mine_before=true
        $mine_before && refresh=true
        $mine_before || held_trap='flock 9; release signal >&2; exit 130'
        take
        flock -u 9
        rc=0
        "${run_cmd[@]}" || rc=$?
        # The trap stays to the end: a signal before the release below must still release.
        if ! $mine_before; then
            flock 9
            release
        fi
        exit "$rc" ;;
    *) usage ;;
esac
