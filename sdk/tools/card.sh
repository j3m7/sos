#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# card.sh <compiler's directory>: out/card, what goes on a board's card for `cc` to work there: var/bin/cc, and in
# var/cc its libraries (lib), the headers (include, lib/include) and a few programs to try (examples). Beside them
# what has to go with programs made here (LICENCES.md): out/card/licences, and the compiler's sources, out/card/tinycc.
set -euo pipefail
tcc=$(cd "${1:?usage: card.sh <compiler\'s directory>}" && pwd)
cd "$(dirname "${BASH_SOURCE[0]}")/.."
c=out/card/var/cc
rm -rf out/card
mkdir -p out/card/var/bin "$c/lib/include" "$c/lib/fp" "$c/include" "$c/examples"
cp out/cc out/card/var/bin/cc
cp -R libc/yasos/*.h libc/yasos/sys libc/include/*.h "$c/include/"
cp -R "$tcc"/include/* "$c/lib/include/"
cp out/libc.a out/libtcc1.a out/sos.o "$c/lib/"
cp "$tcc/lib/fp/libtcc1-fp-vfpv4-sp-armv8m.a" "$tcc/lib/fp/libvfpv4sp.a" "$c/lib/fp/"
cp ../apps/cc/examples/*.c "$c/examples/"
l=out/card/licences
mkdir "$l" out/card/tinycc
cp LICENCES.md ../LICENSE "$l/"
cp libc/musl/COPYRIGHT "$l/COPYRIGHT.musl"
cp libc/yasos/README "$l/LICENCE.neatlibc"
sed '/^\/\//!Q' libc/yasos/assert.h > "$l/LICENCE.yasos_libc"
cp "$tcc/COPYING" "$l/LICENCE.tinycc"
cp "$l"/* "$c/"
# As the patches left them, without its tests and what is for its authors' tools.
(cd "$tcc" && git ls-files -z -- . ':!tests' ':!docs' ':!metrics' ':!.*' ':!*.md' ':!Dockerfile' | tar cf - --null -T -) | tar xf - -C out/card/tinycc
