#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# programs.sh <compiler's directory>: every example at -O0 and -O2, each file checked by apart.py.
set -euo pipefail
tcc=$(cd "${1:?usage: programs.sh <compiler\'s directory>}" && pwd)
cd "$(dirname "${BASH_SOURCE[0]}")/.."
mkdir -p out
for c in examples/*.c tests/hostile/*.c tests/net/*.c; do
    for level in -O0 -O2; do
        tools/cc.sh "$tcc" "$level" "$c" -o "out/$(basename "$c" .c)$level"
    done
done
python3 -I tools/apart.py out/*-O[02]
