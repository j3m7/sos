#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# piped.sh <compiler's directory>: a program that reads a pipe with its full screen open (tests/piped.c), in the emulator
# ($PYTHON has the `unicorn` package).
set -euo pipefail
tcc=$(cd "${1:?usage: piped.sh <compiler\'s directory>}" && pwd)
cd "$(dirname "${BASH_SOURCE[0]}")/.."
tools/libc.sh "$tcc" > /dev/null
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir "$work/root"
tools/cc.sh "$tcc" --libc -O2 -Istart -I../src tests/piped.c -o out/piped
run() { timeout 60 "${PYTHON:-python3}" tools/run.py .. "$work/root" out/piped "$@"; }

run write 50000 > "$work/bytes"
[[ $(wc -c < "$work/bytes") == 50000 ]] || { echo "the writer's bytes"; exit 1; }
# <keys> <the line it must end with>: the bytes come from a file, or slowly.
view() {
    PIPED=1 KEYS=$1 run view > "$work/said" 2>&1 || true
    grep -aqxF "$2" "$work/said" || { echo "not: $2"; tail -n 5 "$work/said"; exit 1; }
}
view "?end_50000 x q" "view: end 50000 bytes, 0 wrong, 2 keys" < "$work/bytes"
view "q" "view: end 0 bytes, 0 wrong, 1 keys" < /dev/null
view "?reads_1000 h ?holds_1000 g ?end_2000 q" "view: end 2000 bytes, 0 wrong, 3 keys" \
    < <(head -c 1000 "$work/bytes"; sleep 3; tail -c +1001 "$work/bytes" | head -c 1000)
KEYS=q run view < "$work/bytes" > "$work/said" 2>&1 && { echo "a wait for a pipe that isn't there"; exit 1; } || true
echo "reads its pipe with the screen open"
