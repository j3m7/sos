#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# make.sh <our compiler's directory>: the small libraries and their program again (../README.md). The compiler is from sdk/tools/build-cc.sh.
set -euo pipefail
tcc=$(cd "${1:?usage: make.sh <our compiler\'s directory>}" && pwd)
cd "$(dirname "${BASH_SOURCE[0]}")"
sdk=../../../../sdk
t=("$tcc/thumb-tcc" "-B$tcc" -mfdpic -O2 -nostdlib -nostdinc "-I$tcc/include" -I../../../../src "-I$sdk/start" "-I$sdk/libc/include" "-I$sdk/libc/musl/include")
"${t[@]}" -shared -Wl,-soname=libone.so.1 "$sdk/start/lib_note.c" one.c "$tcc/thumb-libtcc1.a" -o libone.so.1
"${t[@]}" -shared -Wl,-soname=libtwo.so.1 "$sdk/start/lib_note.c" two.c libone.so.1 "$tcc/thumb-libtcc1.a" -o libtwo.so.1
"${t[@]}" -stack-size=4096 "$sdk/start/start.c" "$sdk/start/note.c" use.c libtwo.so.1 libone.so.1 "$tcc/memory.a" "$tcc/thumb-libtcc1.a" -o use
n=0
for what in lib_write_code lib_write_constant lib_run_data lib_calls; do
    "${t[@]}" -DOUT=$((++n)) -stack-size=4096 "$sdk/start/start.c" "$sdk/start/note.c" out.c libtwo.so.1 libone.so.1 "$tcc/memory.a" "$tcc/thumb-libtcc1.a" -o $what
done
"$sdk/tools/lib-hash.py" libone.so.1 libtwo.so.1
chmod 644 use lib_write_code lib_write_constant lib_run_data lib_calls libone.so.1 libtwo.so.1
# The same as an input of tests/fuzz/fuzz_native_lib.c.
python3 - use libtwo.so.1 libone.so.1 > ../../../fuzz/corpus/native_lib/use << 'P'
import struct, sys
files = [open(f, "rb").read() for f in sys.argv[1:]]
sys.stdout.buffer.write(struct.pack("<3H", *map(len, files)) + b"".join(files))
P
