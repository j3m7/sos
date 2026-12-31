#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# build-self.sh <compiler's directory>: out/tcc, the compiler itself as a program for SOS, and out/cc, the one to use. It is compiled by the
# PC's copy (<compiler's directory>, from build-tcc.sh), with our C library (libc.sh) and libc/tcc/ for what only
# the compiler asks for. JOBS: how many files at once (6).
set -euo pipefail
tcc=$(cd "${1:?usage: build-self.sh <compiler\'s directory>}" && pwd)
here=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
out=$here/out/self
mkdir -p "$out"
rm -f "$out"/*.o
# Its libraries, where it finds them, as cc does on a board: without them the compiler makes other code, and says
# nothing; -nostdlib changes it too. The PC's asks for libtcc1.a by this name.
mkdir -p "$out/lib/fp"
cp "$here/out/libtcc1.a" "$out/lib/armv8m-libtcc1.a"
cp "$tcc/lib/fp/libtcc1-fp-vfpv4-sp-armv8m.a" "$tcc/lib/fp/libvfpv4sp.a" "$out/lib/fp/"
flags=("-B$tcc/lib" "-L$out/lib" -ccompat -O2 -fvisibility=hidden -mcpu=cortex-m33 -mfloat-abi=softfp -mfpu=fpv5-sp-d16
       -nostdlib -nostdinc "-I$here/libc/include" "-I$here/libc/musl/include" "-I$tcc/include" -DCONFIG_TCC_SEMLOCK=0 -DCONFIG_TCC_STATIC
       -DCONFIG_TCC_BCHECK=0 -DCONFIG_TCC_BACKTRACE=0 -DLIBTCCAPI=)
# The compiler's own Makefile knows its files and their options: its lines for a build from nothing, with the
# PC compiler's options taken out. Its sources in a copy, with one change: it folds sin(1) and the like with the
# library's functions, and ours has only those of libc/math_small.c yet. The rest stay calls.
rm -rf "$out/src"
mkdir "$out/src"
(cd "$tcc" && tar cf - --exclude=armv8m-source --exclude='*.o' --exclude='*.a' --exclude=tests --exclude=.git .) | tar xf - -C "$out/src"
cd "$out/src"
sed -i -E '/^  X\((fabs|copysign|trunc|floor|ceil|round)f?, /!{/^  X\([a-z0-9]+, [12], [DF]\) \\$/d}
           s/^  X\(copysignf, 2, F\)$/  X(copysignf, 2, F)/' source/frontend/gen/op/fold_math.c
# On an ARM it takes itself for a compiler that can also run what it made (-run), with another system's calls.
sed -i 's/^#elif defined __arm__ && defined TCC_TARGET_ARM && !defined TCC_IS_NATIVE$/#elif 0/' source/include/tcc.h
# Their licence asks for a notice in a file that was changed.
sed -i '1i /* Changed for SOS on 2026-12-25, by sdk/tools/build-self.sh: only the functions that its C library has are folded. */' \
    source/frontend/gen/op/fold_math.c
sed -i '1i /* Changed for SOS on 2026-12-25, by sdk/tools/build-self.sh: never a compiler that runs what it made (-run). */' \
    source/include/tcc.h
make -n -B armv8m-tcc T=armv8m 2>/dev/null | tr ';' '\n' | grep -E '(^| )gcc .*-c .*-o [^ ]*\.o|(^| )gcc -o [^ ]*\.o -c ' | grep -E ' -c ([^ ]*source/|arm-thumb)' > "$out/lines" || true
[ -s "$out/lines" ] || { echo "no compile lines from its Makefile"; exit 1; }
n=0
while read -r line; do
    n=$((n + 1))
    line=$(sed -E 's/^.*gcc //; s/-o [^ ]*\.o( |$)//; s/ -DTCC_GITHASH=[^ ]* [^ ]*//; s/ -(Werror|W[a-z-]+|O2|std=c11)( |$)/ /g; s/ -(Werror|W[a-z-]+|O2|std=c11)( |$)/ /g; s,-c ([^ ]*/)?arm-thumb-asm\.c,-c source/backend/arch/arm/thumb/arm-thumb-asm.c,; s/ -DCONFIG_TCC_(DEBUG|CROSSPREFIX=[^ ]*|BCHECK_CROSS=1)//g' <<< "$line")
    line=$(sed -E 's, -I\./, -I,g' <<< "$line")   # both are there; a file's name in the program has it, as on a board
    line=${line//"$out/src/"/}               # its messages name its files: not by where this PC has them
    printf '%s %s\n' "$out/$(printf %03d $n).o" "$line"
done < "$out/lines" > "$out/jobs"
one() {
    local o=$1; shift
    eval "\"$TCC\"/armv8m-tcc $FLAGS -o $o $*" > "$o.log" 2>&1 || { echo "FAILED: ${*: -1} ($o.log)"; return 1; }
}
export -f one
TCC=$tcc FLAGS=$(printf '%q ' "${flags[@]}")
export TCC FLAGS
nice xargs -P "${JOBS:-6}" -d '\n' -I{} bash -c 'one {}' < "$out/jobs" || true
"$here/tools/cc.sh" "$tcc" --libc -o "$out/../tcc" "$out"/*.o
# `cc`: the same with apps/cc/cc.c in front of its main(), without which it would need a dozen options in every command.
mkdir -p "$out/cc"
one "$out/cc/cc.o" -c "$here/../apps/cc/cc.c"
tccmain=$(grep -m1 ' [^ ]*driver/tcc\.c' "$out/jobs")
one "$out/cc/tcc.o" "${tccmain#* }" -Dmain=compiler_main
"$here/tools/cc.sh" "$tcc" --libc -Wl,--gc-sections -heap-size=2097152 -o "$out/../cc" "$out/cc/cc.o" "$out/cc/tcc.o" "$out"/00[2-9].o "$out"/0[1-9]?.o
ls -l "$here/out/tcc" "$here/out/cc"
