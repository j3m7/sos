#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# The checks before a pull request, in one command (`just pr-ready`): is current main merged,
# then the host tests, lint, clang-tidy on the changed sources and, when firmware changed, the
# fast feature combinations. Prints PASS, FAIL or SKIP for each and what the change still needs
# (a dev-1 run for firmware or flash tooling). docs/development.md, "Before a pull request".
#
#   tools/pr-ready.sh [--quick] [--no-fetch]
#     --quick     skip the feature builds (the slowest step)
#     --no-fetch  compare with the origin/main already fetched
#
# Once the host tests are built, their run, lint and clang-tidy go side by side (the suite's
# last minutes are a few long tests on a few cores), clang-tidy on half the cores; the feature
# builds, which take every core, come after them.
#
# Exits 0 when nothing failed, 1 otherwise. It changes nothing in the checkout: merging main,
# committing and flashing stay yours.

set -uo pipefail
cd "$(dirname "$0")/.." || exit 2
quick=false fetch=true
for a in "$@"; do
    case $a in
        --quick) quick=true ;;
        --no-fetch) fetch=false ;;
        *) sed -n '/^#   tools\/pr-ready.sh/,/^#     --no-fetch/s/^# \{0,1\}//p' "$0" >&2
           exit 2 ;;
    esac
done

results=()            # "STATUS|step|detail"
failed=0
note() { results+=("$1|$2|${3:-}"); [[ $1 == FAIL ]] && failed=1; printf '%-4s  %s  %s\n' "$1" "$2" "${3:-}"; }
# verdict <name> <status> <log>: PASS or FAIL by the status; the log is kept on a failure.
verdict() {
    if (($2 == 0)); then
        note PASS "$1"
        rm -f "$3"
    else
        note FAIL "$1" "($(tail -n 1 "$3" | cut -c1-80); full output: $3)"
    fi
}
newlog() { mktemp "${TMPDIR:-/tmp}/pr-ready.XXXXXX"; }
# step <name> <command...>: runs it with its output in a log, PASS or FAIL by its status.
step() {
    local name=$1 log rc=0
    shift
    log=$(newlog)
    [[ -t 1 ]] && printf '....  %s\r' "$name"
    "$@" >"$log" 2>&1 || rc=$?
    verdict "$name" "$rc" "$log"
}
# start <name> <command...>: step, in the background; finish reports them all in the order
# started, each as its turn comes.
bg_names=() bg_pids=() bg_logs=()
start() {
    local name=$1 log
    shift
    log=$(newlog)
    # Its own process group (setsid execs in place: a background job of a script isn't a group
    # leader), so a stop reaches ctest's tests and clang-tidy's workers too.
    setsid "$@" >"$log" 2>&1 </dev/null &
    bg_names+=("$name") bg_pids+=($!) bg_logs+=("$log")
}
finish() {
    local i rc
    for i in "${!bg_pids[@]}"; do
        [[ -t 1 ]] && printf '....  %s\r' "${bg_names[i]}"
        rc=0
        wait "${bg_pids[i]}" || rc=$?
        verdict "${bg_names[i]}" "$rc" "${bg_logs[i]}"
    done
    bg_names=() bg_pids=() bg_logs=()
}
# A stop (^C) stops the checks running in the background too: a script's background jobs
# ignore SIGINT, so they are sent SIGTERM, each to its whole group.
stop_bg() {
    local p
    for p in "${bg_pids[@]}"; do kill -TERM -- "-$p" 2>/dev/null; done
    wait
    rm -f "${bg_logs[@]}"
    exit 130
}
trap stop_bg INT TERM

# 1. The branch and main.
branch=$(git rev-parse --abbrev-ref HEAD)
if [[ $branch == main ]]; then
    echo "pr-ready: on main; run it on your branch" >&2
    exit 2
fi
if ! git diff --quiet || ! git diff --cached --quiet; then
    note WARN "working tree" "uncommitted changes: the checks see them, the PR won't"
fi
if $fetch; then
    git fetch -q origin main || note WARN "fetch" "couldn't fetch origin/main; comparing with the last one fetched"
fi
if git merge-base --is-ancestor origin/main HEAD; then
    note PASS "main merged" "origin/main $(git rev-parse --short=12 origin/main) is in $branch"
else
    behind=$(git rev-list --count HEAD..origin/main)
    note FAIL "main merged" "$behind commit(s) of origin/main missing: git merge origin/main"
fi

# What the branch changes, against where it left main.
base=$(git merge-base origin/main HEAD)
mapfile -t changed < <(git diff --name-only "$base" HEAD --; git diff --name-only HEAD --)
firmware=false board=false csrc=false man=false
for f in "${changed[@]}"; do
    case $f in
        src/* | config/* | CMakeLists.txt | cmake/* | lib/* | CMakePresets.json) firmware=true ;;&
        tools/flash.sh | tools/seal-check.sh | tools/provision.sh | tools/board/*) board=true ;;&
        src/*.c | src/*.h | tools/host/*.c) csrc=true ;;&
        man/*) man=true ;;
    esac
done
echo "      $branch changes ${#changed[@]} path(s) since $(git rev-parse --short=12 "$base")"

# 2. The checks.
# The build first: clang-tidy reads build-tests/ (its compile database and configured headers),
# and two cmake runs at once in one build directory would race.
step "host tests build" just test-build
if [[ ${results[-1]} == PASS* ]]; then
    start "host tests run" ctest --test-dir build-tests --output-on-failure -j"$(nproc)"
fi
start "just lint" just lint
if $csrc; then
    start "clang-tidy (changed sources)" \
        env SOS_TIDY_JOBS=$((($(nproc) + 1) / 2)) tools/tidy-changed.sh "$base"
fi
finish
$csrc || note SKIP "clang-tidy" "no C source changed"
if $firmware && ! $quick; then
    # The same set as `just features-fast`; waits for another run's machine lock.
    names=$(sed -n 's/^ *tools\/features.sh \(.*\)$/\1/p' <(sed -n '/^features-fast:/,/^$/p' justfile))
    # shellcheck disable=SC2086  # a list of names
    step "features-fast ($names)" tools/features.sh --wait $names
elif $firmware; then
    note SKIP "features-fast" "--quick"
else
    note SKIP "features-fast" "no firmware change"
fi
if $man; then
    step "man archive" tools/man-bundle.sh --check
fi

# 3. What it still needs.
echo
if $firmware || $board; then
    shared=$(tools/board/boards.sh default 2>/dev/null) || shared="the shared board"
    echo "needs: a run on $shared before merging ($($firmware && echo firmware)$($firmware && $board && echo ", ")$($board && echo "flash or board tooling") changed):"
    echo "  tools/board/lock.sh take --who <name> --expect <time> --pr <n> --wait"
    echo "  SOS_BOARD_WHO=<name> tools/flash.sh build/sos.bin   (SOS_FLASH_SERIAL=<serial> if several boards are attached)"
    echo "  SOS_CONSOLE_PASSWORD=... tools/board/smoke.py --who <name>   (and your feature's checks)"
    echo "  flash current main back, then tools/board/lock.sh release --who <name>"
else
    echo "needs: review only (no firmware or flash tooling changed)"
fi
echo "PR text: \"Fixes #N\" only to close an issue, otherwise \"Part of #N\"; then send it to Reviewer."
if ((failed)); then
    echo "pr-ready: NOT ready"
    exit 1
fi
echo "pr-ready: ready"
