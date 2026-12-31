#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# cc.sh <compiler's directory> [--libc] <tcc's arguments>: a program for SOS, with the startup code alone
# (start/), or with the C library (libc/, built by libc.sh before). What the options are for:
#   -ccompat               plain C; without it the fork reads a C of its own
#   -fvisibility=hidden    no names in the file: SOS refuses a file that has them
#   fpv5-sp-d16, softfp    floats by the processor, doubles in software: the coprocessor is closed
# With our own compiler (tools/build-cc.sh) none of these are needed, and the program is an ELF file.
set -euo pipefail
tcc=${1:?usage: cc.sh <compiler\'s directory> <arguments>}
shift
here=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
# Never the PC's own headers: without the library, a program still has the library's stdint.h and the like.
headers=(-nostdinc "-I$here/libc/include" "-I$here/libc/musl/include" "-I$tcc/include")
what=(-nostdlib "${headers[@]}" "-I$here/start" "-I$here/../src" "$here/start/start.c")
if [ -x "$tcc/thumb-tcc" ]; then
    own=("$tcc/thumb-tcc" "-B$tcc" -nostdlib "${headers[@]}")
    if [ "${1:-}" = --libc ]; then
        shift
        exec "${own[@]}" "$here/out/sos.o" "$here/out/note.o" "$@" "$here/out/libc.a" "$tcc/thumb-libtcc1.a"
    fi
    exec "${own[@]}" "-I$here/start" "-I$here/../src" "$here/start/start.c" "$here/start/note.c" "$@" "$tcc/thumb-libtcc1.a" "$tcc/memory.a"
fi
after=()
if [ "${1:-}" = --libc ]; then
    shift
    what=(-nostdlib "${headers[@]}" "$here/out/sos.o")
    # The compiler searches its floating point library before its other one, which needs a part of it: both
    # once more, in the order that works.
    after=("$here/out/libc.a" "$here/out/libtcc1.a" "$tcc/lib/fp/libtcc1-fp-vfpv4-sp-armv8m.a")
fi
exec "$tcc/armv8m-tcc" "-B$tcc/lib" "-L$tcc" "-L$tcc/lib/fp" -ccompat -fvisibility=hidden \
    -mcpu=cortex-m33 -mfloat-abi=softfp -mfpu=fpv5-sp-d16 "${what[@]}" "$@" "${after[@]}"
