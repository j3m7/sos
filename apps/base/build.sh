#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# build.sh <compiler's directory> <-O0 or -O2> <directory>: `less`, `edit`, `man`, `watch` and `pkg` there, with the libraries that sdk/tools/libc.sh, screen-so.sh and compress.sh
# have built.
set -euo pipefail
tcc=$(cd "${1:?usage: build.sh <compiler\'s directory> <level> <directory>}" && pwd)
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
mapfile -t screen < <("$sos/sdk/view/files.sh")
# one <program> <heap> [<source or option>...]
one() {
    "$sos/sdk/tools/cc.sh" "$tcc" --libc "$level" "-heap-size=$2" "-I$sos/src" "$sos/apps/base/$1.c" "${@:3}" "${screen[@]}" -o "$to/$1"
    python3 -I "$sos/sdk/tools/apart.py" "$to/$1" > /dev/null
}
level=$2 to=$3
# What a pipe brings (KEEP in less.c), the pager's window of 16 KB, and what the library and the screen take. $HEAP: a smaller one, for a test.
one less "${HEAP:-327680}"
# The text (128 KB), the clipboard (32 KB), and the same.
one edit 262144
# The names of the pages, and the pager.
one man 65536 "$sos/apps/base/man_topic.c" "$sos/src/shell/termtext.c"
# The screen alone: the text of a run is no heap. SOS runs lines only for a program with this mark (docs/design/program-lines.md).
one watch 32768 -runs-lines
"$sos/apps/base/pkg/build.sh" "$tcc" "$level" "$to"
