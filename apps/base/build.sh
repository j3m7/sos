#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# build.sh <compiler's directory> <-O0 or -O2> <directory>: `less` there, with the libraries that sdk/tools/libc.sh and screen-so.sh have built.
set -euo pipefail
tcc=$(cd "${1:?usage: build.sh <compiler\'s directory> <level> <directory>}" && pwd)
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
mapfile -t screen < <("$sos/sdk/view/files.sh")
# The heap: what a pipe brings (KEEP in less.c), the pager's window of 16 KB, and what the library and the screen take. $HEAP: a smaller one, for a test.
"$sos/sdk/tools/cc.sh" "$tcc" --libc "$2" "-heap-size=${HEAP:-327680}" "-I$sos/src" "$sos/apps/base/less.c" "${screen[@]}" -o "$3/less"
python3 -I "$sos/sdk/tools/apart.py" "$3/less" > /dev/null
