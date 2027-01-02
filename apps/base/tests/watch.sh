#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# watch.sh <compiler's directory>: `watch` in the emulator ($PYTHON has the `unicorn` package), which runs the lines with this PC's
# sh. Which lines SOS runs, and with whose rights, is tests/test_shell_line.c's and tests/test_native_host.c's.
set -euo pipefail
trap 'echo "watch.sh: line $LINENO"' ERR
export LC_ALL=C.UTF-8 CLOCK=3723
tcc=$(cd "${1:?usage: watch.sh <compiler\'s directory>}" && pwd)
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)
cd "$sos/sdk"
tools/libc.sh "$tcc" > /dev/null
tools/screen-so.sh "$tcc"
mkdir -p out/base
../apps/base/build.sh "$tcc" -O2 out/base
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir -p "$work/root"
run() { PYTHONUNBUFFERED=1 MEM=$((200 << 10)) timeout -k 5 60 "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "${PROGRAM:-out/base/watch}" "$@"; }
# keys <status> <keys> <argument>...: with a screen
keys() {
    local wanted=$1 status=0
    LINES_RUN=1 KEYS=$2 run "${@:3}" > "$work/out" 2>&1 || status=$?
    [ "$status" = "$wanted" ] || { echo "ended with $status, not $wanted"; cat "$work/out"; exit 1; }
}
has() { grep -qF -- "$1" "$work/out" || { echo "no '$1' in:"; cat "$work/out"; exit 1; }; }
hasnt() { ! grep -qF -- "$1" "$work/out" || { echo "there is '$1' in:"; cat "$work/out"; exit 1; }; }
# runs <least> [<most>]: so many were started
runs() {
    local n
    n=$(grep -c '^(runs: ' "$work/out" || true)
    [[ $n -ge $1 && $n -le ${2:-$1} ]] || { echo "$n runs, not $1:"; cat "$work/out"; exit 1; }
}

# One run at once, the next when its time has come; what it shows is the last one's.
cat > "$work/root/count" <<'S'
n=$(($(cat n 2> /dev/null || echo 0) + 1)); echo $n > n; echo "run $n"; printf 'two\r\n\n\033[31mred\n'
S
keys 0 "?run_1 show q" sh count
runs 1
has "Every 2.0 s: sh count"
has "up 1:02:0"
has "(runs: sh count; keeps 1944)"
has "two"
has "?[31mred"
keys 0 "?run_2 ?run_4 show q" -n 0.5 sh count
runs 3
has "Every 0.5 s: sh count"
# Space: now. + and -, within the limits.
rm "$work/root/n"
keys 0 "60x6 ?run_1 space ?run_2 + ?60.0 show - show q" -n 60 'sh count; true'
runs 2
has "Every 60.0 s: sh count; true"
has "Every 59.5 s: sh count; true"
has "keeps 366"
keys 0 "- - ?0.5_s + ?1.0_s show q" -n 0.5 true
has "Every 1.0 s: true"

# A slow run: the keys work meanwhile, the time it takes is said, and leaving ends it.
keys 0 "?slow:_1. show ?done show q" -n 0.5 'sleep 2; echo done'
has "(slow: 1."
keys 0 ".300 q" 'sleep 50; echo nev""er'
hasnt "never"
keys 0 ".300 ctrl-c" 'sleep 50; echo nev""er'
# One that fails, and then doesn't; more than fits is ended there.
keys 0 "?(failed) show q" 'echo no; false'
has "no"
keys 0 "60x6 ?line show q" 'yes "a line"'
hasnt "(failed)"
# No memory: the last text stays, and the next run tries again.
keys 0 "?(not_enough show ?(not_enough .700 q" -n 0.5 nomem
runs 2 9
# What can't be watched ends it, said when the screen has gone.
keys 1 "" 'refused it asks a question'
has "watch: refused it asks a question: it asks a question"
PIPED=1 keys 1 "" mem < /dev/null
has "watch: mem: not in a pipe"
# The first run fills the screen, whatever its size.
SIZE=100x50 keys 0 ".200 show q" -n 60 'seq -f %099g 1 200'
has "keeps 5050"
has "$(printf '%099d' 49)"
# What ends the emulator ends the line too.
KEYS=".200" LINES_RUN=1 run 'sleep 37.25; true' > "$work/out" 2>&1 || true
if pgrep -f '^sh -c sleep 37.25' > /dev/null; then echo "the line goes on without its program"; exit 1; fi
# A new size: the run after it keeps what fits there.
keys 0 "?run space .200 100x30 .200 space .200 show q" -n 60 sh count
has "keeps 3030"

# The line from its words: each is one word for the shell again.
keys 0 ".200 q" echo 'a b' '*' "it's" '' plain/x.y '$?' 'a;b'
has "(runs: echo 'a b' '*' 'it'\\''s' '' plain/x.y '\$?' 'a;b'; keeps"
long=$(printf 'x%.0s' {1..257})
keys 0 ".200 q" "${long:1}"
keys 1 "" "$long"
has "watch: the line is too long"
keys 1 "" a "$long"
has "watch: the line is too long"
keys 1 "" "$(printf "'%.0s" {1..140})" b
has "watch: the line is too long"
keys 1 "" ' '
has "watch: nothing to run"
keys 1 "" echo $'a\tb'
has "watch: a line with a tab"
runs 0
# 100 letters of 2 bytes each and an apostrophe: short enough.
keys 0 ".200 q" echo "$(printf 'é%.0s' {1..100})'"
runs 1
keys 2 ""
has "usage: watch [-n <seconds>] <command line>"
keys 2 "" -n 2
for n in 0 .5 0.4 60.1 61 1.55 1. x 1x -1 429496731 429496730.1 99999999999 ''; do keys 1 "" -n "$n" mem; has "watch: -n takes 0.5 to 60"; done
for n in 0.5 60 60.0 1.50; do keys 0 ".100 q" -n "$n" true; done
# No screen.
if run mem > "$work/out" 2>&1; then echo "without a screen: no error"; exit 1; fi
has "watch: it draws the whole screen"
# Without the mark SOS runs nothing.
python3 -I - out/base/watch "$work/unmarked" <<'P'
import sys
b = bytearray(open(sys.argv[1], "rb").read())
b[b.index(b"\1\0\0\0SOS\0") + 19] = 0
open(sys.argv[2], "wb").write(b)
P
PROGRAM=$work/unmarked keys 1 "" mem
has "watch: mem: "
runs 0
echo "watch: right"
