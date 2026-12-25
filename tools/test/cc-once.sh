#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# The compiler for a script test that runs tools/flash.sh or tools/provision.sh many times, as
# their HOSTCC. Each of those runs builds the same small tool from the same sources, which is most
# of a run's time. Here a command line runs the first time it is seen, and its output file is
# kept; the same command line again gets a copy of that file. Any other command line is compiled:
# a run is never given a tool the compiler wouldn't have made for it, as long as no source changes
# while the test runs.
#
# SOS_TEST_CC: the compiler (words, as HOSTCC). SOS_TEST_CC_KEPT: a directory for the kept files;
# its file `built` gets a line for each command that was compiled.
set -u
out=''
for ((i = 1; i < $#; i++)); do
    if [[ ${!i} == -o ]]; then
        j=$((i + 1))
        out=${!j}
    fi
done
# shellcheck disable=SC2086     # words: "ccache cc" is a compiler too
[[ -n $out ]] || exec $SOS_TEST_CC "$@"
key=$(printf '%s\0' "$@" | sha256sum | cut -c1-32)
kept=$SOS_TEST_CC_KEPT/$key
if [[ -e $kept ]]; then
    cp "$kept" "$out"
    exit
fi
# shellcheck disable=SC2086
$SOS_TEST_CC "$@" || exit
echo "$key" >> "$SOS_TEST_CC_KEPT/built"
cp "$out" "$kept.new" && mv "$kept.new" "$kept"
