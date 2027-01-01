#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# cc.sh <compiler's directory> [--libc] <tcc's arguments>: a program for SOS, with the startup code alone
# (start/), or with the C library (libc/, built by libc.sh before).
set -euo pipefail
tcc=${1:?usage: cc.sh <compiler\'s directory> <arguments>}
shift
here=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
# Never the PC's own headers: without the library, a program still has the library's stdint.h and the like.
headers=(-nostdinc "-I$here/libc/include" "-I$here/libc/musl/include" "-I$tcc/include")
# A program's data is in PSRAM, where strex never stores: atomic operations by plain instructions (the compiler's lib/thumb-atomic.S).
runtime=("$tcc/thumb-plain-atomics.a" "$tcc/thumb-libtcc1.a")
# -mno-dcp: a start file that doesn't turn the double-precision coprocessor on. The last of the two options counts, as in the compiler.
dcp=""
for a in "$@"; do case $a in -mno-dcp) dcp=-no-dcp ;; -mdcp) dcp="" ;; esac; done
own=("$tcc/thumb-tcc" "-B$tcc" -nostdlib "${headers[@]}")
if [ "${1:-}" = --libc ]; then
    shift
    # shellcheck source=sdk/tools/shared-default.sh
    . "$here/tools/shared-default.sh"
    if [ "$SOS_SHARED" ]; then
        exec "${own[@]}" -D__SOS_SHARED__ "$here/out/start-so$dcp.o" "$here/out/note.o" "$@" "$here/out/libc.so.1" "$here/out/libc-local.a" \
            "${runtime[@]}"
    fi
    exec "${own[@]}" "$here/out/start$dcp.o" "$here/out/note.o" "$@" "$here/out/libc.a" "${runtime[@]}"
fi
exec "${own[@]}" "-I$here/start" "-I$here/../src" ${dcp:+-DSOS_NO_DCP} "$here/start/start.c" "$here/start/note.c" "$@" "${runtime[@]}" "$tcc/memory.a"
