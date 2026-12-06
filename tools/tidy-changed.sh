#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# clang-tidy on what a change touches: the C sources changed since <base>, or all of them when
# the change can affect every file (a header, .clang-tidy, tools/tidy.sh, a CMake file). CI runs
# it on pull requests, with the PR's base; pushes to main and the nightly run use the full
# `just tidy` (docs/development.md, "CI").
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

mapfile -t changed < <(git diff --name-only --diff-filter=d "$base" HEAD --)
full=''
sources=()
for f in "${changed[@]}"; do
    case $f in
        *.h | .clang-tidy | tools/tidy.sh | tools/tidy-changed.sh | CMakeLists.txt | \
        */CMakeLists.txt | CMakePresets.json | cmake/* | config/* | lib/*)
            full="$f" ;;
        src/*.c | tools/host/*.c)
            sources+=("$f") ;;
    esac
done

if [[ -n $full ]]; then
    echo "tidy-changed: $full changed, which can affect any source: all of them"
    exec tools/tidy.sh "${shard_args[@]}"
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
