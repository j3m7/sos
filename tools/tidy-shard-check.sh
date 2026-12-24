#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# The parts of `tools/tidy.sh --shard I/N` cover the whole of tools/tidy.sh's work, each
# (database, file) pair exactly once (#1068): no pair in two parts, none left out; and each part
# reads a file of the host tests as often as the whole does.
#
#   tools/tidy-shard-check.sh N [file...]     N parts; the files as tools/tidy.sh takes them
#
# CI's first clang-tidy shard runs it, where the compile databases already exist. Exits 1 if
# the parts don't add up, 2 if tools/tidy.sh couldn't list the work.

set -euo pipefail
cd "$(dirname "$0")/.."
unset SOS_TIDY_ALL_READS        # the repeats are what the last check is about
n=${1:?usage: $0 N [file...]}
shift
[[ $n =~ ^[1-9][0-9]*$ ]] || { echo "usage: $0 N [file...] (N >= 1)" >&2; exit 2; }

all=$(tools/tidy.sh --list "$@") || exit 2
parts=''
for ((i = 1; i <= n; i++)); do
    part=$(tools/tidy.sh --list --shard "$i/$n" "$@") || exit 2
    [[ -z $part ]] || parts+="$part"$'\n'
done

total=$(grep -c . <<<"$all" || true)
repeated=$(sort <<<"$parts" | grep . | uniq -d || true)
if [[ -n $repeated ]]; then
    echo "tidy-shard-check: in more than one of $n parts:" >&2
    head -n 20 <<<"$repeated" >&2
    exit 1
fi
if [[ $(sort <<<"$parts" | grep .) != $(sort <<<"$all" | grep .) ]]; then
    echo "tidy-shard-check: the $n parts differ from the whole:" >&2
    diff <(sort <<<"$all" | grep .) <(sort <<<"$parts" | grep .) | head -n 20 >&2
    exit 1
fi

# What is left out as a repeat (tools/tidy-reads.py) doesn't depend on the part: the same number
# of reads for each of the host tests' files, and at least one.
all=$(tools/tidy.sh --list-reads "$@" 2>/dev/null) || exit 2
parts=''
for ((i = 1; i <= n; i++)); do
    part=$(tools/tidy.sh --list-reads --shard "$i/$n" "$@" 2>/dev/null) || exit 2
    [[ -z $part ]] || parts+="$part"$'\n'
done
if [[ $(sort <<<"$parts" | grep .) != $(sort <<<"$all" | grep .) ]]; then
    echo "tidy-shard-check: the parts read the host tests' files another number of times:" >&2
    diff <(sort <<<"$all" | grep .) <(sort <<<"$parts" | grep .) | head -n 20 >&2
    exit 1
fi
if grep -m 5 -E ' (0|all)$' <<<"$all" >&2; then
    echo "tidy-shard-check: the files above are never read (0), or the repeats weren't found (all):" \
        "tools/tidy.sh --list-reads says why" >&2
    exit 1
fi
echo "tidy-shard-check: $n parts, $total pairs, each in exactly one"
