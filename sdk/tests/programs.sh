#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# programs.sh <compiler's directory>: every example, each file checked by apart.py.
set -euo pipefail
levels=(-O2)            # -O0 only leaves out what our compiler does for speed
tcc=$(cd "${1:?usage: programs.sh <compiler\'s directory>}" && pwd)
cd "$(dirname "${BASH_SOURCE[0]}")/.."
mkdir -p out
for c in examples/*.c tests/hostile/*.c tests/net/*.c; do
    for level in "${levels[@]}"; do
        tools/cc.sh "$tcc" "$level" "$c" -o "out/$(basename "$c" .c)$level"
    done
done
python3 -I tools/apart.py out/*-O2

# tools/run.py takes GCC's files too: those of the firmware's own tests (tests/data/native/README.md).
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
for name in hello args tables; do
    "${PYTHON:-python3}" tools/run.py .. "$work" "../tests/data/native/$name.elf" one two
done > "$work/said"
printf 'hello\none two\ngood\n' | diff - "$work/said"
echo "programs: GCC's files run too"
