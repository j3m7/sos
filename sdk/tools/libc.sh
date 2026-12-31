#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# libc.sh <compiler's directory>: out/libc.a (the library) and out/sos.o (its startup code and system layer); with our own
# compiler (tools/build-cc.sh) out/note.o too, what an ELF program says about itself.
set -euo pipefail
export LC_ALL=C                             # the order of the files in the library
tcc=$(cd "${1:?usage: libc.sh <compiler\'s directory>}" && pwd)
cd "$(dirname "${BASH_SOURCE[0]}")/.."
mkdir -p out/libc
flags=("-B$tcc/lib" -ccompat -O2 -fvisibility=hidden -mcpu=cortex-m33 -mfloat-abi=softfp -mfpu=fpv5-sp-d16 -nostdinc
       -Ilibc/include -Ilibc/yasos "-I$tcc/include" -Istart -I../src -DYASLIBC_NOOS)
own=""
cc=("$tcc/armv8m-tcc")
rm -f out/note.o                            # it says that the library here is our own compiler's
if [ -x "$tcc/thumb-tcc" ]; then
    own=1 cc=("$tcc/thumb-tcc")
    flags=("-B$tcc" -nostdinc -Ilibc/include -Ilibc/yasos "-I$tcc/include" -Istart -I../src -DYASLIBC_NOOS -DSOS_ELF)
fi
# The firmware's names in localtime() become the library's own: a program may have functions called so.
for name in $(grep -ohE '\b(tzrule|timeconv)_[a-z_]+\(' ../src/time/tzrule.h ../src/time/timeconv.h | tr -d '(' | sort -u); do
    flags+=("-D$name=__libc_$name")
done
objects=()
for c in libc/yasos/*.c libc/yasos/noos/*.c libc/atoi_plain.c libc/fmt_float.c libc/strtod.c libc/math_small.c \
         libc/calendar.c libc/ffs.c ../src/time/tzrule.c ../src/time/timeconv.c libc/screen.c libc/setjmp.S ${own:+libc/math_signs.c}; do
    [ "$c" = libc/yasos/atoi.c ] && continue        # atoi_plain.c has it
    o=out/libc/$(basename "$(dirname "$c")")_$(basename "${c%.*}").o
    "${cc[@]}" "${flags[@]}" -c "$c" -o "$o"
    objects+=("$o")
done
# musl's math functions, one object each: a program gets those it uses.
rm -f out/libc/musl_*.o
printf '%s\n' libc/musl/*.c | xargs -P "${JOBS:-6}" -I{} sh -c 'o=out/libc/musl_$(basename "$1" .c).o; shift; "$@" -o "$o"' - {} \
    "${cc[@]}" -Ilibc/musl/private "${flags[@]}" -c {}
objects+=(out/libc/musl_*.o)
"${cc[@]}" "${flags[@]}" -c libc/sos.c -o out/sos.o
rm -f out/libc.a
"${cc[@]}" -ar rcs out/libc.a "${objects[@]}"
if [ "$own" ]; then
    "${cc[@]}" "${flags[@]}" -c start/note.c -o out/note.o
    exit 0
fi

# The compiler's runtime once more: its helpers in C with hidden names (fabs and floor are among them), as SOS
# refuses a program with a visible one.
runtime=()
for c in libtcc1 armeabi va_list builtin yasc; do
    extra=()
    [ $c = builtin ] && extra=(-mno-sb-relative-got)
    (cd "$tcc/lib" && ../armv8m-tcc -c $c.c -o "$OLDPWD/out/libc/rt_$c.o" -B.. -ccompat -fvisibility=hidden "${extra[@]}")
    runtime+=("out/libc/rt_$c.o")
done
for c in alloca armeabi_divmod arm_string arm_mem arm_copystub armv8m_atomic; do
    runtime+=("$tcc/lib/armv8m-$c.o")
done
rm -f out/libtcc1.a
"$tcc/armv8m-tcc" -ar rcs out/libtcc1.a "${runtime[@]}"
