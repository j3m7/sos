#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# clang-tidy on what a change touches: the C sources changed since <base>, and the sources that
# include a changed header (tools/tidy.sh --including: src/, tools/host/, config/ and tests/
# headers). All of them when the change can affect any file in a way the includes don't show:
# a header removed or renamed or outside those folders, .clang-tidy, the tidy scripts, a CMake
# file, lib/ (#1068). In tests/CMakeLists.txt only a line that sets something for the whole file
# (WHOLE below) counts so; one about a suite adds the sources of src/ it names, which the suite
# may compile with other flags. In the top CMakeLists.txt a change to the list of sources alone
# (LISTED) doesn't: it adds the sources it names. CI runs it on pull requests, with the PR's base; pushes to main
# and the nightly run use the full `just tidy` (docs/development.md, "CI").
#
#   tools/tidy-changed.sh <base>      e.g. origin/main, or HEAD^1 in CI's merge commit
#   tools/tidy-changed.sh --shard I/N <base>
#                                     the Ith of N parts (tools/tidy.sh --shard), for CI's
#                                     matrix (#1068). A change of a few sources (up to
#                                     SMALL) isn't split: part 1 checks them all, and the
#                                     other parts end before building anything.
#
# Exits as tools/tidy.sh does (1 on findings), and 0 when nothing it checks has changed.

set -euo pipefail
cd "$(dirname "$0")/.."
SMALL=12        # changed sources one job checks about as fast as the setup of several takes
shard_args=() shard=1
if [[ ${1:-} == --shard ]]; then
    if [[ ${2:-} =~ ^([0-9]+)/([0-9]+)$ ]] && ((BASH_REMATCH[1] >= 1 &&
            BASH_REMATCH[1] <= BASH_REMATCH[2])); then
        shard=${BASH_REMATCH[1]}
        shard_args=(--shard "$2")
        shift 2
    else
        echo "usage: $0 [--shard I/N (1 <= I <= N)] <base commit>" >&2
        exit 2
    fi
fi
base=${1:?usage: $0 [--shard I/N] <base commit>}

# Without renames: a header moved is its old name removed and its new one added.
mapfile -t changed < <(git diff --name-only --no-renames --diff-filter=d "$base" HEAD --)
mapfile -t removed < <(git diff --name-only --no-renames --diff-filter=D "$base" HEAD -- '*.h')
# Commands in tests/CMakeLists.txt that change how every host test compiles.
WHOLE='^[-+][[:space:]]*(add_(compile_(options|definitions)|definitions)|include(_directories)?|set\(CMAKE_[A-Z_]+|option|project|cmake_minimum_required|find_package)\b'
# Lines of the top CMakeLists.txt that only list sources, or say nothing.
LISTED='^[-+][[:space:]]*(src/[A-Za-z0-9_/.-]+\.c[[:space:]]*)*(#.*)?$'
# named <diff>: the sources of src/ its changed lines name, added to those to check.
named() {
    local s
    while IFS= read -r s; do
        # Not a file: one the change removes, or a dependency's (${SDCARD_DIR}/src/crc.c).
        if [[ -f $s ]]; then sources+=("$s"); fi
    done < <(grep -E '^[-+]' <<<"$1" | grep -oE '(src|apps/irc|apps/mail/proto|apps/base/pkg)/[A-Za-z0-9_/.-]+\.c\b' | sort -u)
}
full='' how=changed
[[ ${#removed[@]} -eq 0 ]] || full=${removed[0]} how=removed
sources=() headers=()
for f in "${changed[@]}"; do
    case $f in
        tests/CMakeLists.txt)
            diff=$(git diff -U0 "$base" HEAD -- "$f")
            if grep -qE "$WHOLE" <<<"$diff"; then
                full=$f how="changed for every test"
            else
                named "$diff"
            fi ;;
        CMakeLists.txt)
            diff=$(git diff -U0 "$base" HEAD -- "$f" | sed '1,/^+++ /d' | grep '^[-+]') || true
            if grep -qvE "$LISTED" <<<"$diff"; then
                full=$f how=changed
            else
                named "$diff"
            fi ;;
        .clang-tidy | tools/tidy.sh | tools/tidy-reads.py | tools/tidy-changed.sh | \
        */CMakeLists.txt | CMakePresets.json | cmake/* | lib/*)
            full=$f how=changed ;;
        src/*.h | apps/irc/*.h | apps/mail/proto/*.h | apps/base/pkg/*.h | tools/host/*.h | config/*.h | tests/*.h)
            headers+=("$f") ;;
        *.h)        # anywhere else: what includes it isn't scanned for, so everything
            full=$f how=changed ;;
        config/*)
            full=$f how=changed ;;
        src/*.c | apps/irc/*.c | apps/mail/proto/*.c | apps/base/pkg/*.c | tools/host/*.c)
            sources+=("$f") ;;
    esac
done

# A source both changed and named above, once.
if ((${#sources[@]})); then
    mapfile -t sources < <(printf '%s\n' "${sources[@]}" | sort -u)
fi

if [[ -n $full ]]; then
    echo "tidy-changed: $full $how, which can affect any source: all of them"
    exec tools/tidy.sh "${shard_args[@]}"
fi
if [[ ${#headers[@]} -gt 0 ]]; then
    # Every part scans the includes: which sources those are is known only then.
    echo "tidy-changed: ${#headers[@]} changed header(s): ${headers[*]}; with ${#sources[@]} changed source(s)"
    inc=()
    for h in "${headers[@]}"; do inc+=(--including "$h"); done
    status=0
    out=$(tools/tidy.sh "${shard_args[@]}" "${inc[@]}" "${sources[@]}" 2>&1) || status=$?
    printf '%s\n' "$out"
    exit "$status"
fi
if [[ ${#sources[@]} -eq 0 ]]; then
    echo "tidy-changed: no C source changed since $base: nothing to check"
    exit 0
fi
echo "tidy-changed: ${#sources[@]} changed source(s): ${sources[*]}"
if [[ ${#sources[@]} -le $SMALL && ${#shard_args[@]} -gt 0 ]]; then
    if ((shard != 1)); then
        echo "tidy-changed: up to $SMALL sources: part 1 checks them all"
        exit 0
    fi
    shard_args=()
fi
status=0
out=$(tools/tidy.sh "${shard_args[@]}" "${sources[@]}" 2>&1) || status=$?
printf '%s\n' "$out"
# Only files tidy.sh skips on purpose (the copied pico-sshd, sftp_wolf.c): nothing to check.
if [[ $status -eq 2 && $out == *"none of those files is one of SOS's sources"* ]]; then
    exit 0
fi
exit "$status"
