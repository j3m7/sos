#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# test-tetris.sh <compiler's directory> <SOS checkout>: the rules of Tetris (tetris/check.c) with the PC's compiler and
# library and, in the emulator ($PYTHON has the `unicorn` package), with ours at -O0 and -O2. The outputs must agree.
# Then the game itself, with keys typed by the emulator: the same end and last picture at both levels; the same with
# a calendar that isn't set; and every wrong call for the screen (tetris/hostile.c).
set -euo pipefail
tcc=$(cd "${1:?usage: test-tetris.sh <compiler\'s directory> <SOS checkout>}" && pwd)
sos=$(cd "${2:?usage: test-tetris.sh <compiler\'s directory> <SOS checkout>}" && pwd)
cd "$(dirname "${BASH_SOURCE[0]}")/.."
tools/libc.sh "$tcc" > /dev/null
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir "$work/root"
gcc -std=gnu11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined tetris/rules.c tetris/check.c -o "$work/check" -lm
"$work/check" > "$work/pc"
one() {
    local level=$1 status=0
    tools/cc.sh "$tcc" --libc "$level" tetris/rules.c tetris/check.c -o "out/tetris-check$level"
    python3 -I tools/apart.py "out/tetris-check$level" > /dev/null
    "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "out/tetris-check$level" > "$work/sos$level" || status=$?
    if diff "$work/pc" "$work/sos$level" && [ "$status" = 0 ]; then
        echo "$level: $(wc -l < "$work/pc") lines agree"
    else
        echo "$level: they differ, or it ended with $status"; return 1
    fi
    mkdir "$work/home$level"
    tools/cc.sh "$tcc" --libc "$level" tetris/rules.c tetris/tetris.c -o "out/tetris$level"
    python3 -I tools/apart.py "out/tetris$level" > /dev/null
    KEYS="$keys" "${PYTHON:-python3}" tools/run.py "$sos" "$work/home$level" "out/tetris$level" -s 7 > "$work/game$level" ||
        { echo "$level: the game ended with $?"; return 1; }
    rm -rf "$work/home${level:?}" && mkdir "$work/home$level"
    NO_TIME=1 KEYS="$keys" "${PYTHON:-python3}" tools/run.py "$sos" "$work/home$level" "out/tetris$level" -s 7 | diff "$work/game$level" - ||
        { echo "$level: the game needs the calendar"; return 1; }
    tools/cc.sh "$tcc" --libc "$level" -Istart tetris/hostile.c -o "out/hostile$level"
    KEYS=q "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "out/hostile$level" calls > "$work/hostile$level" || true
    grep -aq '^calls: ok$' "$work/hostile$level" || { echo "$level: a wrong call"; tail -n 5 "$work/hostile$level"; return 1; }
}
keys="left*3 up space .1500 right*4 z space down*2 x space left space right*2 space .700 p .9000 p .100 q"
one -O0 & first=$!
one -O2 & second=$!
failed=
wait "$first" || failed=1
wait "$second" || failed=1
[ -z "$failed" ]
diff "$work/game-O0" "$work/game-O2"
if ! grep -q '^score 168, 0 lines, level 1$' "$work/game-O0" || ! grep -q '^(24 frames)$' "$work/game-O0"; then
    cat "$work/game-O0"; echo "the game: another end than expected"; exit 1
fi
echo "the game: played to its end, the same at both levels"
