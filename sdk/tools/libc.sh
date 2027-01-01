#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# libc.sh <compiler's directory>: out/libc.a (the library) and out/start.o (the beginning of a program that uses it)
# and out/note.o (what a program says about itself); and the library as a shared one (tools/libc-so.sh).
set -euo pipefail
export LC_ALL=C                             # the order of the files in the library
tcc=$(cd "${1:?usage: libc.sh <compiler\'s directory>}" && pwd)
cd "$(dirname "${BASH_SOURCE[0]}")/.."
rm -rf out/libc
mkdir -p out/libc
cc=("$tcc/thumb-tcc")
flags=("-B$tcc" -nostdinc -Ilibc/include -Ilibc/musl/include "-I$tcc/include" -Istart -I../src)
# The firmware's names in localtime() become the library's own: a program may have functions called so.
for name in $(grep -ohE '\b(tzrule|timeconv)_[a-z_]+\(' ../src/time/tzrule.h ../src/time/timeconv.h | tr -d '(' | sort -u); do
    flags+=("-D$name=__libc_$name")
done
objects=()
for c in libc/*.c libc/heap/*.c ../src/time/tzrule.c ../src/time/timeconv.c libc/*.S; do
    [ "$c" = libc/start.c ] && continue             # out/start.o, in every program
    o=out/libc/$(basename "$(dirname "$c")")_$(basename "${c%.*}").o
    text=()
    case $c in ../src/*) text=(-Dsnprintf=__zone_no_text) ;; esac       # libc/zone.c
    "${cc[@]}" "${flags[@]}" "${text[@]}" -c "$c" -o "$o"
    objects+=("$o")
done
# musl's functions, one object each: a program gets those it uses. Its sqrt() has another name, as libc/sqrt.S
# calls it, and libc/*.S has a file in the place of its sqrtf(), memcpy(), memmove(), memset(), memcmp(), strcmp() and strncmp().
printf '%s\n' libc/musl/*.c libc/musl/*/*.c | grep -vxE 'libc/musl/(sqrtf|string/(mem(cpy|move|set|cmp)|strn?cmp))\.c' | xargs -P "${JOBS:-6}" -I{} sh -c 'o=out/libc/musl_$(basename "$1" .c).o
    [ "$1" = libc/musl/sqrt.c ] && set -- "$@" -Dsqrt=__sqrt_soft; shift; "$@" -o "$o"' - {} \
    "${cc[@]}" -Ilibc/musl/private -Ilibc/musl/src/internal -Ilibc/musl/src/include "${flags[@]}" -c {}
objects+=(out/libc/musl_*.o)
"${cc[@]}" "${flags[@]}" -c libc/start.c -o out/start.o
"${cc[@]}" "${flags[@]}" -DSOS_NO_DCP -c libc/start.c -o out/start-no-dcp.o
rm -f out/libc.a
"${cc[@]}" -ar rcs out/libc.a "${objects[@]}"
"${cc[@]}" "${flags[@]}" -c start/note.c -o out/note.o
rm -f out/libc.so.1
[ "${SOS_CC_FORM:-two}" = one ] || tools/libc-so.sh "$tcc"      # a library needs programs in two parts
