#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# self.sh <our compiler's directory> [<test_pkg_cmd>]: `cc`, the compiler as a program for SOS, in the emulator (tools/run.py; $PYTHON
# has the `unicorn` package): it compiles, links, says errors and keeps no half files; it finds its files in each place where
# they may be; and it makes itself from the directory for a board, the same byte for byte. The source package has all that its
# own build needs. With test_pkg_cmd, the board's `pkg` packs that directory, and PKG is pack.py's.
set -euo pipefail
export LC_ALL=C.UTF-8
tcc=$(cd "${1:?usage: self.sh <our compiler\'s directory> [<test_pkg_cmd>]}" && pwd)
pkg=${2:+$(realpath "$2")}
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
sdk=$sos/sdk
"$sdk/tools/libc.sh" "$tcc" > /dev/null
"$sdk/tools/build-self.sh" "$tcc" > /dev/null
card=$sdk/out/card
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir -p "$work/root/var" "$work/root/w"
mkdir "$work/root/var/lib"
[ ! -e "$card/var/lib" ] || cp "$card"/var/lib/* "$work/root/var/lib/"
cp -R "$card/var/cc" "$work/root/var/"
mkdir "$work/root/var/include"                # as the packages libc and libcompress put them there
cp -R "$card"/include/{libc,libcompress}/* "$work/root/var/include/"
export LIBS=$work/root/var/lib              # where the emulator has the card's /var/lib
cd "$work/root"
# <heap wanted at most> <arguments>: the board's cc
cc() { MEM=$1 "${PYTHON:-python3}" "$sdk/tools/run.py" "$sos" . "${CC:-$sdk/out/cc}" "${@:2}"; }
fail() { echo "self: $*" >&2; exit 1; }
says_hello() { "${PYTHON:-python3}" "$sdk/tools/run.py" "$sos" . "$1" > said || true; grep -qi hello said || fail "$2: $(cat said)"; }
small=4194304

cp "$card/board/examples/hello.c" w/
cc $small w/hello.c -o w/hello
"${PYTHON:-python3}" "$sdk/tools/run.py" "$sos" . w/hello > said || true
grep -qi hello said || fail "hello says $(cat said)"
cc $small -c w/hello.c -o w/hello.o
cc $small w/hello.o -o w/hello2
cmp w/hello w/hello2
printf 'int twice(int x) { return 2 * x; }\n' > w/two.c
printf '#include <stdio.h>\nint twice(int);\nint main(void) { printf("%%d\\n", twice(21)); return 0; }\n' > w/main.c
cc $small -c w/two.c -o w/two.o
cc $small -ar rcs w/two.a w/two.o
for with in w/two.c w/two.o w/two.a; do
    cc $small w/main.c $with -o w/main
    [ "$("${PYTHON:-python3}" "$sdk/tools/run.py" "$sos" . w/main)" = 42 ] || fail "with $with"
done
printf 'int main(void) {\n    int a = 1;\n    return b;\n}\n' > w/bad.c
status=0
cc $small w/bad.c -o w/bad > said 2>&1 || status=$?
[ "$status" = 1 ] || fail "an error's exit status: $status"
grep -q 'bad.c:3: error' said || fail "an error's message: $(cat said)"
[ ! -e w/bad ] || fail "a program in spite of an error"
cc $small -v > said || fail "-v: exit status $?"
grep -q version said || fail "-v: $(cat said)"
# A cc in two parts has a library of that form: a program in one part is refused before anything is made; an object file isn't.
if [ "$(od -An -tu1 -j7 -N1 "$sdk/out/cc" | tr -d ' ')" = 65 ]; then
    for o in -mno-fdpic "-static -mno-fdpic"; do
        status=0
        # shellcheck disable=SC2086
        cc $small $o w/hello.c -o w/one 2> said || status=$?
        if [ "$status" != 1 ] || ! grep -q 'the C library here is only for' said || [ -e w/one ]; then fail "$o: $status, $(cat said)"; fi
    done
    cc $small -static w/hello.c -o w/with_library
    mv var/lib w/lib
    says_hello w/with_library "-static, and no /var/lib"
    mv w/lib var/lib
    cc $small -static -c w/hello.c -o w/one.o
    cmp w/one.o w/hello.o
    cc $small -mno-fdpic -c w/hello.c -o w/one.o
    [ "$(od -An -tu1 -j7 -N1 w/one.o | tr -d ' ')" = 0 ] || fail "-mno-fdpic -c makes the other form"
    cc $small -mno-fdpic -mfdpic w/hello.c -o w/last
    cmp w/hello w/last
fi
cc $small -private-code w/hello.c -o w/marked
[ "$("$sdk/tests/marked.sh" w/hello w/marked | tr '\n' ' ')" = "open private " ] || fail "-private-code: the loader doesn't find the mark"
"${PYTHON:-python3}" "$sdk/tools/run.py" "$sos" . w/marked > said || true
grep -qi hello said || fail "a program with -private-code: $(cat said)"
echo "cc: compiles, links and says errors"

# What is for this board only can be turned off, and the last of two options counts. In the emulator strex never stores, as in PSRAM.
printf '#include <stdatomic.h>\n#include <stdio.h>\n#include <stdlib.h>\nint main(int n, char **v) { static atomic_int a; volatile double x = n; atomic_fetch_add(&a, 41 + n); printf("%%d %%.17g %%.17g\\n", a, x / 3 * 7 + 0.1, strtod("1.7e5", 0)); return 0; }\n' > w/special.c
for o in "" -static; do
    cc $small $o w/special.c -o w/special
    DCP=1 "${PYTHON:-python3}" "$sdk/tools/run.py" "$sos" . w/special > said 2> used
    if ! grep -q '^42 2.43333' said || ! grep -q '^[1-9][0-9]* instructions for the coprocessor$' used; then fail "atomics and doubles $o: $(cat said used)"; fi
    python3 -I "$sdk/tools/apart.py" w/special || fail "apart.py refuses it, $o"
    cc $small $o -mno-dcp w/special.c -o w/without
    DCP=1 "${PYTHON:-python3}" "$sdk/tools/run.py" "$sos" . w/without > said2 2> used
    if ! cmp said said2 || ! grep -qx '0 instructions for the coprocessor' used; then fail "-mno-dcp $o: $(cat said2 used)"; fi
    cc $small $o -mno-plain-atomics w/special.c -o w/real
    if python3 -I "$sdk/tools/apart.py" -only-strex w/real > said; then fail "-mno-plain-atomics $o: no strex in it"; fi
    cc $small $o -mno-dcp -mdcp -mno-plain-atomics -mplain-atomics w/special.c -o w/last
    cmp w/special w/last
done
echo "cc: what is for this board only can be turned off"

# Whether a program is made is for the whole command to say: options in a file, a source from the input, one of another name.
mkdir w/new
echo '-c' > w/c.opts
cc $small @w/c.opts w/hello.c -o w/new/hello.o
cmp w/hello.o w/new/hello.o
[ "$(ls w/new)" = hello.o ] || fail "@file with -c makes $(ls w/new)"
cc $small - -o w/from_input < w/hello.c
says_hello w/from_input "from the input"
cp w/hello.c w/hello.txt
cc $small -x c w/hello.txt -o w/as_c
says_hello w/as_c "-x c"
cc $small -pthread w/hello.c -lm -o w/with_m
says_hello w/with_m "-pthread and -lm"
cc $small -E w/two.c > said
grep -q 'int twice' said || fail "-E: $(cat said)"
cc $small -r w/two.o w/hello.o -o w/new/both.o
status=0
cc $small -nostdlib w/two.o -o w/new/bare > said 2>&1 || status=$?
[ "$status" = 1 ] || fail "-nostdlib: exit status $status"
grep -q _start said || fail "-nostdlib brings a start: $(cat said)"
# A header of the user's own that has the name of one of ours.
mkdir w/inc w/src
echo '#define MINE 1' > w/inc/screen.h
printf '#include "screen.h"\n#include <stdio.h>\nint mine[MINE];\n#if !__STDC_HOSTED__\n#error\n#endif\n' > w/src/mine.c
cc $small -Iw/inc -c w/src/mine.c -o w/new/mine.o
for option in -h -hh -v -vv --version -print-search-dirs; do
    cc $small $option > said 2>&1 || fail "$option: $(cat said)"
done
for dir in /var/cc/lib/include /var/include /var/lib; do grep -q "$dir" said || fail "-print-search-dirs: no $dir in $(cat said)"; done
mv var/include w/headers
! cc $small -c w/hello.c -o w/none.o > said 2>&1 || fail "stdio.h without the package libc"
grep -q "stdio.h' not found" said || fail "without the headers: $(cat said)"
mv w/headers var/include
printf '#include <stdio.h>\n#include <zlib.h>\nint main(void) { printf("hello %%lx\\n", crc32(0, (const Bytef *)"a", 1)); return 0; }\n' > w/z.c
cc $small w/z.c -o w/z -lz
says_hello w/z "-lz"
grep -q e8b7be43 said || fail "-lz: $(cat said)"
if [ -e var/lib/libcompress.so.1 ]; then
    grep -q 'libcompress\.so\.1' w/z || fail "-lz doesn't share the library"
    mv var/lib/libcompress.so.1 w/away
    ! cc $small w/z.c -o w/none -lz > said 2>&1 || fail "-lz without the library makes a program"
    grep -q '/var/lib/libcompress\.so\.1' said || fail "-lz without the library: $(cat said)"
    cc $small -static w/z.c -o w/z2 -lz
    says_hello w/z2 "-static -lz, without the library"
    mv w/away var/lib/libcompress.so.1
fi
echo "cc: takes its options as they come"

# Archives: the members that are there stay, and so does the archive when something fails.
members() { [ "$(cc $small -ar t w/some.a | xargs)" = "$1" ] || fail "an archive has $(cc $small -ar t w/some.a | xargs), not $1"; }
cc $small -ar rcs w/some.a w/two.o
cc $small -ar r w/some.a w/hello.o
cc $small -ar r w/some.a w/two.o
echo mine > w/some.a.0.tmp                  # a name it would take itself
cc $small -ar r w/some.a w/hello.o
[ "$(cat w/some.a.0.tmp)" = mine ] || fail "-ar writes over some.a.0.tmp"
rm w/some.a.0.tmp
members "two.o hello.o"
! cc $small -ar r w/some.a w/two.o w/missing.o > said 2>&1 || fail "no error for a missing file"
for free in 0 1 1000 $(($(stat -c %s w/some.a) + 100)); do
    ! MEM=$small CARD_FREE=$free "${PYTHON:-python3}" "$sdk/tests/fullcard.py" "$sos" . "$sdk/out/cc" -ar r w/some.a w/two.o > said 2>&1 || fail "no error for an archive on a full card ($free)"
    members "two.o hello.o"
done
[ "$(echo w/some.a*)" = w/some.a ] || fail "left behind: $(echo w/some.a*)"
cp w/two.o w/copy.o
! cc $small -ar rcs w/copy.o w/hello.o > said 2>&1 || fail "an object is no archive"
cmp w/two.o w/copy.o
echo "cc: keeps an archive's members"

# A card that is full at some place of the file: a message and no file.
size=$(stat -c %s w/hello)
for free in 0 1 $((size / 3)) $((size / 2)) $((size - 1)); do
    rm -f w/full
    ! MEM=$small CARD_FREE=$free "${PYTHON:-python3}" "$sdk/tests/fullcard.py" "$sos" . "$sdk/out/cc" w/hello.c -o w/full > said 2>&1 || fail "no error with a full card ($free)"
    grep -q 'could not write' said || fail "a full card ($free): $(cat said)"
    [ ! -e w/full ] || fail "half a file on a full card ($free)"
done
echo "cc: a full card is an error, and leaves no half file"

# Its files: beside it, or in apps/ beside its bin/.
mv var/cc w/files
mkdir -p own home/bin home/apps
cp -R w/files/lib own/
cp "$sdk/out/cc" own/cc
NAME=../own/cc CC=own/cc cc $small w/hello.c -o w/hello3
cmp w/hello w/hello3
rm -r own
mv w/files home/apps/cc
cp "$sdk/out/cc" home/bin/cc
NAME=/home/bin/cc CC=home/bin/cc cc $small w/hello.c -o w/hello4
cmp w/hello w/hello4
mv home/apps/cc var/cc
echo "cc: finds its files"

# cc.static: needs no shared library, and neither do its programs. Its object files go into either kind.
if [ -e var/cc/lib/libc.so ]; then
    static() { NAME=/var/bin/cc.static CC=$sdk/out/cc.static cc $small "$@"; }
    static w/hello.c -o w/static
    static -c w/hello.c -o w/static.o
    cmp w/static.o w/hello.o
    cmp w/static w/with_library
    ! cmp -s w/static w/hello || fail "cc.static's programs share the library"
    cc $small w/static.o -o w/hello5
    cmp w/hello w/hello5
    for bad in missing damaged; do
        if [ $bad = missing ]; then mv var/lib/libc.so.1 w/good; else tr '\0' '\1' < w/good > var/lib/libc.so.1; fi
        ! cc $small w/hello.c -o w/none > said 2>&1 || fail "cc starts with the library $bad"
        static w/hello.c -o w/static2 || fail "cc.static with the library $bad"
        cmp w/static w/static2
        says_hello w/static2 "cc.static with the library $bad"
    done
    mv w/good var/lib/libc.so.1
    mkdir -p home/apps
    mv var/cc home/apps/cc
    cp "$sdk/out/cc.static" home/bin/
    NAME=/home/bin/cc.static CC=home/bin/cc.static cc $small w/hello.c -o w/static2
    cmp w/static w/static2
    mv home/apps/cc var/cc
    echo "cc.static: works without the shared library"
fi

# What its PKG.in takes is what the package has.
(cd "$card/var/cc" && find . -type f | sed 's,^\./,,' | sort) > "$work/has"
(cd "$card/board" && read -ra patterns < <(sed -n 's/^files: //p' PKG.in) &&
    for p in "${patterns[@]}"; do compgen -G "$p"; done | while read -r f; do [ ! -f "$f" ] || echo "$f"; done | sort) > "$work/takes"
diff "$work/has" "$work/takes"
while read -r f; do cmp "$card/board/$f" "$card/var/cc/$f"; done < "$work/has"

# Itself, with the board's `make` (built for the PC by its test) and the Makefile as it is: `native` starts the emulator with the
# memory it is told, and cc is the one just built.
gcc -std=gnu11 -w -D_GNU_SOURCE -DSOS_HAVE_{FILES,NATIVE}=1 '-DGNU_MAKE="make"' "-I$sos/src" "$sos"/tests/test_make.c "$sos"/src/make/make{,file}.c "$sos/src/shell/words.c" \
    "$sos/src/core/heaptag.c" -Wl,--wrap=mk_new,--wrap=mk_free -o "$work/make"
cp -R "$card/board" "$work/root/board"
mkdir "$work/bin"
cat > "$work/bin/native" << END
#!/usr/bin/env bash
[ "\$1 \$3" = "-m /var/bin/cc" ] || { echo "native: \$*"; exit 2; }
mem=\$((\${2%M} * 1048576))
shift 3
MEM=\$mem exec "${PYTHON:-python3}" "$sdk/tools/run.py" "$sos" . "$sdk/out/cc" "\$@"
END
chmod +x "$work/bin/native"
cd "$work/root/board"
mkdir var                                   # the directory is "/" there
cp -R ../var/cc ../var/lib ../var/include var/
long=$(make -r -n cc | awk 'length > 255 || NF > 32')
[ -z "$long" ] || fail "too long for SOS's shell: $long"
board_make() { PATH=$work/bin:$PATH MAKE_DIR=$PWD "$work/make" "$@"; }
board_make cc > said || fail "make: $(cat said)"
cmp cc "$sdk/out/cc"
grep -q 'up to date' < <(board_make cc) || fail "made again though nothing changed"
if [ -e "$sdk/out/cc.static" ]; then
    board_make cc.static > said || fail "make: $(cat said)"
    cmp cc.static "$sdk/out/cc.static"
fi
echo "cc: makes itself with the board's make, the same $(stat -c %s cc) bytes"

# Not in the source package itself, which has no pack.py.
shared=$([ ! -e "$card/var/lib" ] || echo yes) needs=$(! grep -q '^needs: .*libc' "$sos/apps/cc/PKG.in" || echo yes)
if [ "$shared" != "$needs" ]; then
    echo "cc: not packed: one of it and its PKG.in is for the shared library, the other isn't"
    pkg=""
elif [ -e "$sos/.git" ]; then
    export GIT_CONFIG_COUNT=1 GIT_CONFIG_KEY_0=safe.directory GIT_CONFIG_VALUE_0='*'   # root may run this in somebody's checkout
    "$sos/apps/pack.py" --uncommitted --out "$work/repo" cc > /dev/null
    mkdir "$work/unpacked"
    tar xzf "$work"/repo/cc-*-source.tgz -C "$work/unpacked" --strip-components=1
    (
        cd "$work/unpacked"
        mv sdk/out "$work/packed"                 # what it brings, and what comes out
        sdk/tools/build-cc.sh "$work/pc"
        sdk/tools/libc.sh "$work/pc"
        sdk/tools/build-self.sh "$work/pc"
    ) > "$work/log" 2>&1 || { tail -5 "$work/log"; fail "the source package doesn't build"; }
    cmp "$work/unpacked/sdk/out/cc" "$sdk/out/cc"
    [ ! -e "$sdk/out/cc.static" ] || cmp "$work/unpacked/sdk/out/cc.static" "$sdk/out/cc.static"
    diff -r "$work/unpacked/sdk/out/card/board" "$card/board"
    echo "cc: its source package builds the same"
fi

if [ "$pkg" ]; then
    [ -e "$work/repo" ] || fail "the part with test_pkg_cmd needs a git checkout"
    mkdir "$work/src"
    cp -R "$card/board" "$work/src/cc"
    cp "$card"/var/bin/* "$work/src/cc/"
    tar xzOf "$work"/repo/cc-[0-9]*[0-9].tgz apps/cc/PKG > "$work/src/cc.PKG"
    (cd "$work/src" && find cc -type f ! -path 'cc/tinycc/*') > "$work/src/cc.files"
    echo cc > "$work/src/apps"
    PKG_SOURCES=$work/src "$pkg" the_apps_packed_here
    echo "cc: the board's pkg makes the same package"
fi
