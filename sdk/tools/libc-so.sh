#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# libc-so.sh <our compiler's directory>: the C library as a shared library (docs/design/shared-code.md §11). libc.sh calls it. In out/
#   libc.so.1       the library, for a board's /var/lib. What it offers is the list libc/offers.txt
#   libc-local.a    what stays in each program: maths, the screen, setjmp(), and the small functions of string.h that are faster there
#   start-so.o      the beginning of a program that uses it; start-so-no-dcp.o: with -mno-dcp
# __SOS_SHARED__ makes the headers say which functions are the library's, so that the compiler loads r9 again behind a call of one. It is
# for programs: the library itself is compiled without it, and calls its own functions as any program does.
set -euo pipefail
export LC_ALL=C
tcc=$(cd "${1:?usage: libc-so.sh <our compiler\'s directory>}" && pwd)
cd "$(dirname "${BASH_SOURCE[0]}")/.."
rm -rf out/so
mkdir -p out/so/library out/so/local
cc=("$tcc/thumb-tcc" "-B$tcc" -O2 -nostdinc -Ilibc/include -Ilibc/musl/include "-I$tcc/include" -Istart -I../src)
inside=(-Ilibc/musl/private -Ilibc/musl/src/internal -Ilibc/musl/src/include)
zone=(-Dsnprintf=__zone_no_text)            # as in libc.sh: libc/zone.c, and the firmware's names become the library's own
for name in $(grep -ohE '\b(tzrule|timeconv)_[a-z_]+\(' ../src/time/tzrule.h ../src/time/timeconv.h | tr -d '(' | sort -u); do
    zone+=("-D$name=__libc_$name")
done
compile() {             # <directory> <options...>: the files named on stdin, the options first, as musl's own headers have to be. musl's sqrt() has another name, as libc/sqrt.S calls it
    local to=$1
    shift
    xargs -P "${JOBS:-6}" -I{} sh -c 'c=$1 to=$2; shift 2
        [ "$c" != libc/musl/sqrt.c ] || set -- "$@" -Dsqrt=__sqrt_soft
        "$@" -c "$c" -o "$to/$(echo "${c%.*}" | tr / _ | tr -d .).o"' - {} "$to" "$tcc/thumb-tcc" "$@" "${cc[@]:1}"
}
small='/(strlen|strcpy|stpcpy|strchr|strchrnul)\.c$'
maths=$(printf '%s\n' libc/musl/*.c | grep -vx libc/musl/sqrtf.c)
musl=$(printf '%s\n' libc/musl/*/*.c | grep -vxE 'libc/musl/string/(mem(cpy|move|set|cmp)|strn?cmp)\.c')     # libc/*.S has them, as in libc.sh

printf '%s\n' "$maths" "$musl" | compile out/so/library "${inside[@]}"
printf '%s\n' libc/*.c libc/heap/*.c ../src/time/{tzrule,timeconv}.c libc/*.S | grep -vxE 'libc/(start|screen)\.c' |
    compile out/so/library "${zone[@]}"
# strchr() and strcpy() need these two beside them: under another name, as the library has them for everybody else
alone=(-Dstrchrnul=__strchrnul_here -Dstpcpy=__stpcpy_here)
{ echo "$maths"; grep -E "$small" <<< "$musl"; } | compile out/so/local -D__SOS_SHARED__ -fvisibility=hidden "${alone[@]}" "${inside[@]}"
printf '%s\n' libc/{math_small,screen}.c libc/{setjmp,sqrt,sqrtf,strcmp,strncmp,memcmp}.S | compile out/so/local -D__SOS_SHARED__ -fvisibility=hidden
"${cc[@]}" -D__SOS_SHARED__ -fvisibility=hidden -c libc/start.c -o out/start-so.o
"${cc[@]}" -D__SOS_SHARED__ -DSOS_NO_DCP -fvisibility=hidden -c libc/start.c -o out/start-so-no-dcp.o
rm -f out/libc-local.a
"$tcc/thumb-tcc" -ar rcs out/so/library.a out/so/library/*.o
"$tcc/thumb-tcc" -ar rcs out/libc-local.a out/so/local/*.o

mapfile -t names < <(sed 's/#.*//; s/ .*//; /^$/d' libc/offers.txt)
{ echo '{ global:'; printf '%s;\n' "${names[@]}"; echo 'local: *; };'; } > out/so/names
"${cc[@]}" -c start/lib_note.c -o out/so/note.o
"$tcc/thumb-tcc" "-B$tcc" -nostdlib -shared -Wl,-soname=libc.so.1 -Wl,--version-script=out/so/names "${names[@]/#/-Wl,-u,}" out/so/note.o \
    out/so/library.a "$tcc/thumb-plain-atomics.a" "$tcc/thumb-libtcc1.a" -o out/libc.so.1
chmod 644 out/libc.so.1
python3 tools/lib-hash.py out/libc.so.1
