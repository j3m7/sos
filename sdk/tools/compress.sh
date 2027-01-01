#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# compress.sh <our compiler's directory>: compression for programs. After libc.sh; build-self.sh calls it. In out/
#   libz.a             for programs with their libraries in them
#   libcompress.so.1   the shared library, for a board's /var/lib. What it offers is the list compress/offers.txt
#   compress/          the headers (include), and zlib's sources as they were used (zlib)
# It is one library for all kinds of compression, as a program may use four libraries at most: others are added to it and none goes away.
# zlib is the one the firmware has (lib/zlib's commit), unchanged, without its functions for files (gzopen() and so on) and
# inflateBack(). Its sources come from SOS_ZLIB, a directory; or from zlib/ in cc's source package; or, without git, from
# lib/zlib; or from the tree of that commit that tools/deps.sh finds on this PC or fetches.
set -euo pipefail
export LC_ALL=C
tcc=$(cd "${1:?usage: compress.sh <our compiler\'s directory>}" && pwd)
from=${SOS_ZLIB:+$(cd "$SOS_ZLIB" && pwd)}
cd "$(dirname "${BASH_SOURCE[0]}")/.."
if [[ -z $from && -d zlib ]]; then
    from=$PWD/zlib
elif [[ -z $from && ! -e ../.git ]]; then      # a release's source archive
    from=$(cd ../lib/zlib && pwd)
elif [[ -z $from ]]; then
    commit=$(../tools/deps.sh pins | awk '$1 == "zlib" { print $2 }')
    from=$(../tools/deps.sh copy "$PWD/out/deps" zlib "$commit")
fi
parts=(adler32 compress crc32 deflate inffast inflate inftrees trees uncompr zutil)
rm -rf out/compress out/libz.a out/libcompress.so.1
mkdir -p out/compress/{objects,include/zlib,zlib}
cp "$from"/*.h out/compress/zlib/
for p in "${parts[@]}"; do cp "$from/$p.c" out/compress/zlib/; done
cp "$from/LICENSE" out/compress/zlib/
cp out/compress/zlib/{zlib,zconf}.h out/compress/include/zlib/
cp compress/{zlib,zconf}.h out/compress/include/

# One set of objects for both: __SOS_SHARED__ marks what is the C library's, and such an object goes into either kind of program.
cc=("$tcc/thumb-tcc" "-B$tcc" -O2 -nostdinc -Ilibc/include -Ilibc/musl/include "-I$tcc/include" -Istart -I../src)
printf '%s\n' "${parts[@]}" | xargs -P "${JOBS:-6}" -I{} "${cc[@]}" -D__SOS_SHARED__ -DZ_HAVE_UNISTD_H -c out/compress/zlib/{}.c -o out/compress/objects/{}.o
"$tcc/thumb-tcc" -ar rcs out/libz.a out/compress/objects/*.o
[ -e out/libc.so.1 ] || exit 0          # programs in one part: no shared libraries

mapfile -t names < <(sed 's/#.*//; s/ .*//; /^$/d' compress/offers.txt)
{ echo '{ global:'; printf '%s;\n' "${names[@]}"; echo 'local: *; };'; } > out/compress/names
"${cc[@]}" -c start/lib_note.c -o out/compress/note.o
"$tcc/thumb-tcc" "-B$tcc" -nostdlib -shared -Wl,-soname=libcompress.so.1 -Wl,--version-script=out/compress/names "${names[@]/#/-Wl,-u,}" \
    out/compress/note.o out/libz.a out/libc.so.1 "$tcc/thumb-plain-atomics.a" "$tcc/thumb-libtcc1.a" -o out/libcompress.so.1
chmod 644 out/libcompress.so.1
python3 tools/lib-hash.py out/libcompress.so.1
