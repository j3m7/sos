#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# build.sh <compiler's directory> <-O0 or -O2> <directory>: `make` there, with the library that sdk/tools/libc.sh has built.
set -euo pipefail
tcc=$(cd "${1:?usage: build.sh <compiler\'s directory> <level> <directory>}" && pwd)
out=$(cd "$3" && pwd)
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
# SOS runs lines only for a program with this mark (docs/design/program-lines.md). The heap: what a Makefile may take (makefile.h) and two texts.
"$sos/sdk/tools/cc.sh" "$tcc" --libc "$2" -runs-lines -heap-size=786432 -DSOS_PROGRAM -DSOS_BOARD_PLUS2=1 "-I$sos/apps/tar" "-I$sos/src" \
    "$sos"/apps/make/{make,makefile,sos}.c "$sos"/src/files/{path,untrusted}.c "$sos/src/shell/words.c" -o "$out/make"
python3 -I "$sos/sdk/tools/apart.py" "$out/make" > /dev/null
