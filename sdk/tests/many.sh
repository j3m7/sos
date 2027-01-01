#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# many.sh <compiler's directory>: programs with more names than a load reaches in the address table, 512
# (patches/many-names.patch). First ones that add up 600 to 9,000 variables of another file, which comes before or
# after. Then registers.c, joined.c and setjmp.c with 600 such variables before them, so that the addresses that they
# and the library load are far ones, but for those of the program's start (start.o): they print what they print without,
# and end in the same way. $PYTHON has the `unicorn` package.
set -euo pipefail
tcc=$(cd "${1:?usage: many.sh <compiler\'s directory>}" && pwd)
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
cd "$(dirname "${BASH_SOURCE[0]}")/.."
tools/libc.sh "$tcc" > /dev/null
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir "$work/root"
failed=
with=("-B$tcc/lib" -ccompat -fvisibility=hidden -mcpu=cortex-m33 -mfloat-abi=softfp -mfpu=fpv5-sp-d16 -nostdinc
      -Ilibc/include -Ilibc/musl/include "-I$tcc/include")
run() { "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "$1" 2>&1 || echo "status $?"; }

# variables <count>: a.c has them, b.c their sum
variables() {
    seq 0 $(($1 - 1)) | sed 's/.*/int g& = &;/' > "$work/a.c"
    { seq 0 $(($1 - 1)) | sed 's/.*/extern int g&;/'
      echo 'long sum(void) { long s = 0;'
      seq 0 $(($1 - 1)) | sed 's/.*/s += g&;/'
      echo 'return s; }'; } > "$work/b.c"
}

cat > "$work/main.c" <<'END'
#include <stdio.h>
long sum(void);
int main(void) {
    printf("%ld\n", sum());
    return 0;
}
END
for count in 600 900 2000 9000; do
    variables $count
    for level in -O0 -O2 -Os; do
        for order in "a b" "b a"; do
            got="not linked"
            if tools/cc.sh "$tcc" --libc $level "$work/${order% *}.c" "$work/${order#* }.c" "$work/main.c" -o "$work/many"; then got=$(run "$work/many"); fi
            if [ "$got" = $((count * (count - 1) / 2)) ]; then
                echo "many, $level: $count variables, $order"
            else
                echo "many, $level, $count variables, $order: $got" >&2
                failed=1
            fi
        done
    done
done

variables 600
echo 'long sum(void); int theirs(void); int main(void) { return sum() == 179700 ? theirs() : 99; }' > "$work/main.c"
for test in registers joined setjmp; do
    for level in -O0 -O1 -O2 -Os; do
        "$tcc/armv8m-tcc" "${with[@]}" $level -Dmain=theirs -c tests/$test.c -o "$work/theirs.o"
        tools/cc.sh "$tcc" --libc $level tests/$test.c -o "$work/near"
        tools/cc.sh "$tcc" --libc $level "$work"/{b,a,main}.c "$work/theirs.o" -o "$work/far" || true
        run "$work/near" > "$work/want"
        run "$work/far" > "$work/got"
        if [ -s "$work/want" ] && diff "$work/want" "$work/got"; then
            echo "far, $test, $level: $(wc -l < "$work/want") lines agree"
        else
            echo "far, $test, $level: differs" >&2
            failed=1
        fi
        rm -f "$work/far"
    done
done
[ -z "$failed" ]
