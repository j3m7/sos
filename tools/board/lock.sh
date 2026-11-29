#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Who has a test board: a slot that lasts from `take` to `release`, across as many commands
# and sessions as the work needs. One slot per board; every checkout of this clone (each
# worktree) sees the same one (docs/development.md, "Board slots").
#
#   tools/board/lock.sh status [--board B]
#   tools/board/lock.sh holder [--board B]
#   tools/board/lock.sh take --who NAME [--pr N] [--note TEXT] [--board B] [--wait]
#   tools/board/lock.sh release --who NAME [--board B] [--force]
#   tools/board/lock.sh run --who NAME [--pr N] [--note TEXT] [--board B] [--wait] -- CMD...
#
# take: exit 0 with the slot, 3 when someone else holds it (printed), unless --wait (checks
# every 30 s, or every $SOS_BOARD_LOCK_POLL s). Taking a slot you already hold refreshes its
# note. release: 4 when someone else holds it, unless --force. run: take, run CMD, release
# (not when the slot was already yours; also on HUP, INT or TERM), and exit with CMD's status.
# status: exit 0 when the board is free, 3 when held. holder: prints only the holder's name
# (tools/flash.sh reads it), exit 3 when the board is free.
#
# The board defaults to dev-1. The slot is a record (who, PR, note, since) in
# <git common dir>/board-slots/<board>, or in $SOS_BOARD_SLOTS when that is set; a flock on
# the directory makes take and release atomic. The record says nothing about the board itself:
# flashing and testing are still up to the holder.

set -euo pipefail

usage() {
    sed -n '9,13p' "$0" | sed 's/^# \{0,1\}//' >&2
    exit 2
}

[[ $# -ge 1 ]] || usage
cmd=$1
shift
board=dev-1 who='' pr='' note='' wait=false force=false
run_cmd=()
while [[ $# -gt 0 ]]; do
    case $1 in
        --board) board=${2:?}; shift 2 ;;
        --who) who=${2:?}; shift 2 ;;
        --pr) pr=${2:?}; shift 2 ;;
        --note) note=${2:?}; shift 2 ;;
        --wait) wait=true; shift ;;
        --force) force=true; shift ;;
        --) shift; run_cmd=("$@"); break ;;
        *) usage ;;
    esac
done
[[ $board =~ ^[A-Za-z0-9._-]+$ ]] || { echo "lock: bad board name: $board" >&2; exit 2; }

if [[ -n ${SOS_BOARD_SLOTS:-} ]]; then
    dir=$SOS_BOARD_SLOTS
else
    dir=$(git -C "$(dirname "$0")" rev-parse --path-format=absolute --git-common-dir)/board-slots
fi
mkdir -p "$dir"
slot=$dir/$board

# Holds the directory's flock for the rest of the script.
exec 9>"$dir/.lock"
flock 9

holder() { sed -n 's/^who=//p' "$slot" 2>/dev/null; }

show() {
    if [[ -s $slot ]]; then
        local since
        since=$(sed -n 's/^since=//p' "$slot")
        echo "$board: held by $(holder)$(sed -n 's/^pr=\(..*\)/, PR #\1/p' "$slot")" \
            "since $since ($(( ($(date +%s) - $(date -d "$since" +%s)) / 60 )) min)" \
            "$(sed -n 's/^note=\(..*\)/- \1/p' "$slot")"
    else
        echo "$board: free"
    fi
}

take() {
    [[ -n $who ]] || { echo "lock: take needs --who" >&2; exit 2; }
    while [[ -s $slot && $(holder) != "$who" ]]; do
        if ! $wait; then
            show >&2
            exit 3
        fi
        show >&2
        flock -u 9
        sleep "${SOS_BOARD_LOCK_POLL:-30}"
        flock 9
    done
    local since
    since=$(sed -n 's/^since=//p' "$slot" 2>/dev/null || true)
    {
        echo "who=$who"
        echo "pr=$pr"
        echo "note=$note"
        echo "since=${since:-$(date -u +%FT%TZ)}"
        echo "checkout=$(git -C "$(dirname "$0")" rev-parse --show-toplevel 2>/dev/null || pwd)"
    } >"$slot.new"
    mv "$slot.new" "$slot"
    show
}

release() {
    [[ -n $who ]] || { echo "lock: release needs --who" >&2; exit 2; }
    if [[ ! -s $slot ]]; then
        echo "$board: already free"
        return
    fi
    if [[ $(holder) != "$who" ]] && ! $force; then
        show >&2
        echo "lock: not yours; --force releases it anyway" >&2
        exit 4
    fi
    rm -f "$slot"
    echo "$board: released by $who"
}

case $cmd in
    status)
        show
        [[ -s $slot ]] && exit 3
        exit 0 ;;
    holder)
        [[ -s $slot ]] || exit 3
        holder ;;
    take) take ;;
    release) release ;;
    run)
        [[ ${#run_cmd[@]} -gt 0 ]] || usage
        mine_before=false
        [[ -s $slot && $(holder) == "$who" ]] && mine_before=true
        take
        flock -u 9
        if ! $mine_before; then
            trap 'flock 9; release >&2; exit 130' HUP INT TERM
        fi
        status=0
        "${run_cmd[@]}" || status=$?
        trap - HUP INT TERM
        if ! $mine_before; then
            flock 9
            release
        fi
        exit "$status" ;;
    *) usage ;;
esac
