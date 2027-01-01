#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# screen.sh <compiler's directory>: every wrong call for the screen (tests/screen.c), in the emulator
# ($PYTHON has the `unicorn` package).
set -euo pipefail
levels=(-O2)            # our compiler has no other: -O0 only leaves out what it does for speed
tcc=$(cd "${1:?usage: screen.sh <compiler\'s directory>}" && pwd)
cd "$(dirname "${BASH_SOURCE[0]}")/.."
tools/libc.sh "$tcc" > /dev/null
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir "$work/root"
for level in "${levels[@]}"; do
    tools/cc.sh "$tcc" --libc "$level" -Istart -I../src tests/screen.c -o "out/screen$level"
    KEYS=q "${PYTHON:-python3}" tools/run.py .. "$work/root" "out/screen$level" calls > "$work/said" || true
    grep -aq '^calls: ok$' "$work/said" || { echo "$level: a wrong call"; tail -n 5 "$work/said"; exit 1; }
    echo "$level: every wrong call refused"
done
