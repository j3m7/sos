#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# both.sh <compiler's directory> <SOS checkout> <output> <arguments>: runs the compiler twice in out/root (root.sh),
# the PC's and, in the emulator, ours (out/tcc), with the same arguments, and compares the two outputs.
# MEM: the memory ours gets (6 MB). PYTHON: one with the `unicorn` package.
set -uo pipefail
tcc=$(cd "$1" && pwd); sos=$(cd "$2" && pwd); o=$3; shift 3
here=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
flags=(-Blib/tcc -ccompat -fvisibility=hidden -mcpu=cortex-m33 -mfloat-abi=softfp -mfpu=fpv5-sp-d16 -nostdlib
       -nostdinc -Iinclude -Ilib/tcc/include)
cd "$here/out/root" || exit 1
"$tcc/armv8m-tcc" -Llib/tcc "${flags[@]}" "$@" -o "$o" > "$o.pclog" 2>&1       # the same name: a program has its own in it
pc=$?
rm -f "$o.pc"; [ ! -e "$o" ] || mv "$o" "$o.pc"
MEM=${MEM:-6291456} MEM_SHOW=1 "${PYTHON:-python3}" "$here/tools/run.py" "$sos" . "$here/out/tcc" -Llib/tcc "${flags[@]}" "$@" -o "$o" > "$o.log" 2>&1
our=$?
shown=$(grep '^memory:' "$o.log" | sed 's/^memory: program [0-9]*, //')
if [ $pc = $our ] && { [ $pc != 0 ] || cmp -s "$o" "$o.pc"; }; then echo "same     $o ($shown)"
else echo "DIFFERS  $o (PC $pc, ours $our; $shown)"; exit 1; fi
