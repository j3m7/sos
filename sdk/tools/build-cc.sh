#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# build-cc.sh <directory>: our C compiler for this PC, a TinyCC with a generator for the RP2350's processor
# (https://github.com/j3m7/tinycc), there: thumb-tcc, its run time functions thumb-libtcc1.a, memory.a for programs without the
# C library, include/, and the sources in source/. The commit below is downloaded, about 9 MB. Not in cc's source package (apps/cc/README.md),
# which has the sources in tinycc/, nor when SOS_TINYCC names a directory with them. Nothing is installed. A build that is there
# already is made again only if something changed; a directory that is no such build is refused.
#
# Programs get their code and data apart, so that copies can share the code (docs/design/shared-code.md); -mno-fdpic makes the form
# in one part. The linker doesn't mix them, and what is made here has the default's. For comparisons SOS_CC_FORM=one makes a
# compiler, in a directory of its own, whose default is one part; libc.sh and all the rest follow it.
set -euo pipefail
commit=fc48267eb444535c2b1a2c8f5cf4737340ac7462
dir=${1:?usage: build-cc.sh <directory>}
sdk=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
from=${SOS_TINYCC:-}
[[ -n $from || ! -d $sdk/tinycc ]] || from=$sdk/tinycc
stamp=$commit
if [[ -n $from ]]; then
    from=$(cd "$from" && pwd)
    stamp=$(cd "$from" && cat ./*.[ch] ./*.def lib/*.[chS] include/*.h | sha256sum)
fi
case ${SOS_CC_FORM:-two} in
two) two=1 ;;
one) two=0 ;;
*) echo "build-cc.sh: SOS_CC_FORM is 'two' or 'one'" >&2; exit 1 ;;
esac
stamp=$two$(cat "$sdk/tools/build-cc.sh" "$sdk/start/memory.c" | sha256sum)$stamp
if [[ -e $dir ]]; then
    [[ -f $dir/sos-cc-stamp ]] || { echo "build-cc.sh: $dir is there and not a build of our compiler" >&2; exit 1; }
    [[ $(< "$dir/sos-cc-stamp") != "$stamp" ]] || exit 0
    rm -rf "$dir/source" "$dir/include"
fi
mkdir -p "$dir/include"
echo none > "$dir/sos-cc-stamp"
rm -f "$dir/thumb-tcc"                       # no other script takes an old one when this fails
cd "$dir"
if [[ -n $from ]]; then
    mkdir source
    (cd "$from" && cp -R ./*.[ch] ./*.def COPYING README* RELICENSING include lib "$OLDPWD/source/")
else
    git init -q source
    git -C source fetch -q --depth 1 https://github.com/j3m7/tinycc "$commit"
    git -C source checkout -q --detach FETCH_HEAD
    [[ $(git -C source rev-parse HEAD) == "$commit" ]]
fi
source=source
# {B} is -B's directory. `cc` on a board (apps/cc/cc.c) finds its own files there, and those of the libraries' packages in /var/include and
# /var/lib. On a PC both are in {B} (build-self.sh, pc-cc), or cc.sh names each file itself.
cat > config.h << 'H'
#define TCC_VERSION "0.9.28rc"
#define CC_NAME CC_gcc
#define CONFIG_TCC_PREDEFS 1
#define CONFIG_TCC_SEMLOCK 0
#define CONFIG_TCC_BACKTRACE 0
#define CONFIG_TCC_BCHECK 0
#define CONFIG_TCC_SYSINCLUDEPATHS "{B}/include:/var/include:{B}/lib/include"
#define CONFIG_TCC_LIBPATHS "{B}/lib:/var/lib"
#define CONFIG_TCC_CRTPREFIX "{B}/lib"
#define TCC_LIBTCC1 "thumb-libtcc1.a"
H
# The form of programs without an option: code and data apart, so that copies share the code (docs/design/shared-code.md).
echo "#define CONFIG_TCC_FDPIC $two" >> config.h
target=(-DTCC_TARGET_ARM -DTCC_ARM_VFP -DTCC_ARM_EABI -DTCC_TARGET_THUMB)
gcc -w -DC2STR "$source/conftest.c" -o c2str
./c2str "$source/include/tccdefs.h" tccdefs_.h
gcc -std=gnu11 -O2 -w "${target[@]}" -DONE_SOURCE=1 -I. "-I$source" "$source/tcc.c" -o thumb-tcc -lm
cp "$source"/include/*.h include/
objects=()
for c in "$source"/lib/{thumb*.[cS],stdatomic.c,builtin.c}; do
    o=$(basename "${c%.*}").o
    ./thumb-tcc -B. -nostdinc -Iinclude "-I$source/lib" -c "$c" -o "$o"
    objects+=("$o")
done
# Atomic operations by plain loads and stores, for programs whose data is in PSRAM: linked only by -mplain-atomics, or by name.
./thumb-tcc -B. -nostdinc -Iinclude "-I$source/lib" -DPLAIN_ATOMICS -c "$source/lib/thumb-atomic.S" -o thumb-plain-atomic.o
rm -f thumb-libtcc1.a thumb-plain-atomics.a
./thumb-tcc -ar rcs thumb-plain-atomics.a thumb-plain-atomic.o stdatomic.o
./thumb-tcc -ar rcs thumb-libtcc1.a "${objects[@]}"
# for programs without the C library
./thumb-tcc -B. -nostdinc -Iinclude -c "$sdk/start/memory.c" -o memory.o
./thumb-tcc -ar rcs memory.a memory.o
echo "$stamp" > sos-cc-stamp
