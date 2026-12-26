#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# self-ref.sh <compiler's directory>: what a board needs to compile the compiler (self-board.py), and what must come
# out. Builds the compiler (out/tcc) and compiles its sources with the PC's, with self.sh's options and paths. Then
# out/board: only the files those compiles read, and each one's arguments in a file (args/NNN: a line of the board's
# shell has 256 bytes). The PC's compiler makes everything once more there, from those files, and must get the same.
# out/self/want has the checksums. JOBS (8) at once.
# Then the same with ../self/Makefile, which has one list of options for all: GNU make and the PC's compiler run it in
# out/board, and must get the same files again. out/self/want.make has their names there.
set -euo pipefail
tcc=$(cd "${1:?usage: self-ref.sh <compiler\'s directory>}" && pwd)
cd "$(dirname "${BASH_SOURCE[0]}")/.."
one() {                                     # <name> <arguments>, in out/root; what it reads goes into deps/
    local o rest
    read -r o rest <<< "$1"
    # shellcheck disable=SC2086 # words
    "$tcc/armv8m-tcc" $rest -o "tmp/$o" > "tmp/$o.log" 2>&1 || { echo "FAILED: $o"; tail -3 "tmp/$o.log"; return 1; }
    tr ' ' '\n' <<< "$rest -o tmp/$o" | grep . > "args/${o%.o}"
    [[ $o != *.o ]] || "$tcc/armv8m-tcc" "@args/${o%.o}" -MD -MF "deps/$o" > /dev/null 2>&1
}
again() {                                   # <name>, in out/board
    "$tcc/armv8m-tcc" "@args/$1" > /dev/null 2>&1 || { echo "FAILED from its list: $1"; return 1; }
}
export -f one again
export tcc
tools/libc.sh "$tcc" > /dev/null
tools/build-self.sh "$tcc"
tools/root.sh "$tcc"
mkdir out/root/self out/root/args out/root/deps
cp ../apps/cc/examples/hello.c out/root/
(cd out/self/src && tar cf - --exclude=lib --exclude=win32 --exclude=docs .) | tar xf - -C out/root/self
flags="-Llib/tcc -Blib/tcc -ccompat -fvisibility=hidden -mcpu=cortex-m33 -mfloat-abi=softfp -mfpu=fpv5-sp-d16 -nostdlib"
flags+=" -nostdinc -Iinclude -Ilib/tcc/include"
self="-O2 -DCONFIG_TCC_SEMLOCK=0 -DCONFIG_TCC_STATIC -DCONFIG_TCC_BCHECK=0 -DCONFIG_TCC_BACKTRACE=0 -DLIBTCCAPI="
while read -r line; do                      # as in self.sh
    rest=$(sed -E 's, -I\./, -Iself/,g; s, -Isource/, -Iself/source/,g; s, -I\.( |$), -Iself ,g; s, -I/[^ ]*/out/self/src/?, -Iself/,g
                   s,-c (/[^ ]*/out/self/src/)?source/,-c self/source/,; s/ -DTCC_GITHASH=[^ ]*//' <<< "${line#* }")
    echo "$(basename "${line%% *}") $flags $rest $self"
done < out/self/jobs > out/self/jobs.board
cd out/root
xargs -d '\n' -P "${JOBS:-8}" -I{} nice bash -c 'one "$1"' _ {} < ../self/jobs.board
libs="lib/tcc/libc.a lib/tcc/libtcc1.a lib/tcc/fp/libtcc1-fp-vfpv4-sp-armv8m.a"
one "tcc $flags -Wl,--gc-sections lib/tcc/sos.o $(echo tmp/[0-9][0-9][0-9].o) $libs"
one "hello $flags lib/tcc/sos.o hello.c $libs"
(cd tmp && sha256sum [0-9][0-9][0-9].o tcc hello) > ../self/want
# The libraries too: without its own one the compiler makes other code, and says nothing.
{ sed 's/^[^:]*: *//; s/\\$//' deps/*.o | tr ' ' '\n' | grep -v '^$' | sed 's/:$//' |
      xargs -d '\n' realpath -m --relative-to=.
  find args lib/tcc -maxdepth 2 -type f -not -name '*.h'; echo hello.c; echo include/stdio.h; } | sort -u > ../self/need
rm -rf ../board
mkdir -p ../board/tmp
tar cf - -T ../self/need | tar xf - -C ../board
cd ../board
(cd args && printf '%s\n' [0-9]*) | xargs -P "${JOBS:-8}" -I{} nice bash -c 'again {}'
again tcc
again hello
(cd tmp && sha256sum --quiet -c ../../self/want)
cp ../../self/{Makefile,compile.opts,link.opts} .
mkdir -p new
{ sed -E 's,^([0-9]+\.o) .* -c ([^ ]*)\.c( .*)?$,\1 \2.o,' ../self/jobs.board; echo tcc new/tcc; } | sort > ../self/names
sort -k2 ../self/want | join -1 2 -2 1 - ../self/names | awk '{print $2 "  " $3}' > ../self/want.make
nice make -r -s -j "${JOBS:-8}" CC="$tcc/armv8m-tcc" > ../self/make.log 2>&1 || { tail -5 ../self/make.log; exit 1; }
sha256sum --quiet -c ../self/want.make
[ "$(find self -name '*.o' | wc -l)" = "$(grep -c '\.o$' ../self/want.make)" ] || { echo "the Makefile's files aren't all"; exit 1; }
find self -name '*.o' -delete
rm new/tcc
# A command SOS's shell wouldn't take: 256 bytes, 32 words.
make -r -n | awk 'length > 255 || NF > 32 {print "too long for the board: " $0; bad = 1} END {exit bad}'
printf '%s\n' Makefile compile.opts link.opts >> ../self/need
echo "$(wc -l < ../self/want.make) files the same with the Makefile"
echo "$(wc -l < ../self/want) files the same from the $(wc -l < ../self/need) files for the board"
