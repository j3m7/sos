#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# card-source.sh <compiler's directory>: out/card/board, the directory in cc's source package from which a board makes the
# package cc itself: `pkg build` (apps/cc/README.md). After build-self.sh and card.sh. In it
#   PKG.in, Makefile, compile.opts, link.opts   made here, from apps/cc/PKG.in and self/
#   cc.c, source/, config.h, tcc*.h             the front end, and those of the compiler's files that are read
#   lib, include, examples, the licences        as in the package (card.sh): the libraries aren't compiled there
set -euo pipefail
export LC_ALL=C
tcc=$(cd "${1:?usage: card-source.sh <compiler\'s directory>}" && pwd)
cd "$(dirname "${BASH_SOURCE[0]}")/.."
b=out/card/board
rm -rf "$b"
mkdir -p "$b"
cp -R out/card/var/cc/. "$b/"
cp ../apps/cc/cc.c "$b/"
cp -R out/self/src/source out/self/src/{config,tccdecls_,tccdefs_,tccdefs_table_,tcckw_index_}.h "$b/"   # as build-self.sh compiles them

# The options that cc adds by itself (cc.c) are the first ones of self/compile.opts, up to its headers' directory.
sed '1,/^-Ilib\/tcc\/include$/d; s,^-Iself/*$,-I.,; s,^-Iself/,-I,' self/compile.opts > "$b/compile.opts"
{ echo cc.o; sed -n 's,^self/\(.*\.o\)$,\1,p' self/link.opts; } > "$b/link.opts"
[ "$(wc -l < "$b/link.opts")" = "$(($(wc -l < out/self/jobs) + 1))" ] || { echo "self/link.opts hasn't the compiler's files"; exit 1; }

{
    cat << 'END'
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# The C compiler, made on a board by the one that is installed, of the same version: README.md, one directory up. Nearly
# two hours; what is made already isn't made again. Made by sdk/tools/card-source.sh.
#
# The largest files need 7 MB, more than cc asks for itself, and `native` wants the program's path. For a cc in your own
# bin:  make CC="native -m 7600K /home/<you>/bin/cc" cc
CC = native -m 7600K /var/bin/cc

END
    printf 'OBJS = %s\n' \\
    sed 's/^/  /; $!s/$/ \\/' "$b/link.opts"
    cat << 'END'

cc: $(OBJS) link.opts
	$(CC) -Wl,--gc-sections -heap-size=2097152 @link.opts -o $@

cc.o: cc.c
	$(CC) -O2 -c $< -o $@

source/driver/tcc.o: source/driver/tcc.c compile.opts
	$(CC) @compile.opts -Dmain=compiler_main -c $< -o $@

%.o: %.c compile.opts
	$(CC) @compile.opts -c $< -o $@
END
} > "$b/Makefile"

# Only the files that are read: a card takes its time over 1,200.
rm -rf out/self/m
mkdir out/self/m
export tcc
reads() {                                   # <object>: the files its source reads, as a rule of make's
    "$tcc/armv8m-tcc" -ccompat -nostdlib -nostdinc -Iinclude -Ilib/include -mcpu=cortex-m33 -mfloat-abi=softfp \
        -mfpu=fpv5-sp-d16 @compile.opts -M "${1%.o}.c" > "../../self/m/${1//\//_}"
}
export -f reads
(cd "$b" && xargs -P "${JOBS:-6}" -I{} bash -c 'reads {}' < link.opts)
sed 's/\\$//' out/self/m/* | tr -s ' ' '\n' | grep -E '\.(c|h|def)$' | (cd "$b" && xargs realpath -m --relative-to=.) | sort -u > out/self/read
[ -s out/self/read ]
(cd "$b" && find source tcc*.h config.h -type f) | sort | comm -23 - out/self/read | (cd "$b" && xargs rm)
find "$b/source" -type d -empty -delete

# Its package has the same files as the one made on a computer: all of out/card/var/cc.
{
    grep -E '^(name|version|about|needs|board|bin): ' ../apps/cc/PKG.in
    echo "files: $(cd out/card/var/cc && find . -type f | sed -E 's,^\./,,; s,^(.*/).*,\1*,' | sort -u | xargs)"
} > "$b/PKG.in"
echo "$(find "$b" -type f | wc -l) files, $(du -sh "$b" | cut -f1): $b"
