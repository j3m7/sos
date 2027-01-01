#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# test.sh <compiler's directory>: tar and unzip as our compiler makes them, in the emulator ($PYTHON has the `unicorn` package), against this PC's tar and
# Python's zipfile: what one packs the other unpacks, with the same contents, modes and dates. Every rule is tested in tests/test_tar.c and
# tests/test_unzip.c. After sdk/tools/build-self.sh with the same compiler.
set -euo pipefail
export LC_ALL=C.UTF-8 TZ=UTC
tcc=$(cd "${1:?usage: test.sh <compiler\'s directory>}" && pwd)
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)
work=$(mktemp -d)
trap 'chmod -R u+rwX "$work"; rm -rf "$work"' EXIT
cd "$sos/sdk"
mkdir "$work/bin" "$work/root"
"$sos/apps/tar/build.sh" "$tcc" -O2 "$work/bin"

# The package's source has every file they are made from.
source=" $(sed -n 's/^source: //p' "$sos/apps/tar/PKG.in") "
for which in TAR UNZIP; do
    (cd "$sos" && gcc -MM -DSOS_PROGRAM -DZLIB_CONST -DSOS_BOARD_PLUS2=1 "-D$which" -Iapps/tar -I. -Isrc -Isdk/out/compress/include apps/tar/{host,card}.c \
        src/files/{extract,tar_parse,gz,unz,path,tar,tarread,tar_create,tar_write,gzw,unzip,zip_parse}.c src/shell/progline.c src/time/{tzshow,tzrule,timeconv}.c)
done | grep -o 'src/[^ ]*' | sort -u | while read -r file; do
    [[ $source == *" $file "* ]] || { echo "tar: PKG.in's source has no $file"; exit 1; }
done

# run <status> <program> <argument>...: in $work/root; what it says is in $work/said. IN: what comes by a pipe.
run() {
    local want=$1 program=$2 status=0
    shift 2
    NAME=$program LIBS=$PWD/out PIPED=${IN:+1} "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "$work/bin/$program" "$@" < "${IN:-/dev/null}" > "$work/said" 2> "$work/err" || status=$?
    [ "$status" = "$want" ] || { echo "$program $*: ended with $status"; cat "$work/said" "$work/err"; exit 1; }
}
has() { grep -qF -- "$1" "$work/said" "$work/err" || { echo "no '$1' in:"; cat "$work/said" "$work/err"; exit 1; }; }
# Names, kinds, modes, dates and contents.
tree() { (cd "$1" && find . -printf '%P %y %m %T@ \n' | sed 's/\.0* $//' | sort; find . -type f -exec sha256sum {} + | sort -k 2); }
same() { diff <(tree "$1") <(tree "$2") || { echo "$3: not the same"; exit 1; }; }

r=$work/root t=$work/root/tree
long=$(printf 'n%.0s' {1..120})
mkdir -p "$t/a/b/$long" "$t/empty"
seq 30000 > "$t/a/numbers"
head -c 200000 "$sos/src/files/tar.c" > "$t/a/b/code"
head -c 70000 /dev/urandom > "$t/a/b/random"
: > "$t/a/nothing"
echo deep > "$t/a/b/$long/$long"
chmod 600 "$t/a/numbers"; chmod 755 "$t/a/b/code"; chmod 644 "$t/a/b/random" "$t/a/nothing" "$t/a/b/$long/$long"
chmod 700 "$t/a"; chmod 755 "$t" "$t/a/b" "$t/a/b/$long" "$t/empty"
find "$t" -depth -exec touch -d '2024-02-29 12:34:56' {} +

run 0 tar cf /own.tar tree                      # ours, read by theirs
run 0 tar czf /own.tgz tree
for name in own.tar own.tgz; do
    mkdir "$work/$name"
    tar xpf "$r/$name" -C "$work/$name"
    same "$t" "$work/$name/tree" "$name, by the PC's tar"
    rm -rf "${work:?}/$name"
done
tar cf "$r/gnu.tar" --format=gnu -C "$r" tree   # theirs, read by ours
tar czf "$r/pax.tgz" --format=pax -C "$r" tree
for name in gnu.tar pax.tgz own.tgz; do
    rm -rf "$r/out"; mkdir "$r/out"
    run 0 tar xf "/$name" -C /out
    has ' 0 skipped: '
    same "$t" "$r/out/tree" "$name, by ours"
done
run 1 tar xkf /gnu.tar -C /out; has 'exists, kept (-k)'
run 1 tar cf /own.tar tree;     has 'exists (-f replaces it)'
chmod 640 "$r/own.tar"
run 0 tar cf /own.tar -f tree
[ "$(stat -c %a "$r/own.tar")" = 640 ] || { echo "tar cf -f: not the old one's mode"; exit 1; }
run 0 tar tf /pax.tgz; has 'tree/a/numbers'
rm -rf "$r/out"; mkdir "$r/out"
IN=$r/pax.tgz run 0 tar x -C /out
same "$t" "$r/out/tree" "by a pipe"
head -c 50000 "$r/pax.tgz" > "$r/cut.tgz"
rm -rf "$r/out"; mkdir "$r/out"
run 1 tar xf /cut.tgz -C /out; has 'stopped: '
[ -z "$(find "$r/out" -name '*.part')" ] || { echo "a .part is left"; exit 1; }
run 2 tar; has 'usage: tar tf'

python3 -I - "$r" <<'END'
import os, sys, zipfile
top = sys.argv[1]
with zipfile.ZipFile(top + "/a.zip", "w") as z:
    for here, dirs, files in os.walk(top + "/tree"):
        for name in sorted(dirs) + sorted(files):
            path = os.path.join(here, name)
            z.write(path, os.path.relpath(path, top), zipfile.ZIP_STORED if name == "random" else zipfile.ZIP_DEFLATED)
END
run 0 unzip -l /a.zip; has 'tree/a/numbers'
rm -rf "$r/out"; mkdir "$r/out"
run 0 unzip /a.zip -d /out
touch -d '2024-02-29 12:34:56' "$r/out/tree" "$t"           # it has no entry of its own
same "$t" "$r/out/tree" "a.zip"
run 0 unzip /a.zip -d /out; has 'exists (-o replaces it)'
run 0 unzip -o /a.zip -d /out
run 2 unzip; has 'usage: unzip'
echo "tar: passed ($(stat -c %s "$work/bin/tar") bytes, unzip $(stat -c %s "$work/bin/unzip"))"
