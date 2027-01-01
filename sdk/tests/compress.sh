#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# compress.sh <our compiler's directory>: compress/check.c with libcompress.so.1 and with libz.a, as `cc -lz` makes it, in the emulator
# (tools/run.py; $PYTHON has the `unicorn` package). What it prints has to be what the same zlib prints that the PC's compiler made. Then the list of
# what the library offers. After self.sh or tools/build-self.sh with the same compiler.
set -euo pipefail
: "${1:?usage: compress.sh <our compiler\'s directory>}"
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
cd "$sos/sdk"
cc=out/card/pc-cc
if [[ ! -x $cc || ! -e out/card/pc/lib/libz.so ]]; then
    echo "compress.sh: run tools/build-self.sh first, with shared libraries" >&2
    exit 1
fi
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir "$work/root"
gcc -w -O2 -DZ_HAVE_UNISTD_H -Iout/compress/zlib tests/compress/check.c out/compress/zlib/*.c -o "$work/pc" &
$cc -O2 tests/compress/check.c -o "$work/shared" -lz
$cc -O2 -DLARGE tests/compress/check.c -o "$work/large" -lz
$cc -O2 -static-pie tests/compress/check.c -o "$work/static" -lz
wait $!
for how in shared static; do "$work/pc" > "$work/$how.want"; done
"$work/pc" short > "$work/large.want"
running=()
for how in shared large static; do
    short=()
    [ "$how" != large ] || short=(short)
    MEM=$((2 << 20)) LIBS=$PWD/out "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "$work/$how" "${short[@]}" > "$work/$how.out" 2>&1 &
    running+=($!)
done
for pid in "${running[@]}"; do wait "$pid" || true; done         # what it printed says it
failed=0
for how in shared large static; do
    if diff "$work/$how.want" "$work/$how.out" > "$work/differ"; then
        echo "compress, $how: $(wc -l < "$work/$how.want") lines agree, $(stat -c %s "$work/$how") bytes"
    else
        echo "compress, $how:"; head "$work/differ"; failed=1
    fi
done
grep -q 'libcompress\.so\.1' "$work/shared" || { echo "compress: -lz doesn't make a program that shares the library"; failed=1; }
! grep -q 'libcompress\.so\.1' "$work/static" || { echo "compress: a program with -static-pie needs the library"; failed=1; }
# A length has 64 bits, whatever the program defines and whichever header comes first.
for header in zlib.h zconf.h; do
    echo "#include <$header>"$'\n_Static_assert(sizeof(z_off_t) == 8 && sizeof(z_off64_t) == 8, "a length");' > "$work/size.c"
    for define in Z_SOLO _LARGEFILE64_SOURCE _FILE_OFFSET_BITS=64 _FILE_OFFSET_BITS=32 _POSIX_C_SOURCE=200809L ZLIB_CONST; do
        $cc "-D$define" -c "$work/size.c" -o "$work/size.o" || { echo "compress: $header with $define"; failed=1; }
    done
done
# What isn't there is an error of the linker's, in both kinds.
printf '#include <zlib.h>\nint main(void) { return gzopen("a", "r") == 0; }\n' > "$work/gz.c"
for how in "" -static-pie; do
    if $cc $how "$work/gz.c" -o "$work/gz" -lz 2> "$work/said" || ! grep -q gzopen "$work/said"; then
        echo "compress: gzopen() $how: $(cat "$work/said")"; failed=1
    fi
done
tests/offers.py libcompress || failed=1
exit "$failed"
