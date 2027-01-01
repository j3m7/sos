#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# build.sh <compiler's directory> <-O0 or -O2> <directory>: `http` there, with the library that sdk/tools/libc.sh has built. It is the
# firmware's source; only host.c and conn.c are the program's own.
set -euo pipefail
tcc=$(cd "${1:?usage: build.sh <compiler\'s directory> <level> <directory>}" && pwd)
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
shared=(net/http net/http_msg shell/termtext time/tzshow time/tzrule time/timeconv)
files=("${shared[@]/#/$sos/src/}")
# The heap: 9.4 KB for a request and the answer's headers, 13 with a `post` of 1,900 bytes; its text comes three times, and words are 4 KB at most. SOS_HAVE_FILES=0: no zlib, which http never asks for.
"$sos/sdk/tools/cc.sh" "$tcc" --libc "$2" -heap-size=32768 -DSOS_PROGRAM -DSOS_HAVE_FILES=0 -DSOS_BOARD_PLUS2=1 "-I$sos/apps/http" \
    "-I$sos" "-I$sos/src" "$sos"/apps/http/{host,conn}.c "${files[@]/%/.c}" -o "$3/http"
python3 -I "$sos/sdk/tools/apart.py" "$3/http" > /dev/null
