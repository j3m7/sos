#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# build.sh <compiler's directory> <-O0 or -O2> <directory>: tar and unzip for it, with the libraries that sdk/tools/libc.sh and
# compress.sh have built. They are the firmware's sources; only card.c and host.c are the programs' own.
set -euo pipefail
tcc=$(cd "${1:?usage: build.sh <compiler\'s directory> <level> <directory>}" && pwd)
out=$(cd "$3" && pwd)
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
both=(files/extract files/tar_parse files/gz files/unz files/path shell/progline time/tzshow time/tzrule time/timeconv)
tar=(files/tar files/tarread files/tar_create files/tar_write files/gzw)
unzip=(files/unzip files/zip_parse)
. "$sos/sdk/tools/shared-default.sh"
zlib=$sos/sdk/out/libz.a
[[ -z $SOS_SHARED ]] || zlib=$sos/sdk/out/libcompress.so.1
# The heap: 197 KB at most, for an extraction of more paths than it remembers (16384); a listing 65, making a gzipped archive 68.
make_one() {
    local name=$1 mark=$2
    shift 2
    "$sos/sdk/tools/cc.sh" "$tcc" --libc "$level" -heap-size=262144 -DSOS_PROGRAM -DZLIB_CONST -DSOS_BOARD_PLUS2=1 "$mark" "-I$sos/apps/tar" "-I$sos" "-I$sos/src" \
        "-I$sos/sdk/out/compress/include" "$sos"/apps/tar/{host,card}.c "${@/#/$sos/src/}" "$zlib" -o "$out/$name"
    python3 -I "$sos/sdk/tools/apart.py" "$out/$name" > /dev/null
}
level=$2
make_one tar -DTAR "${both[@]/%/.c}" "${tar[@]/%/.c}"
make_one unzip -DUNZIP "${both[@]/%/.c}" "${unzip[@]/%/.c}"
