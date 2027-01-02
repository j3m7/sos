#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# build-self.sh <our compiler's directory>: `cc`, the compiler as a program for SOS, and all that goes with it. After libc.sh. In out/card
#   board      the directory in cc's source package from which a board makes the package cc itself, with `make` and `pkg pack`
#              (apps/cc/README.md): the front end, the compiler's files that are read, the libraries and headers, a Makefile
#   var/cc     what cc needs beside it on a card: libraries (lib), the compiler's own headers (lib/include), examples, licences
#   include    the headers of the packages libc, libcompress and libscreen, a directory for each, and ld: what -lz and -lscreen read.
#              On a card they are in /var/include and /var/lib, whichever packages are there
#   var/include  all those headers together
#   pc         var/cc with all of these in it, for pc-cc
#   var/bin/cc, and out/cc: made in a copy of `board` with its Makefile, by GNU make and the PC's build of the compiler
#   var/bin/cc.static, out/cc.static and var/lib, the shared libraries: only with SOS_SHARED (shared-default.sh)
#   pc-cc      that build, taking the same options as cc on a board (tools/pc-cc.c)
#   licences   what has to go with every program made here (LICENCES.md); licences-compress: with libcompress.so.1 too
#   tinycc     the compiler's sources, for the source package
set -euo pipefail
export LC_ALL=C
tcc=$(cd "${1:?usage: build-self.sh <our compiler\'s directory>}" && pwd)
[[ -x $tcc/thumb-tcc ]] || { echo "build-self.sh: $tcc isn't from build-cc.sh" >&2; exit 1; }
cd "$(dirname "${BASH_SOURCE[0]}")/.."
[[ -f out/note.o ]] || { echo "build-self.sh: run libc.sh with this compiler first" >&2; exit 1; }
sos=$(cd .. && pwd)
# shellcheck source=sdk/tools/shared-default.sh
. tools/shared-default.sh
tools/compress.sh "$tcc"
made=(cc)
[[ ! $SOS_SHARED ]] || made+=(cc.static)
rm -rf out/card out/cc.static
c=out/card/var/cc b=out/card/board
i=out/card/include
mkdir -p out/card/var/bin out/card/tinycc "$c/lib/include" "$c/examples" $i/{libc,libcompress,libscreen}

cp -R libc/musl/include/* libc/include/*.h $i/libc/
cp -R "$tcc"/include/* "$c/lib/include/"
cp out/libc.a out/libz.a "$tcc/thumb-libtcc1.a" "$tcc/thumb-plain-atomics.a" "$c/lib/"
cp -R out/compress/include/* $i/libcompress/
cp view/libscreen.h $i/libscreen/
mkdir out/card/var/include
cp -R $i/*/* out/card/var/include/
start=out/start.o
if [[ $SOS_SHARED ]]; then
    mkdir out/card/var/lib out/card/ld
    start=out/start-so.o                    # right for both kinds of programs
    echo 'GROUP ( /var/lib/libcompress.so.1 )' > out/card/ld/libz.so                # -lz
    echo 'GROUP ( /var/lib/libscreen.so.1 )' > out/card/ld/libscreen.so             # -lscreen
    cp out/libc.so.1 out/libcompress.so.1 out/card/ld/* out/card/var/lib/
    [[ ! -f out/libscreen.so.1 ]] || cp out/libscreen.so.1 out/card/var/lib/
    cp out/libc-local.a "$c/lib/"           # what each program has for itself of the library
    # This file decides: with it `cc` makes programs that share the library, and is one itself; without it, none is.
    echo 'GROUP ( /var/lib/libc.so.1 libc-local.a )' > "$c/lib/libc.so"
fi
"$tcc/thumb-tcc" -r $start out/note.o -o "$c/lib/crt1.o"           # what every program begins with
"$tcc/thumb-tcc" -r "${start%.o}-no-dcp.o" out/note.o -o "$c/lib/crt1-no-dcp.o"           # the same with -mno-dcp
for l in m pthread; do                  # -lm and -pthread, which many Makefiles have: all there is of them is in libc.a
    "$tcc/thumb-tcc" -ar rcs "$c/lib/lib$l.a"
done
cp ../apps/cc/examples/*.c "$c/examples/"
l=out/card/licences
mkdir "$l"
cp LICENCES.md ../LICENSE "$l/"
cp libc/musl/COPYRIGHT "$l/COPYRIGHT.musl"
cp "$tcc/source/COPYING" "$l/LICENCE.tinycc"
# The Pico SDK's, from the file of the runtime that has some of it: from its copyright line to the end of that comment.
sed -n '/^ *Copyright 2020 (c) 2020 Raspberry Pi/,/\*\//{s, \*/$,,;s,^   ,,;p}' "$tcc/source/lib/thumb-dcp.S" > "$l/LICENCE.pico-sdk"
grep -q 'POSSIBILITY OF SUCH DAMAGE' "$l/LICENCE.pico-sdk"
cp -R "$l" "$l-compress"
cp out/compress/zlib/LICENSE "$l-compress/LICENCE.zlib"
cp "$l-compress"/* "$c/"
(cd "$tcc/source" && find . -maxdepth 1 -type f ! -name '.*' -print0 && find include lib -type f ! -name '*.[oa]' -print0) |
    (cd "$tcc/source" && xargs -0 cp --parents -t "$sos/sdk/out/card/tinycc")

files=out/card/pc                           # the same files for pc-cc, and all else beside them, as there is no /var/include and /var/lib here
cp -R "$c" "$files"
cp -R out/card/var/include "$files/"
if [[ $SOS_SHARED ]]; then
    cp out/libc.so.1 out/libcompress.so.1 "$files/lib/"
    echo 'GROUP ( libc.so.1 libc-local.a )' > "$files/lib/libc.so"
    echo 'GROUP ( libcompress.so.1 )' > "$files/lib/libz.so"
    if [[ -f out/libscreen.so.1 ]]; then
        cp out/libscreen.so.1 "$files/lib/"
        echo 'GROUP ( libscreen.so.1 )' > "$files/lib/libscreen.so"
    fi
fi
gcc -O1 "-DTCC=\"$tcc/thumb-tcc\"" "-DSOS_CC=\"$sos/sdk/$files\"" ../apps/cc/cc.c tools/pc-cc.c -o out/card/pc-cc

cp -R "$c" "$b"
cp ../apps/cc/cc.c ../apps/cc/Makefile ../apps/cc/compile.opts "$b/"
cp -R ../apps/cc/man "$b/"
mkdir "$b/tinycc"
cp "$tcc"/{config,tccdefs_}.h "$b/tinycc/"
(cd "$b" && "$sos/sdk/out/card/pc-cc" @compile.opts "-I$tcc/source" -M "$tcc/source/tcc.c") | sed 's/\\$//' | tr -s ' ' '\n' |
    grep "^$tcc/source/" | sort -u | xargs cp -t "$b/tinycc"
{                                       # its package has the files of the one made here: all of var/cc
    grep -E '^(name|version|about|needs|board|bin): ' ../apps/cc/PKG.in | sed '/^bin: /s, sdk/out/, ,g'
    echo "files: $(cd "$c" && find . -type f | sed -E 's,^\./,,; s,^(.*/).*,\1*,' | sort -u | xargs)"
} > "$b/PKG.in"

rm -rf out/self
cp -R "$b" out/self
nice make -C out/self -r -s CC="$sos/sdk/out/card/pc-cc" "${made[@]}"
for p in "${made[@]}"; do
    cp "out/self/$p" out/
    cp "out/$p" out/card/var/bin/
    python3 -I tools/apart.py "out/$p"
    ls -l "out/$p"
done
