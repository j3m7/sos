#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# less.sh <compiler's directory>: `less` in the emulator ($PYTHON has the `unicorn` package): a file, a pipe that is slow, that
# ends, that has too much or nothing, and no terminal. The pager's own keys are tests/test_pager.c's.
set -euo pipefail
trap 'echo "less.sh: line $LINENO"' ERR
export LC_ALL=C.UTF-8
tcc=$(cd "${1:?usage: less.sh <compiler\'s directory>}" && pwd)
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)
cd "$sos/sdk"
tools/libc.sh "$tcc" > /dev/null
tools/screen-so.sh "$tcc"
mkdir -p out/base
../apps/base/build.sh "$tcc" -O2 out/base
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir -p "$work/root/dir"
run() { PYTHONUNBUFFERED=1 MEM=${ARENA:-$((400 << 10))} timeout 60 "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "${PROGRAM:-out/base/less}" "$@"; }
# keys <status> <keys> [<file>]: with a screen. piped: the same, and its input is a pipe.
keys() {
    local wanted=$1 status=0
    KEYS=$2 run "${@:3}" > "$work/out" 2>&1 || status=$?
    [ "$status" = "$wanted" ] || { echo "ended with $status, not $wanted"; cat "$work/out"; exit 1; }
}
piped() { PIPED=1 keys "$@"; }
has() { grep -qF -- "$1" "$work/out" || { echo "no '$1' in:"; cat "$work/out"; exit 1; }; }
hasnt() { ! grep -qF -- "$1" "$work/out" || { echo "there is '$1' in:"; cat "$work/out"; exit 1; }; }

# A file, larger than the pager's window; what it can't show.
seq -f 'line %g of the text' 5000 > "$work/root/t"
keys 0 "60x6 show end show / l i n e space 2 5 0 0 enter show q" t
has "line 1 of the text"
has "line 5000 of the text"
has "found on line 2500"
has " t "
: > "$work/root/empty"
keys 0 "60x6 show q" empty
keys 0 "60x6 ctrl-c" t
keys 1 "q" none
has "less: none: No such file or directory"
keys 1 "q" dir
has "less: dir: "
keys 2 "q" t t
has "usage: less <file>"
keys 2 "q"                                  # a terminal, and no file
has "usage: less <file>"

# No terminal: the text as it is, of a file and of a pipe.
run t > "$work/out"
cmp "$work/out" "$work/root/t"
run < "$work/root/t" > "$work/out"
cmp "$work/out" "$work/root/t"
run < /dev/null > "$work/out" 2>&1
has "less: no output"

# A pipe. All of it there; then one that is slow: read meanwhile, its end not known yet, and F stays at the end.
piped 0 "60x6 F ?/5000_END show q" < "$work/root/t"
has "line 5000 of the text"
# The writer waits for what `show` has printed, not for the clock.
lines() { sed -n "$1,$2p" "$work/root/t"; }
after() { for _ in $(seq 600); do ! grep -q "$1" "$work/out" || return 0; sleep 0.05; done; }
: > "$work/out"
piped 0 "60x6 ?line_1_ show F ?line_20_ ?/... show ?line_40_ show ?/45_END show q" \
    < <(lines 1 20; after "line 20 of"; lines 21 40; after "line 40 of"; lines 41 45)
has "/... FOLLOW END so far"
has "line 45 of the text"
: > "$work/out"                             # it doesn't move by itself
piped 0 "60x6 ?line_1_ show G ?END_so_far show g ?lines_1-5 show ?/45 show q" < <(lines 1 20; after "lines 1-5"; lines 21 45)
has "lines 1-5/45"
hasnt "line 21 of the text"
: > "$work/out"                             # also when it has followed
piped 0 "60x6 F ?line_20_ g ?lines_1-5/... show ?/45 show q" < <(lines 1 20; after "lines 1-5"; lines 21 45)
has "lines 1-5/45"
# Ctrl-C: no more of it, and what came stays; a second one leaves.
: > "$work/out"
piped 0 "60x6 ?line_1_ ctrl-c ?stopped show end .500 show ctrl-c" < <(lines 1 20; after "stopped"; lines 21 45; sleep 3)
has "stopped"
has "/20 END"
hasnt "line 21 of the text"
# q while it runs: at once.
piped 0 "60x6 ?line_1_ q" < <(lines 1 20; sleep 3)
# Nothing comes; and what came before it failed isn't lost (the emulator has no such pipe: tests on a board).
piped 0 "60x6 q" < /dev/null
has "less: no output"
# 256 KB are kept: a text of just that is whole, a longer one says it isn't. Found across the blocks it is kept in.
{ seq -f 'line %g of the text' 20000 | head -c 262143 || true; echo; } > "$work/max"
piped 0 "60x6 F ?/$(wc -l < "$work/max")_END show q" < "$work/max"
hasnt "cut here"
last=$(tail -n 2 "$work/max" | head -n 1)
has "$last"
cat "$work/max" <(seq 100000) > "$work/more"
piped 0 "60x6 F ?cut_here show q" < "$work/more"
has "[cut here: less takes 256 KB at most]"
at=$(head -c 16384 "$work/max" | wc -l)     # the line that two blocks share
number=$((at + 1))
piped 0 "60x6 F ?/$(wc -l < "$work/max")_END g / $(sed 's/./& /g' <<< "$number") space o f space t h e space t e x t enter ?found_on show q" < "$work/max"
has "line $number of the text"
has "found on line $number"
# Less memory than that: what fitted stays and is shown, and the text says why it ends.
mkdir -p "$work/small"
HEAP=150000 ../apps/base/build.sh "$tcc" -O2 "$work/small"
PROGRAM=$work/small/less ARENA=$((200 << 10)) piped 0 "60x6 ?line_1_ show F ?cut_here show q" < "$work/max"
has "line 1 of the text"
has "[cut here: not enough memory for the rest]"
# The pipe fails after its first 20 lines: the text says so at its end, whatever is done meanwhile.
: > "$work/out"
FAIL="3:2:5" piped 0 "60x6 ?line_1_ / z enter ?not_found show F ?cut_here show q" < <(lines 1 20; after "not found"; lines 21 45)
has "line 20 of the text"
has "[cut here: the rest couldn't be read]"
hasnt "line 21 of the text"
FAIL="3:1:5" piped 1 "q" < "$work/root/t"
has "less: what was piped in can't be read"
FAIL="3:3:5" keys 0 "60x6 end show q" t
has "read error"
# A search while more may come: it goes on by itself, through more than one step's worth of text.
seq -f 'line %g of the text' 10000 > "$work/much"
: > "$work/out"
piped 0 "60x6 F ?line_10000_ g / l i n e space 9 9 9 0 enter ?found_on show q" < <(cat "$work/much"; after "found on"; echo end)
has "found on line 9990"
# With a library from before the pager could grow (the real one, with that name changed) it is refused, and the missing name is said.
mkdir -p "$work/older"
cp out/libc.so.1 "$work/older/"
sed 's/ui_pager_grew/ui_pager_none/g' out/libscreen.so.1 > "$work/older/libscreen.so.1"
if cmp -s out/libscreen.so.1 "$work/older/libscreen.so.1"; then echo "the older library is the same"; exit 1; fi
"${PYTHON:-python3}" tools/lib-hash.py "$work/older/libscreen.so.1"
LIBS=$work/older keys 1 "q" t
has "'ui_pager_grew'"
echo "less shows files and pipes"
