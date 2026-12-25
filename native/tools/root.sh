#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# root.sh <compiler's directory>: out/root, the files a compiler on the board needs, as they'd lie there:
# lib/tcc (its headers, the libraries), include (the C library's headers), tmp.
set -euo pipefail
tcc=$(cd "${1:?usage: root.sh <compiler\'s directory>}" && pwd)
cd "$(dirname "${BASH_SOURCE[0]}")/.."
r=out/root
rm -rf "$r"
mkdir -p "$r/lib/tcc/include" "$r/lib/tcc/fp" "$r/include" "$r/tmp"
cp -R libc/yasos/*.h libc/yasos/sys libc/include/*.h "$r/include/"
cp -R "$tcc"/include/* "$r/lib/tcc/include/"
cp out/libc.a out/libtcc1.a out/sos.o "$r/lib/tcc/"
cp "$tcc/lib/fp/libtcc1-fp-vfpv4-sp-armv8m.a" "$tcc/lib/fp/libvfpv4sp.a" "$r/lib/tcc/fp/"
cp out/libtcc1.a "$r/lib/tcc/armv8m-libtcc1.a"         # the PC's compiler asks for it by this name (both.sh)
