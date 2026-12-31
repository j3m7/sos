#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# registers.sh <compiler's directory>: what the compiler does when it runs out of registers (registers.c, high-half.c), and
# with what it keeps across setjmp() (setjmp.c), by what the PC's compiler makes of the same: at every level, and again with
# TCC_BORROW (patches/borrowed-registers.patch), which makes it borrow every register: 1, saved in the frame while there is
# room; 2, always pushed. Then our programs are looked through for a value that is loaded and lost (lost.py). $PYTHON has
# the `unicorn` package.
set -euo pipefail
tcc=$(cd "${1:?usage: registers.sh <compiler\'s directory>}" && pwd)
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
cd "$(dirname "${BASH_SOURCE[0]}")/.."
tools/libc.sh "$tcc" > /dev/null
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir "$work/root"
failed=
programs=()
for test in registers high-half setjmp; do
    if [ $test = registers ]; then how=(-Wall -Wextra -Werror -fsanitize=undefined -fno-sanitize-recover); else how=(-w); fi
    gcc "${how[@]}" -funsigned-char -O1 tests/$test.c -o "$work/pc"
    "$work/pc" > "$work/want"
    for borrow in 0 1 2; do
        for level in -O0 -O1 -O2 -Os; do
            program=$work/$test$level.$borrow
            TCC_BORROW=$borrow tools/cc.sh "$tcc" --libc $level tests/$test.c -o "$program"
            programs+=("$program")
            "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "$program" > "$work/got" 2>&1 || true
            if diff "$work/want" "$work/got"; then
                echo "$test, $level, borrowing $borrow: $(wc -l < "$work/want") lines agree"
            else
                echo "$test, $level, borrowing $borrow: differs" >&2
                failed=1
            fi
        done
    done
done
tools/cc.sh "$tcc" --libc -O2 -heap-size=16384 ../apps/tetris/rules.c ../apps/tetris/tetris.c -o "$work/tetris"
../apps/mail/build.sh "$tcc" -O2 "$work/mail"
../apps/irc/build.sh "$tcc" -O2 "$work/irc"
python3 -I tests/lost.py "${programs[@]}" "$work"/{tetris,mail,irc} || failed=1
[ -z "$failed" ]
