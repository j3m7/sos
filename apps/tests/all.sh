#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# all.sh: every test of the Lua apps (<app>/tests, and tests/ for all of them), side by side (`just test-apps`), with one line for each, and all that a failed one printed.
# JOBS: how many at once (the processors). LUA: the interpreter (lua, which has to be 5.5).
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
export LUA=${LUA:-lua}
"$LUA" -e 'assert(_VERSION == "Lua 5.5", "these tests need Lua 5.5, not " .. _VERSION)'
one() {
    local out
    if out=$("$LUA" "$1" 2>&1); then
        echo "ok      $1: $(tail -n 1 <<< "$out")"
    else
        printf 'FAILED  %s\n%s\n' "$1" "$out"
        return 1
    fi
}
export -f one
tests=()
for t in */tests/*.lua tests/*.lua; do
    [[ $t == vlm/tests/fakela.lua ]] || tests+=("$t")       # a module of the others
done
printf '%s\n' "${tests[@]}" | xargs -P "${JOBS:-$(nproc)}" -I{} bash -c 'one {}'
