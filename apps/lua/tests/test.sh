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
umask 022
"$sos/apps/lua/build.sh" "$tcc" -O2 "$work"
export MEM=1568768              # its heap, stack and data, and its code, which on a board lies elsewhere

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
run strings 0 strings.lua 750
for job in words whole records; do run "job_$job" 0 typical.lua "$job"; done    # in the heap as it is

# The places of `require`. app/main.lua says where `one`, `two` and `three` came from.
places() {                      # <name>: its directory, with the modules that lie in more than one place
    local d=$work/$1 at
    mkdir -p "$d/app" "$d/home/ann/lib" "$d/root/lib" "$d/var/lua/lib"
    echo 'local one, file = require "one" print(one, (require "two"), (require "three"), file)' > "$d/app/main.lua"
    for at in app home/ann/lib root/lib var/lua/lib; do echo "return '$at'" > "$d/$at/three.lua"; done
    rm "$d/app/three.lua"
    for at in app home/ann/lib root/lib; do echo "return '$at'" > "$d/$at/one.lua"; done
    echo 'return "app"' > "$d/app/two.lua"
    echo 'return "here"' > "$d/one.lua"
}
path='print((package.path:gsub("/var/lua/lib.*", "...")))'
for name in user path_e path_stdin path_odd root_ok root_sticky root_file root_dir root_above root_owner root_card root_loads user_file script_file script_order script_dir script_owner script_card script_module script_dash dash_file root_dir_owner root_dir_later root_empty script_both script_long script_nobody script_E; do places "$name"; done
mkdir "$work/path_odd/a;b"
echo "$path" > "$work/path_odd/a;b/p.lua"
export RUN_HOME=/home/ann
run user 0 app/main.lua
run path_e 0 -e "$path"
input=$path run path_stdin 0 -
run path_odd 0 'a;b/p.lua'
echo "$path" > "$work/dash_file/-"            # a script of that name, which only `--` says
run dash_file 0 -- -
chmod 666 "$work/user_file/app/one.lua" "$work/user_file/app/main.lua"
run user_file 0 app/main.lua
run script_E 0 -E app/main.lua
RUN_HOME='' run no_home 0 -e "$path"
export RUN_HOME=/root RUN_USER=root OWNER=0
run root_ok 0 app/main.lua
chmod 1777 "$work/root_sticky/app"
run root_sticky 0 app/main.lua
chmod 666 "$work/root_file/app/one.lua"
run root_file 1 app/main.lua
chmod 775 "$work/root_dir/root/lib"
run root_dir 1 -l one
chmod 777 "$work/root_above/root"
run root_above 1 -l one
OWNER=1001 run root_owner 1 -l one
THEIRS=root/lib run root_dir_owner 1 -l one        # root's own file, in another user's directory
FAIL=1:1:do DO='touch new' THEIRS=root/lib run root_dir_later 1 -l one       # also after somebody did something else
chmod 666 "$work/root_empty/root/lib/one.lua"
RUN_USER='' run root_empty 1 -l one
echo 'return 1' > "$work/root_loads/mine.lua"
chmod 666 "$work/root_loads/mine.lua"        # the working directory, and a module on the command line
run root_loads 1 -l mine -e 'print(1)'
RUN_HOME='' run root_card 1 -l three
# The script itself, before anything else on the line runs.
chmod 666 "$work/script_file/app/main.lua" "$work/script_order/app/main.lua"
run script_file 1 app/main.lua
run script_order 1 -e 'print("-e ran")' app/main.lua
chmod 775 "$work/script_dir/app"
run script_dir 1 app/main.lua
OWNER=1001 run script_owner 1 app/main.lua
chmod 666 "$work/script_both/app/main.lua"
THEIRS=app run script_both 1 app/main.lua         # a chmod of the file alone wouldn't do
RUN_HOME='' run script_card 1 app/main.lua
RUN_HOME='' RUN_USER=nobody run script_nobody 1 app/main.lua
long=$(printf '%0120d/%0120d/%016d.lua' 1 2 3)    # over 255 bytes: nobody can say whose it is
mkdir -p "$work/script_long/${long%/*}"
echo 'print("ran")' > "$work/script_long/$long"
run script_long 1 -e 'print("-e ran")' "$long"
run script_empty 1 -e 'print("-e ran")' ''
run script_none 1 -e 'print("-e ran")' none.lua
mkdir -p "$work/script_folder/open"
chmod 1777 "$work/script_folder/open"               # as /tmp: a directory is no script, whoever can write there
run script_folder 1 -e 'print("-e ran")' open
input='print("piped")' run root_stdin 0 -
chmod 666 "$work/script_module/app/one.lua"
run script_module 1 -l app/one app/main.lua
echo 'print("ran")' > "$work/script_dash/-"
chmod 666 "$work/script_dash/-"
run script_dash 1 -- -
RUN_HOME='' RUN_USER=nobody run root_nobody 1 -l there
run root_none 0 -e 'print(select(2, pcall(require, "no.such")))  package.path = nil print(select(2, pcall(require, "x")))'
unset RUN_HOME RUN_USER OWNER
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
out strings 'ok\n'
has job_words 'true'; has job_whole 'true	LINE 1 HAS'; has job_records 'true	1000,name1000,370.0,0,'
out user 'app\tapp\thome/ann/lib\t/app/one.lua\n'
out user_file 'app\tapp\thome/ann/lib\t/app/one.lua\n'
out script_E 'app\tapp\thome/ann/lib\t/app/one.lua\n'
for name in path_e path_stdin path_odd; do out "$name" '/home/ann/lib/?.lua;/home/ann/lib/?/init.lua;...\n'; done
out dash_file '/?.lua;/?/init.lua;/home/ann/lib/?.lua;/home/ann/lib/?/init.lua;...\n'
out no_home '...\n'
for name in root_ok root_sticky; do out "$name" 'app\tapp\troot/lib\t/app/one.lua\n'; done
refused() { has "$1" "cannot read '$2': it $3: root's scripts don't load it"; }
not_run() { printf '%s\n' "lua: cannot read 'app/main.lua': it $2: root's lua doesn't run it$3" | cmp -s - "$work/$1.err" || bad "$1" "other words"; out "$1" ''; }
refused root_file /app/one.lua "isn't root's, or group or others can write it"
refused root_owner /root/lib/one.lua "isn't root's, or group or others can write it"
refused root_dir /root/lib/one.lua "is in a directory that isn't root's alone"
refused root_dir_owner /root/lib/one.lua "is in a directory that isn't root's alone"
refused root_dir_later /root/lib/one.lua "is in a directory that isn't root's alone"; has root_dir_later 'theirs: new root/lib'
refused root_empty /root/lib/one.lua "isn't root's, or group or others can write it"
refused root_above /root/lib/one.lua "is below a directory that isn't root's alone"
refused root_loads ./mine.lua "isn't root's, or group or others can write it"
for name in script_file script_order; do not_run "$name" "isn't root's, or group or others can write it" ". First 'chown root' and 'chmod go-w' it"; done
not_run script_dir "is in a directory that isn't root's alone" ". First copy it to /root"
not_run script_owner "isn't root's, or group or others can write it" ". First copy it to /root"
has script_both "isn't root's, or group or others can write it: root's lua doesn't run it. First copy it to /root"; out script_both ''
for name in script_card script_nobody; do not_run "$name" "is on a card that isn't adopted, or root has no /root" ""; done
has script_long "it can't be looked at: root's lua doesn't run it"; out script_long ''
has script_empty 'lua: cannot open : No such file'; out script_empty ''
has script_dash "cannot read '-': it isn't root's, or group or others can write it: root's lua doesn't run it"; out script_dash ''
has script_none 'lua: cannot open none.lua: No such file'; out script_none ''
has script_folder 'lua: cannot open open: Is a directory'; out script_folder ''
out root_stdin 'piped\n'
refused script_module ./app/one.lua "isn't root's, or group or others can write it"; out script_module ''
refused root_card /var/lua/lib/three.lua "is on a card that isn't adopted, or root has no /root"
refused root_nobody /var/lua/lib/there.lua "is on a card that isn't adopted, or root has no /root"
has root_none "no file '/root/lib/no/such.lua'"; has root_none "'package.path' must be a string"
echo "lua: passed"
