#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# bool.sh <compiler's directory>: `bool` in a program for SOS is C's _Bool: bool.c, at every level, by what the PC's
# compiler makes of it. $PYTHON has the `unicorn` package.
set -euo pipefail
tcc=$(cd "${1:?usage: bool.sh <compiler\'s directory>}" && pwd)
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
cd "$(dirname "${BASH_SOURCE[0]}")/.."
tools/libc.sh "$tcc" > /dev/null
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir "$work/root"
failed=
gcc -Wall -Wextra -Wno-bool-operation -Wno-int-in-bool-context -Wno-address -fsanitize=undefined -fno-sanitize-recover -O1 tests/bool.c -o "$work/pc"
"$work/pc" > "$work/want"
for level in -O0 -O1 -O2 -Os; do
    tools/cc.sh "$tcc" --libc $level tests/bool.c -o "$work/bool"
    "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "$work/bool" > "$work/got" 2>&1 || true
    if diff "$work/want" "$work/got"; then
        echo "bool, $level: $(wc -l < "$work/want") lines agree"
    else
        echo "bool, $level: differs" >&2
        failed=1
    fi
done
[ -z "$failed" ]
