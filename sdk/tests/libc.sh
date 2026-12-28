#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# libc.sh <compiler's directory>: tests/libc/check.c, more.c and maths.c with the PC's library and, in the
# emulator (tools/run.py; $PYTHON has the `unicorn` package), with ours at -O0 and -O2. The outputs must agree.
set -euo pipefail
tcc=$(cd "${1:?usage: libc.sh <compiler\'s directory>}" && pwd)
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
cd "$(dirname "${BASH_SOURCE[0]}")/.."
tools/libc.sh "$tcc" > /dev/null
work=$(mktemp -d)
gcc -w -funsigned-char -D_GNU_SOURCE tests/libc/check.c -o "$work/check"
mkdir "$work/root"
status=0
(cd "$work/root" && USER=ann "$work/check" arg) > "$work/pc" || status=$?
[ "$status" = 3 ]
for level in -O0 -O2; do
    tools/cc.sh "$tcc" --libc "$level" tests/libc/check.c -o "out/check$level"
    status=0
    "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "out/check$level" arg > "$work/sos$level" || status=$?
    if diff "$work/pc" "$work/sos$level" && [ "$status" = 3 ]; then
        echo "$level: $(wc -l < "$work/pc") lines agree"
    else
        echo "$level: they differ, or it ended with $status instead of 3"; failed=1
    fi
done
gcc -w -std=gnu11 -O1 tests/libc/more.c -o "$work/more" -lm
for level in -O0 -O2; do
    tools/cc.sh "$tcc" --libc "$level" tests/libc/more.c -o "out/more$level"
    for zone in UTC0 PST8PDT,M3.2.0,M11.1.0 "<+1030>-10:30<+11>-11,M10.1.0,M4.1.0"; do
        (cd "$work/root" && TZ=$zone "$work/more") > "$work/pc"
        ZONE=$zone "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "out/more$level" > "$work/sos$level" || true
        diff "$work/pc" "$work/sos$level" && echo "more, $level, $zone: $(wc -l < "$work/pc") lines agree" || failed=1
    done
    # No zone, one that isn't a rule, one that is too long: UTC.
    (cd "$work/root" && TZ=UTC0 "$work/more") > "$work/pc"
    for zone in "" America/Los_Angeles "$(printf 'A%.0s' $(seq 100))"; do
        env ${zone:+"ZONE=$zone"} "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "out/more$level" > "$work/sos$level" || true
        diff "$work/pc" "$work/sos$level" || { echo "more, $level: '$zone' isn't UTC"; failed=1; }
    done
done
# The math functions: the same sources with the PC's compiler, bit for bit.
mkdir "$work/inc" "$work/m"
cp libc/musl/private/fenv.h "$work/inc/"
grep '^#define [hw]' libc/musl/private/features.h > "$work/inc/pc.h"
: > "$work/inc/fp_arch.h"
pc=(gcc -w -O1 -fno-builtin -ffp-contract=off "-I$work/inc" -Ilibc/include -include "$work/inc/pc.h")
for c in libc/musl/*.c libc/math_small.c; do echo "$c"; done |
    xargs -P "${JOBS:-6}" -I{} sh -c 'o=$1/$(basename "$2" .c).o; shift 2; "$@" -o "$o"' - "$work/m" {} "${pc[@]}" -c {}
"${pc[@]}" -o "$work/maths" tests/libc/maths.c "$work"/m/*.o -lm
"$work/maths" > "$work/pc"
for level in -O0 -O2; do
    tools/cc.sh "$tcc" --libc "$level" tests/libc/maths.c -o "out/maths$level"
    "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "out/maths$level" > "$work/sos$level" || true
    diff "$work/pc" "$work/sos$level" && echo "maths, $level: $(wc -l < "$work/pc") lines agree" || failed=1
done
[ -z "${failed:-}" ]
