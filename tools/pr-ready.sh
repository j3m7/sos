#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# The checks before a pull request, in one command (`just pr-ready`): has main moved,
# then the host tests (tools/test-changed.py: the slow ext4 sweeps only when the change reaches
# them), lint, clang-tidy on the changed sources and, when C code changed, the builds whose
# warnings fail CI: Fortify, the fuzz programs and, for firmware, a few feature combinations.
# Prints PASS, FAIL or SKIP for each. docs/testing.md; docs/development.md, "Before a pull
# request".
#
#   tools/pr-ready.sh [--quick] [--no-fetch]
#     --quick     skip the feature, Fortify and fuzz builds
#     --no-fetch  compare with the origin/main already fetched
#
# Once the host tests are built, their run, lint and clang-tidy go side by side (the suite's
# last minutes are a few long tests on a few cores), clang-tidy on half the cores; the other
# builds, which take every core, come after them.
#
# A compiler warning fails a build here, as in CI. An up-to-date object prints none, so the
# changed sources are touched before the host tests' build, and the Fortify and fuzz builds start
# from nothing each time and are deleted after (ccache keeps both quick, warnings included).
#
# Leave the checkout alone while it runs: a merge or an edit then mixes programs built before it with
# sources and test inputs from after it. The run fails if the checkout is another one at its end; a change
# taken back before that isn't noticed.
#
# Exits 0 when nothing failed, 1 otherwise. It changes no file's content in the checkout: merging
# main, committing and flashing stay yours.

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
# no_warnings <command...>: the command, failing too when its output has a compiler or CMake warning.
no_warnings() {
    local out rc=0
    out=$(newlog)
    "$@" >"$out" 2>&1 || rc=$?
    cat "$out"
    if ((rc == 0)) && grep -E 'warning:|CMake Warning' "$out"; then
        echo "$(grep -cE 'warning:|CMake Warning' "$out") warning(s): CI fails on them"
        rc=1
    fi
    rm -f "$out"
    return "$rc"
}
# scratch_build <directory> <targets, or ''> <cmake argument...>: tests/ built there from nothing,
# without running it, and deleted after.
scratch_build() {
    local dir=$1 targets=$2 rc=0
    shift 2
    tools/build-dir.sh "$dir" || return
    mkdir -p "$dir"
    # The path may be a link to a directory elsewhere (tools/build-dir.sh): emptied, not removed.
    # Before too: an interrupted run leaves its objects.
    find "$dir/" -mindepth 1 -delete
    # shellcheck disable=SC2086  # a list of names
    { cmake -G Ninja -S tests -B "$dir" "$@" &&
        cmake --build "$dir" ${targets:+--target $targets}; } || rc=$?
    find "$dir/" -mindepth 1 -delete
    return "$rc"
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
# The commit, what isn't committed, and the new files and local.cmake (ignored, but builds read it).
tree_state() {
    git rev-parse HEAD
    git diff --no-ext-diff --no-textconv --binary --full-index HEAD --
    { git ls-files -z --others --exclude-standard; [[ ! -f local.cmake ]] || printf 'local.cmake\0'; } |
        while IFS= read -r -d '' f; do
            if [[ -L $f ]]; then
                printf '%s -> %s\n' "$f" "$(readlink -- "$f")"
            elif [[ -f $f ]]; then
                printf '%s %s\n' "$(git hash-object -- "$f")" "$f"
            else
                printf '%s\n' "$f"      # a repository of its own: by name only
            fi
        done
}
tools/clean-tmp.sh
started=$(tree_state | git hash-object --stdin)
if ! git diff --quiet || ! git diff --cached --quiet; then
    note WARN "working tree" "uncommitted changes: the checks see them, the PR won't"
fi
if $fetch; then
    git fetch -q origin main || note WARN "fetch" "couldn't fetch origin/main; comparing with the last one fetched"
fi
if ! base=$(git merge-base origin/main HEAD); then
    echo "pr-ready: no common commit with origin/main (a shallow clone, or never fetched?)" >&2
    exit 2
fi
if [[ $base == "$(git rev-parse origin/main)" ]]; then
    note PASS "main merged" "origin/main $(git rev-parse --short=12 origin/main) is in $branch"
else
    # docs/testing.md, "Merging": unrelated commits on main don't hold a branch up. A conflict
    # does, and so does a file of the firmware or its build changed on both sides; for another
    # shared file (tests, tools, documents), whoever merges reads both edits.
    behind=$(git rev-list --count HEAD..origin/main)
    # --no-renames: a file moved on one side is its old name too.
    both='' strict=''
    while IFS= read -r f; do
        both+=" $f"
        case $f in
            tests/* | tools/* | docs/* | *.md | justfile) ;;
            *) strict+=" $f" ;;
        esac
    done < <(comm -12 <(git diff --no-renames --name-only "$base" HEAD | sort) \
                      <(git diff --no-renames --name-only "$base" origin/main | sort))
    if ! git merge-tree --write-tree HEAD origin/main >/dev/null 2>&1; then
        note FAIL "main merged" "$behind commit(s) of origin/main missing, and they conflict: git merge origin/main"
    elif [[ -n $strict ]]; then
        note FAIL "main merged" "$behind commit(s) of origin/main missing, and both changed$strict: git merge origin/main"
    elif [[ -n $both ]]; then
        note WARN "main merged" "$behind commit(s) of origin/main missing, and both changed$both: read both edits, and test them merged (docs/testing.md, \"Merging\")"
    else
        note WARN "main merged" "$behind commit(s) of origin/main missing, in other files: merge them only if related (docs/testing.md)"
    fi
    if ((failed)); then                 # the merge makes another tree: nothing of this one would count
        echo "pr-ready: NOT ready; nothing was checked"
        exit 1
    fi
fi

# What the branch changes, against where it left main.
mapfile -t changed < <(git diff --name-only "$base" HEAD --; git diff --name-only HEAD --)
firmware=false tests=false csrc=false man=false
for f in "${changed[@]}"; do
    case $f in
        src/* | config/* | CMakeLists.txt | cmake/* | lib/* | CMakePresets.json) firmware=true ;;&
        src/* | tests/* | config/* | lib/* | cmake/* | tools/host/*) tests=true ;;&
        src/*.c | src/*.h | tools/host/*.c) csrc=true ;;&
        man/*) man=true ;;
    esac
done
echo "      $branch changes ${#changed[@]} path(s) since $(git rev-parse --short=12 "$base")"

# 2. The checks.
# The build first: clang-tidy reads build-tests/ (its compile database and configured headers),
# and two cmake runs at once in one build directory would race.
for f in "${changed[@]}"; do
    [[ $f == @(src|tests|config)/*.[ch] && -f $f ]] && touch -c "$f"
done
step "host tests build" no_warnings just test-build
if [[ ${results[-1]} == PASS* ]]; then
    tools/test-changed.py --print build-tests "$base" | sed 's/^/      /'
    start "host tests run" tools/test-changed.py build-tests "$base"
fi
start "just lint" just lint
if $csrc; then
    start "clang-tidy (changed sources)" \
        env SOS_TIDY_JOBS=$((($(nproc) + 1) / 2)) tools/tidy-changed.sh "$base"
fi
finish
$csrc || note SKIP "clang-tidy" "no C source changed"
if $tests && ! $quick; then
    step "Fortify build" no_warnings scratch_build build-pr-fortify '' \
        -DSOS_TEST_SANITIZE=OFF -DSOS_TEST_FORTIFY=ON
    fuzz=$(sed -nE 's/^\s*sos_fuzz\(([a-z0-9_]+).*/fuzz_\1/p' tests/CMakeLists.txt | sort -u | tr '\n' ' ')
    step "fuzz programs build (clang)" no_warnings scratch_build build-pr-fuzz "$fuzz" \
        -DCMAKE_C_COMPILER=clang -DSOS_FUZZ=ON
elif $tests; then
    note SKIP "Fortify and fuzz builds" "--quick"
fi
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
ends=false
for f in "${changed[@]}"; do
    [[ $f == src/core/@(core1_box|core1_user|core1_turns|core1_places|fault|mpu|core1_regions)* || $f == src/native/@(load|link_fix|run_core1|run_call|box_check)* || $f == sdk/tools/gcc.sh || $f == sdk/start/* || $f == sdk/tests/hostile/* || $f == src/lua/lua_fp* || $f == tests/qemu/* ]] && ends=true
done
if $ends; then
    if command -v qemu-system-arm > /dev/null; then
        step "a program's ends, on QEMU" tests/qemu/run.sh
    else
        note SKIP "a program's ends, on QEMU" "no qemu-system-arm here; tests/qemu/README.md"
    fi
fi
if $man; then
    step "man pages" tools/man-bundle.sh --check
fi

if [[ $(tree_state | git hash-object --stdin) != "$started" ]]; then
    note FAIL "checkout left alone" "it changed while this ran, so no result above counts: run it again"
fi

# 3. What comes next.
echo
if $firmware; then
    echo "board run: only for what these tests can't reach (timing, drivers, DMA, flash, boot, memory"
    echo "placement, a screen); otherwise say in the PR that it was skipped, and why. docs/testing.md"
fi
echo "PR text: \"Fixes #N\" only to close an issue, otherwise \"Part of #N\"."
if ((failed)); then
    echo "pr-ready: NOT ready"
    exit 1
fi
echo "pr-ready: ready"
