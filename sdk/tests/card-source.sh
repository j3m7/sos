#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# card-source.sh <compiler's directory> [<test_pkg_cmd>]: what a board makes the package cc from (../tools/card-source.sh).
# Its Makefile, with GNU make and the PC's compiler in cc's place, gives the package's cc byte for byte, its PKG.in
# takes the package's files, and the source package it goes into builds the same once more. With test_pkg_cmd,
# the board's `pkg` packs it, and PKG is pack.py's. Then the package's cc itself, in the emulator, with the memory the
# Makefile gives it, makes a few of the files and the program from them, the same again; ALL=1: every file, over half an
# hour of processor time. JOBS (4) at once. PYTHON: one with the `unicorn` package.
set -euo pipefail
export LC_ALL=C.UTF-8
tcc=$(cd "${1:?usage: card-source.sh <compiler\'s directory> [<test_pkg_cmd>]}" && pwd)
pkg=${2:+$(realpath "$2")}
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
cd "$sos/sdk"
JOBS=${JOBS:-4}
export JOBS tcc sos
tools/libc.sh "$tcc" > /dev/null
TCC_CHECK_FLAGS=1 tools/build-self.sh "$tcc" > /dev/null
tools/card.sh "$tcc"
tools/card-source.sh "$tcc"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
export work
mkdir "$work/src"
cp -R out/card/board "$work/src/cc"
cat > "$work/cc" << 'END'                   # what apps/cc/cc.c adds
#!/usr/bin/env bash
first=(-Blib -L$sos/sdk/out/self/lib -ccompat -fvisibility=hidden -mcpu=cortex-m33 -mfloat-abi=softfp
       -mfpu=fpv5-sp-d16 -nostdlib -nostdinc -Iinclude -Ilib/include)
case " $* " in
*' -c '*) exec "$tcc/armv8m-tcc" "${first[@]}" "$@" ;;
*) exec "$tcc/armv8m-tcc" "${first[@]}" lib/sos.o "$@" lib/libc.a lib/libtcc1.a lib/fp/libtcc1-fp-vfpv4-sp-armv8m.a ;;
esac
END
chmod +x "$work/cc"
cd "$work/src/cc"
nice make -r -s -j"$JOBS" CC="$work/cc" cc
cmp cc "$sos/sdk/out/cc"
[ -z "$(make -r -n CC="$work/cc" cc | grep -v 'up to date' || true)" ] || { echo "made again though nothing changed"; exit 1; }
long=$(make -r -n -B cc | awk 'length > 255 || NF > 32')
[ -z "$long" ] || { echo "too long for SOS's shell: $long"; exit 1; }
echo "its Makefile gives the package's cc"

# What its PKG.in takes is what the package has.
(cd "$sos/sdk/out/card/var/cc" && find . -type f | sed 's,^\./,,' | sort) > "$work/has"
read -ra patterns < <(sed -n 's/^files: //p' PKG.in)
for p in "${patterns[@]}"; do compgen -G "$p"; done | while read -r f; do [ ! -f "$f" ] || echo "$f"; done | sort > "$work/takes"
diff "$work/has" "$work/takes"
while read -r f; do cmp "$f" "$sos/sdk/out/card/var/cc/$f"; done < "$work/has"
echo "its PKG.in takes the package's files"

# cc's source package has all that its own build needs (README.md there): the same cc and the same directory come out.
# Not in that package itself, which has no pack.py.
if [ -e "$sos/.git" ]; then
    export GIT_CONFIG_COUNT=1 GIT_CONFIG_KEY_0=safe.directory GIT_CONFIG_VALUE_0='*'   # root may run this in somebody's checkout
    "$sos/apps/pack.py" --uncommitted --out "$work/repo" cc > /dev/null
    mkdir "$work/unpacked"
    tar xzf "$work"/repo/cc-*-source.tgz -C "$work/unpacked" --strip-components=1
    for tool in libc build-self card card-source; do
        "$work/unpacked/sdk/tools/$tool.sh" "$tcc" > "$work/$tool.log" 2>&1 || { tail -5 "$work/$tool.log"; echo "FAILED in the source package: $tool.sh"; exit 1; }
    done
    cmp "$work/unpacked/sdk/out/cc" "$sos/sdk/out/cc"
    diff -r "$work/unpacked/sdk/out/card/board" "$sos/sdk/out/card/board"
    echo "its source package builds the same cc"
fi

if [ "$pkg" ]; then
    [ -e "$work/repo" ] || { echo "the part with test_pkg_cmd needs a git checkout"; exit 1; }
    tar xzOf "$work"/repo/cc-[0-9]*[0-9].tgz apps/cc/PKG > "$work/src/cc.PKG"
    (cd "$work/src" && find cc -type f ! -path 'cc/source/*') > "$work/src/cc.files"
    echo cc > "$work/src/apps"
    PKG_SOURCES=$work/src "$pkg" the_apps_packed_here
    echo "the board's pkg makes the same package"
fi

# The directory is "/" in the emulator, and a program has only its name there: cc then looks in /var/cc.
mkdir var
cp -R "$sos/sdk/out/card/var/cc" var/cc
one() {                                     # <object>: made by the package's cc; the PC's is moved aside
    local o=$1 log=$work/${1//\//_}.log more=()
    [[ $o != */driver/tcc.o ]] || more=(-Dmain=compiler_main)
    [[ $o != cc ]] || more=("-Wl,--gc-sections" -heap-size=2097152 @link.opts)
    [[ $o != cc.o ]] || more=(-O2 -c cc.c)
    [[ $o == cc || $o == cc.o ]] || more=(@compile.opts "${more[@]}" -c "${o%.o}.c")
    mv "$o" "$o.pc"
    if ! MEM=7782400 nice "${PYTHON:-python3}" "$sos/sdk/tools/run.py" "$sos" . "$sos/sdk/out/cc" "${more[@]}" -o "$o" \
        > "$log" 2>&1 || ! cmp "$o" "$o.pc"; then
        echo "FAILED: $o"
        tail -3 "$log"
        return 1
    fi
}
export -f one
if [ "${ALL:-}" ]; then
    cp link.opts "$work/some"
else
    printf '%s\n' cc.o source/driver/tcc.o source/frontend/svalue.o source/ir/stack.o > "$work/some"
fi
xargs -P "$JOBS" -I{} bash -c 'one {}' < "$work/some"
one cc                                      # from those objects
echo "the package's cc makes $(wc -l < "$work/some") of its files and itself, the same"
