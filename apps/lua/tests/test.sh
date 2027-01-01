#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# test.sh <compiler's directory>: `lua` as our compiler makes it, in the emulator ($PYTHON has the `unicorn` package): what our build settings
# change, and that it runs. Lua itself is tested by its own tests: upstream.sh, by hand. After sdk/tools/libc.sh with the same compiler.
set -euo pipefail
export LC_ALL=C.UTF-8
tcc=$(cd "${1:?usage: test.sh <compiler\'s directory>}" && pwd)
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
sos=$(cd "$here/../../.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
"$sos/apps/lua/build.sh" "$tcc" -O2 "$work"
export MEM=2621440              # its heap, stack and data, and its code, which on a board lies elsewhere

# The licence in the package is the one in lua.h.
diff <(sed -n '/^\* Copyright (C)/,/^\*\*\*/p' "$sos/sdk/out/lua-source/lua.h" | sed '/^\*\*\*/d; s/^\* \{0,1\}//') <(sed 1,2d "$here/../LICENCE.lua")

# run <name> <status> <argument>...: in a directory of its own, in the background. What is in $input comes by a pipe.
pids=() names=()
run() {
    local name=$1 want=$2
    shift 2
    names+=("$name")
    mkdir -p "$work/$name/var/lua/lib/net" "$work/$name/var/tmp/$(id -u)"
    cp "$here"/scripts/*.lua "$work/$name/"
    echo 'return {from = ...}' > "$work/$name/var/lua/lib/there.lua"
    echo 'return {from = ...}' > "$work/$name/var/lua/lib/net/init.lua"
    echo 'return {from = "here"}' > "$work/$name/here.lua"
    {
        local status=0
        printf %s "${input-}" | NAME=lua PIPED=${input+1} timeout 100 "${PYTHON:-python3}" "$sos/sdk/tools/run.py" "$sos" "$work/$name" "$work/lua" "$@" \
            > "$work/$name.out" 2> "$work/$name.err" || status=$?
        [ "$status" = "$want" ] || echo "ended with $status, not $want" > "$work/$name.bad"
    } &
    pids+=($!)
}
run code 0 -e 'print(1 + 1, 2^0.5, _VERSION, #arg)'
run words 0 words.lua a "b c"
run files 0 files.lua
input='print("piped", ...)' run piped 0
input='print("piped", ...)' run dash 0 - a b
input=$'1 + 1\nprint(\n"two lines")\n' run prompt 0 -i
run modules 0 -l there -e 'print(there.from, require("net").from, require("here").from, package.cpath == "")'
run shell 0 -e 'print(os.execute()) print(os.execute("ls")) print(pcall(io.popen, "ls"))'
run error 1 -e 'local function f() error("wrong") end f()'
run memory 0 -e 'print(pcall(function() local t = {} for i = 1, 1e9 do t[i] = ("x"):rep(1000) .. i end end)) collectgarbage() print(#("x"):rep(1000))'
run memory_end 1 -e 'local function f() return 1 + f() end f()'
deep=(gsub_captures overflow_handler close_coroutine parse_tables)
for name in "${deep[@]}"; do run "$name" 0 stack.lua "$name"; done
run traceback 1 -e 'function f() return (("a"):gsub("a", f)) end f()'
for pid in "${pids[@]}"; do wait "$pid"; done

bad() { echo "lua: $1: $2"; cat "$work/$1".*; exit 1; }
for name in "${names[@]}"; do [ ! -e "$work/$name.bad" ] || bad "$name" "another status"; done
out() { printf %b "$2" | cmp -s - "$work/$1.out" || bad "$1" "another output"; }
has() { grep -qF -- "$2" "$work/$1.err" "$work/$1.out" || bad "$1" "no '$2'"; }
out code '2\t1.4142135623730951\tLua 5.5\t2\n'
out words 'words.lua\ta\tb c\t2\n'
out files 'ok\n'
out piped 'piped\n'
out dash 'piped\ta\tb\n'
has prompt '> 2'; has prompt '>> two lines'
out modules 'there\tnet\there\ttrue\n'
out shell "false\nnil\tFunction not implemented\t38\nfalse\t'popen' not supported\n"
has error 'lua: (command line):1: wrong'; has error 'stack traceback:'
out memory 'false\tnot enough memory\n1000\n'
has memory_end 'lua: not enough memory'
for name in gsub_captures close_coroutine; do out "$name" 'false\tC stack overflow\t57\n'; done
out overflow_handler 'false\terror in error handling\t5\n'
out parse_tables 'false\tC stack overflow\t1\n'
has traceback 'C stack overflow'; has traceback "in method 'gsub'"
echo "lua: passed"
