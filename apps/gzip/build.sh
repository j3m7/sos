#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# build.sh <compiler's directory> <-O0 or -O2> <directory>: gzip, gunzip and zcat for it, three equal files: the program goes by the name it is
# started by, and SOS has the code of equal files in memory once. With the libraries that sdk/tools/libc.sh and compress.sh have built. The
# sources are the firmware's; its card and its shell are tar's (apps/tar).
set -euo pipefail
tcc=$(cd "${1:?usage: build.sh <compiler\'s directory> <level> <directory>}" && pwd)
out=$(cd "$3" && pwd)
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
. "$sos/sdk/tools/shared-default.sh"
zlib=$sos/sdk/out/libz.a
[[ -z $SOS_SHARED ]] || zlib=$sos/sdk/out/libcompress.so.1
# The heap: 175 KB with -9, whose window is 32 KB; 63 without it, 48 to unpack. With less than that (native -m) -9 takes the small window.
"$sos/sdk/tools/cc.sh" "$tcc" --libc "$2" -heap-size=229376 -DSOS_PROGRAM -DZLIB_CONST -DSOS_BOARD_PLUS2=1 -DGZIP -DGZW_LARGE_BEST "-I$sos/apps/tar" "-I$sos" \
    "-I$sos/src" "-I$sos/sdk/out/compress/include" "$sos"/apps/tar/{host,card}.c "$sos"/src/files/{gzip,gz,gzw,unz,path}.c "$sos/src/time/tzshow.c" \
    "$sos"/src/time/{tzrule,timeconv}.c "$zlib" -o "$out/gzip"
python3 -I "$sos/sdk/tools/apart.py" "$out/gzip" > /dev/null
cp "$out/gzip" "$out/gunzip"
cp "$out/gzip" "$out/zcat"
