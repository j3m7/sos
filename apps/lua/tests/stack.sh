#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# stack.sh <compiler's directory>: how much of its stack `lua` takes at Lua's limit of nested C calls, for every case of scripts/stack.lua, in the
# emulator ($PYTHON has the `unicorn` package). By hand, half a minute: after a change of the compiler, of Lua or of LUAI_MAXCCALLS. The program
# is built with a stack of 1 MB for it, so that Lua's limit comes first. It fails if the worst case needs over nine tenths of the real stack.
set -euo pipefail
export LC_ALL=C.UTF-8 PYTHON=${PYTHON:-python3}
tcc=$(cd "${1:?usage: stack.sh <compiler\'s directory>}" && pwd)
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
sos=$(cd "$here/../../.." && pwd)
stack=$(sed -n 's/.*{STACK:-\([0-9]*\)}.*/\1/p' "$here/../build.sh")
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
STACK=1048576 "$sos/apps/lua/build.sh" "$tcc" -O2 "$work"
export work here sos MEM=4194304
one() {
    mkdir "$work/$1"
    cp "$here/scripts/stack.lua" "$work/$1/"
    MEM_SHOW=1 timeout 200 "$PYTHON" "$sos/sdk/tools/run.py" "$sos" "$work/$1" "$work/lua" stack.lua "$1" > "$work/$1.out" 2>&1 || echo "ended with $?" >> "$work/$1.out"
    printf '%s\t%s\t%s\n' "$(sed -n 's/.*, stack \([0-9]*\) of .*/\1/p' "$work/$1.out")" "$1" "$(grep -E '^(true|false|ended)' "$work/$1.out" | tr '\n' ' ')"
}
export -f one
mkdir "$work/list"
cp "$here/scripts/stack.lua" "$work/list/"
"$PYTHON" "$sos/sdk/tools/run.py" "$sos" "$work/list" "$work/lua" stack.lua list | tr ' ' '\n' | xargs -P "${JOBS:-$(nproc)}" -I{} bash -c 'one {}' | sort -n > "$work/all"
echo "stack in bytes, case, how it ended and how many levels it had"
cat "$work/all"
worst=$(tail -n 1 "$work/all" | cut -f 1)
echo "the most: $worst of $stack, $(((stack - worst) * 100 / stack)) % to spare"
((worst * 10 <= stack * 9)) && ! grep -q $'^\t\|ended' "$work/all"
