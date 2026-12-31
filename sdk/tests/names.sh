#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# names.sh <compiler's directory>: what patches/ changes in the compiler. A program's own function is called although
# the library has one of that name (names.c, by what the PC's compiler makes of it), its own functions, as __builtin_ffs(),
# are there at each level (builtins.c), what a call's arguments do isn't lost (arguments.c), an assignment goes to its own
# variable (arms.c), and a file that couldn't be written in full is an error and doesn't stay. $PYTHON has the `unicorn`
# package.
set -euo pipefail
tcc=$(cd "${1:?usage: names.sh <compiler\'s directory>}" && pwd)
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
cd "$(dirname "${BASH_SOURCE[0]}")/.."
tools/libc.sh "$tcc" > /dev/null
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir "$work/root"
failed=
with=("-B$tcc/lib" -ccompat -fvisibility=hidden -mcpu=cortex-m33 -mfloat-abi=softfp -mfpu=fpv5-sp-d16 -nostdinc)
for how in 1 2 3 5 6; do
    files=("-DHOW=$how" tests/names.c)
    gcc -w -O0 -fno-builtin -c "${files[@]}" -o "$work/pc.o"
    pc=("$work/pc.o")
    if [ $how = 3 ]; then
        gcc -w -O0 -fno-builtin -c -DHOW=4 tests/names.c -o "$work/pc4.o"; pc+=("$work/pc4.o")
    fi
    gcc -o "$work/pc" "${pc[@]}"
    "$work/pc" > "$work/want"
    for level in -O0 -O1 -O2 -Os "-O2 -fno-builtin"; do
        ours=(tests/names.c)
        if [ $how = 3 ]; then
            # shellcheck disable=SC2086 # words
            "$tcc/armv8m-tcc" "${with[@]}" $level -DHOW=4 -c tests/names.c -o "$work/names4.o"; ours+=("$work/names4.o")
        fi
        # shellcheck disable=SC2086 # words
        tools/cc.sh "$tcc" --libc $level "-DHOW=$how" "${ours[@]}" -o "$work/names"
        "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "$work/names" > "$work/got" 2>&1 || true
        if diff "$work/want" "$work/got"; then
            echo "names, $how, $level: $(wc -l < "$work/want") lines agree"
        else
            failed=1
        fi
    done
done
for test in builtins arguments arms; do
    gcc -w -O0 -fno-builtin tests/$test.c -lm -o "$work/pc"
    "$work/pc" > "$work/want"
    for level in -O0 -O1 -O2 -Os; do
        tools/cc.sh "$tcc" --libc $level tests/$test.c -o "$work/$test"
        "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "$work/$test" > "$work/got" 2>&1 || true
        if diff "$work/want" "$work/got"; then
            echo "$test, $level: $(wc -l < "$work/want") lines agree"
        else
            failed=1
        fi
    done
done
# A limit on a file's size stands for the full disk: 1 KB, less than each of these has.
{ echo 'int table[1000] = { 1 };'; echo 'int main(void) { return table[0]; }'; } > "$work/big.c"
for ((i = 0; i < 40; i++)); do echo "#include \"a_header_with_a_long_name_$i.h\""; printf "typedef int i$i;\n%.0s" {1..20} > "$work/a_header_with_a_long_name_$i.h"; done > "$work/many.c"
full() {        # <file> <command>
    local file=$1; shift
    if (trap '' XFSZ; ulimit -f 1; "$@") > "$work/said" 2>&1; then
        echo "full disk: no error for ${file##*/}"; failed=1
    elif [ -e "$file" ] || ! grep -q 'could not write' "$work/said"; then
        echo "full disk: ${file##*/} stays, or no message: $(< "$work/said")"; failed=1
    else
        echo "full disk, ${file##*/}: $(tail -n 1 "$work/said")"
    fi
}
cc=("$tcc/armv8m-tcc" "${with[@]}")
full "$work/big.o" "${cc[@]}" -c "$work/big.c" -o "$work/big.o"
full "$work/big" tools/cc.sh "$tcc" "$work/big.c" -o "$work/big"
full "$work/big.elf" tools/cc.sh "$tcc" -Wl,--oformat=elf32-littlearm "$work/big.c" -o "$work/big.elf"
full "$work/many.d" "${cc[@]}" -c "$work/many.c" -o "$work/many.o" -MD -MF "$work/many.d"
[ ! -e "$work/many.o" ] || { echo "full disk: many.o stays, without its many.d"; failed=1; }
full "$work/many.i" "${cc[@]}" -E "$work/many.c" -o "$work/many.i"
[ -z "$failed" ]
