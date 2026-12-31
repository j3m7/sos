#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# test.sh <compiler's directory>: the rules of Tetris (check.c) with the PC's compiler and
# library and, in the emulator ($PYTHON has the `unicorn` package), with ours at -O0 and -O2. The outputs must agree.
# Then the game itself, with keys typed by the emulator: the same end and last picture at both levels; the same with
# a calendar that isn't set.
set -euo pipefail
tcc=$(cd "${1:?usage: test.sh <compiler\'s directory>}" && pwd)
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)
app=$sos/apps/tetris
cd "$sos/sdk"
tools/libc.sh "$tcc" > /dev/null
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir "$work/root"
gcc -std=gnu11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined "-I$app" "$app/rules.c" "$app/tests/check.c" -o "$work/check" -lm
"$work/check" > "$work/pc"
one() {
    local level=$1 status=0
    tools/cc.sh "$tcc" --libc "$level" "-I$app" "$app/rules.c" "$app/tests/check.c" -o "out/tetris-check$level"
    python3 -I tools/apart.py "out/tetris-check$level" > /dev/null
    "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "out/tetris-check$level" > "$work/sos$level" || status=$?
    if diff "$work/pc" "$work/sos$level" && [ "$status" = 0 ]; then
        echo "$level: $(wc -l < "$work/pc") lines agree"
    else
        echo "$level: they differ, or it ended with $status"; return 1
    fi
    mkdir "$work/home$level"
    tools/cc.sh "$tcc" --libc "$level" -heap-size=16384 "$app/rules.c" "$app/tetris.c" -o "out/tetris$level"
    python3 -I tools/apart.py "out/tetris$level" > /dev/null
    MEM=$mem KEYS="$keys" "${PYTHON:-python3}" tools/run.py "$sos" "$work/home$level" "out/tetris$level" -s 7 > "$work/game$level" ||
        { echo "$level: the game ended with $?"; return 1; }
    local status=0
    MEM=$mem KEYS="space ctrl-c x" "${PYTHON:-python3}" tools/run.py "$sos" "$work/home$level" "out/tetris$level" -s 7 > "$work/stopped$level" || status=$?
    [ "$status" = 130 ] || { echo "$level: Ctrl-C ended it with $status"; return 1; }
    grep -q '^score ' "$work/stopped$level" || { echo "$level: Ctrl-C doesn't end it as q does"; return 1; }
    rm -rf "$work/home${level:?}" && mkdir "$work/home$level"
    NO_TIME=1 MEM=$mem KEYS="$keys" "${PYTHON:-python3}" tools/run.py "$sos" "$work/home$level" "out/tetris$level" -s 7 | diff "$work/game$level" - ||
        { echo "$level: the game needs the calendar"; return 1; }
}
mem=$((104 * 1024))      # less than a board gives it for that heap
keys="left*3 up space .1500 right*4 z space down*2 x space left space right*2 space .700 p .9000 p .100 q"
[ "$(tools/levels.sh "$tcc")" = -O2 ] || one -O0 & first=$!     # our compiler has one level
one -O2 & second=$!
failed=
wait "$first" || failed=1
wait "$second" || failed=1
[ -z "$failed" ]
[ ! -e "$work/game-O0" ] || diff "$work/game-O0" "$work/game-O2"
if ! grep -q '^score 168, 0 lines, level 1$' "$work/game-O2" || ! grep -q '^(24 frames)$' "$work/game-O2"; then
    cat "$work/game-O2"; echo "the game: another end than expected"; exit 1
fi
echo "the game: played to its end, the same at both levels"
