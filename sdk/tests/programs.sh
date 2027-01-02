#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# programs.sh <compiler's directory>: every example, each file checked by apart.py.
set -euo pipefail
levels=(-O2)            # -O0 only leaves out what our compiler does for speed
tcc=$(cd "${1:?usage: programs.sh <compiler\'s directory>}" && pwd)
cd "$(dirname "${BASH_SOURCE[0]}")/.."
mkdir -p out
for c in examples/*.c tests/hostile/*.c tests/net/*.c; do
    for level in "${levels[@]}"; do
        tools/cc.sh "$tcc" "$level" "$c" -o "out/$(basename "$c" .c)$level"
    done
done
python3 -I tools/apart.py out/*-O2

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
echo '__attribute__((visibility("default"))) int three(void) { return 3; }' > "$work/mark.c"

# -private-code: the firmware's loader finds the mark, in programs and libraries, and one byte of the file is another
for m in "" -private-code; do
    tools/cc.sh "$tcc" $m examples/hello.c -o "$work/hello$m"
    "$tcc/thumb-tcc" "-B$tcc" -nostdlib -nostdinc -Iinclude -Ilibc/musl/include -I../src -shared -Wl,-soname=mark.so $m start/lib_note.c "$work/mark.c" -o "$work/mark$m.so"
    [[ $("${PYTHON:-python3}" tools/run.py .. "$work" "$work/hello$m") == *ello* ]]
done
[[ $(tests/marked.sh "$work"/hello{,-private-code} "$work"/mark{,-private-code}.so | tr '\n' ' ') == "open private open private " ]]
for f in hello%s mark%s.so; do
    # shellcheck disable=SC2059
    [[ $(cmp -l "$work/$(printf "$f" "")" "$work/$(printf "$f" -private-code)" | wc -l) == 1 ]]
done
for f in "$work"/mark{,-private-code}.so; do tools/lib-hash.py "$f"; done
python3 -I tools/apart.py "$work"/hello{,-private-code} "$work"/mark{,-private-code}.so
# any other bit there is still refused
python3 -I - "$work/hello" "$work/other" <<'P'
import sys
b = bytearray(open(sys.argv[1], "rb").read())
b[b.index(bytes((1, 0, 0, 0)) + b"SOS\0") + 19] = 0x80
open(sys.argv[2], "wb").write(b)
P
! python3 -I tools/apart.py "$work/other" > "$work/said" || { echo "programs: apart.py takes an unknown mark" >&2; exit 1; }
grep -q 'the note of a program for SOS' "$work/said"
echo "programs: -private-code marks programs and libraries, and the loader knows it"
# -runs-lines: the same for a program, alone and beside the other mark; a library can't have it, nor say that it does
tools/cc.sh "$tcc" -runs-lines examples/hello.c -o "$work/lines"
tools/cc.sh "$tcc" -runs-lines -private-code examples/hello.c -o "$work/both"
[[ $(tests/marked.sh "$work"/{hello,lines,both} | tr '\n' ',') == "open,open lines,private lines," ]]
[[ $(cmp -l "$work/hello" "$work/lines" | wc -l) == 1 ]]
python3 -I tools/apart.py "$work"/{lines,both}
python3 -I - "$work/mark.so" <<'P'
import sys
b = bytearray(open(sys.argv[1], "rb").read())
b[b.index(bytes((1, 0, 0, 0)) + b"SOS\0") + 19] = 0x20
open(sys.argv[1], "wb").write(b)
P
tools/lib-hash.py "$work/mark.so"
! python3 -I tools/apart.py "$work/mark.so" > "$work/said" || { echo "programs: apart.py takes a library that runs lines" >&2; exit 1; }
echo "programs: -runs-lines marks programs, and the loader knows it"

# tools/run.py takes GCC's files too: those of the firmware's own tests (tests/data/native/README.md).
for name in hello args tables; do
    "${PYTHON:-python3}" tools/run.py .. "$work" "../tests/data/native/$name.elf" one two
done > "$work/said"
printf 'hello\none two\ngood\n' | diff - "$work/said"
echo "programs: GCC's files run too"
