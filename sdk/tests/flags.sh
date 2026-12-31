#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# flags.sh <compiler's directory>: a branch tests what the program says it tests (patches/joined-tests.patch,
# last-operand.patch, label-marks.patch). joined.c and conditions.c, by what the PC's compiler makes of them. Then the
# library and our programs are compiled with TCC_CHECK_FLAGS, with which the compiler follows the processor's flags along
# every path, after each of its passes, and stops at a branch that other flags than its comparison's can reach. $PYTHON
# has the `unicorn` package.
set -euo pipefail
tcc=$(cd "${1:?usage: flags.sh <compiler\'s directory>}" && pwd)
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
cd "$(dirname "${BASH_SOURCE[0]}")/.."
export TCC_CHECK_FLAGS=1
tools/libc.sh "$tcc" > /dev/null
echo "flags: the library and the runtime"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir "$work/root"
failed=
with=("-B$tcc/lib" -ccompat -fvisibility=hidden -mcpu=cortex-m33 -mfloat-abi=softfp -mfpu=fpv5-sp-d16 -nostdinc
      -Ilibc/include -Ilibc/musl/include "-I$tcc/include")
gcc -Wall -Wextra -Werror -O1 tests/joined.c -o "$work/pc"
"$work/pc" > "$work/want"
gcc -w -O1 -fsanitize=undefined -fno-sanitize-recover tests/conditions.c -o "$work/pc"
"$work/pc" > "$work/conditions.want"
for level in -O0 -O1 -O2 -Os; do
    "$tcc/armv8m-tcc" "${with[@]}" $level -DPART=2 -c tests/joined.c -o "$work/part2.o"
    for form in "one file" "two files"; do
        files=(tests/joined.c)
        [ "$form" = "one file" ] || files=(-DPART=1 tests/joined.c "$work/part2.o")
        env -u TCC_CHECK_FLAGS tools/cc.sh "$tcc" --libc $level "${files[@]}" -o "$work/joined"
        "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "$work/joined" > "$work/got" 2>&1 || true
        if diff "$work/want" "$work/got"; then
            echo "joined, $level, $form: $(wc -l < "$work/want") lines agree"
        else
            echo "joined, $level, $form: differs" >&2
            failed=1
        fi
    done
    env -u TCC_CHECK_FLAGS tools/cc.sh "$tcc" --libc $level tests/conditions.c -o "$work/conditions"
    "$tcc/armv8m-tcc" "${with[@]}" $level -c tests/conditions.c -o "$work/checked.o"
    "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "$work/conditions" > "$work/got" 2>&1 || true
    if diff "$work/conditions.want" "$work/got"; then
        echo "conditions, $level: $(wc -l < "$work/got") lines agree"
    else
        echo "conditions, $level: differs" >&2
        failed=1
    fi
    ../apps/mail/build.sh "$tcc" $level "$work/mail"
    ../apps/irc/build.sh "$tcc" $level "$work/irc"
    tools/cc.sh "$tcc" --libc $level -heap-size=16384 ../apps/tetris/rules.c ../apps/tetris/tetris.c -o "$work/tetris"
    echo "flags, $level: mail, irc, Tetris"
done
[ -z "$failed" ]
