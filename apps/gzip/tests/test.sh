#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# test.sh <compiler's directory>: gzip, gunzip and zcat as our compiler makes them, in the emulator ($PYTHON has the `unicorn` package), against
# this PC's gzip: what one packs the other unpacks. Every rule is tested in tests/test_gzip.c. After sdk/tools/build-self.sh with the same
# compiler.
set -euo pipefail
export LC_ALL=C.UTF-8 TZ=UTC
tcc=$(cd "${1:?usage: test.sh <compiler\'s directory>}" && pwd)
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$sos/sdk"
mkdir "$work/bin" "$work/root"
"$sos/apps/gzip/build.sh" "$tcc" -O2 "$work/bin"
fail() { echo "gzip: $1"; cat "$work/said" "$work/err" 2> /dev/null; exit 1; }
for name in gunzip zcat; do cmp "$work/bin/gzip" "$work/bin/$name" || fail "not one program"; done

# The package's source has every file that it is made from.
source=" $(sed -n 's/^source: //p' "$sos/apps/gzip/PKG.in") "
(cd "$sos" && gcc -MM -DSOS_PROGRAM -DZLIB_CONST -DSOS_BOARD_PLUS2=1 -DGZIP -DGZW_LARGE_BEST -Iapps/tar -I. -Isrc -Isdk/out/compress/include apps/tar/{host,card}.c \
    src/files/{gzip,gz,gzw,unz,path}.c src/time/{tzshow,tzrule,timeconv}.c) | grep -oE '(src|apps/tar)/[^ ]*' | sort -u | while read -r file; do
    [[ $source == *" $file "* ]] || { echo "gzip: PKG.in's source has no $file"; exit 1; }
done

# run <status> <program> <argument>...: in $work/root; what it prints is in $work/said, its messages in $work/err. IN: what comes by a pipe.
run() {
    local want=$1 program=$2 status=0
    shift 2
    NAME=${NAME-$program} LIBS=$PWD/out PIPED=${IN:+1} "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "$work/bin/$program" "$@" < "${IN:-/dev/null}" > "$work/said" 2> "$work/err" || status=$?
    [ "$status" = "$want" ] || fail "$program $*: ended with $status, not $want"
}
has() { grep -qF -- "$1" "$work/said" "$work/err" || fail "no '$1'"; }
files() { [ "$(cd "$r" && echo *)" = "$*" ] || fail "there should be $*, and is $(cd "$r" && echo *)"; }
r=$work/root
fresh() { rm -rf "$r"; mkdir "$r"; }

seq 60000 > "$work/numbers"
head -c 200000 "$sos/src/fs/fs_ext4.c" > "$work/code"
head -c 70000 /dev/urandom > "$work/noise"
: > "$work/nothing"
for f in numbers code noise nothing; do
    for level in 1 6 9; do
        fresh; cp "$work/$f" "$r/x"; chmod 640 "$r/x"
        run 0 gzip "-$level" x
        files x.gz; [ "$(stat -c %a "$r/x.gz")" = 640 ] || fail "x.gz: another mode"
        gzip -dc "$r/x.gz" | cmp - "$work/$f" || fail "$f, -$level: this PC's gzip reads something else"
        stat -c %s "$r/x.gz" > "$work/size-$f-$level"
        run 0 gunzip x.gz
        files x; cmp "$r/x" "$work/$f"; [ "$(stat -c %a "$r/x")" = 640 ] || fail "x: another mode"
    done
    fresh; gzip -9c "$work/$f" > "$r/x.gz"
    run 0 zcat x.gz; cmp "$work/said" "$work/$f"; files x.gz
    NAME=/var/bin/zcat run 0 zcat x.gz; cmp "$work/said" "$work/$f"
    IN=$r/x.gz run 0 zcat; cmp "$work/said" "$work/$f"
    IN=$r/x.gz run 0 gunzip; cmp "$work/said" "$work/$f"
    IN=$work/$f run 0 gzip -c; gzip -dc "$work/said" | cmp - "$work/$f"
done
# -9 has the large window; with too little memory for it the small one, and says nothing.
[ "$(cat "$work/size-code-9")" -lt $(($(cat "$work/size-code-6") * 95 / 100)) ] || fail "-9 isn't smaller"
fresh; cp "$work/code" "$r/x"
MEM=$((240 << 10)) run 0 gzip -9 x
gzip -dc "$r/x.gz" | cmp - "$work/code"
[ "$(stat -c %s "$r/x.gz")" -gt $(($(cat "$work/size-code-6") * 98 / 100)) ] || fail "the large window fits: no test of the small one"

# Two members, and zeros behind them.
fresh; (gzip -c "$work/code"; gzip -c "$work/numbers"; head -c 512 /dev/zero) > "$r/x.gz"
run 0 gunzip -k x.gz; has "ignoring trailing zeros"; files x x.gz
cat "$work/code" "$work/numbers" | cmp - "$r/x"
run 1 gunzip x.gz; has "already exists (-f replaces it)"
chmod 604 "$r/x"; echo old > "$r/x"; chmod 666 "$r/x.gz"
run 0 gunzip -f x.gz; files x; [ "$(stat -c %a "$r/x")" = 644 ] || fail "the mode isn't the input's without write for others"
# Cut and damaged: an error, no output, the input stays. By a pipe the next command hears that it is cut.
fresh; gzip -c "$work/code" | head -c 20000 > "$r/x.gz"
run 1 gunzip x.gz; has "unexpected end of file"; files x.gz
IN=$r/x.gz run 1 zcat; has "zcat: -: unexpected end of file"; has "its output is cut"
run 1 zcat none.gz; has "no such file"
fresh; echo hello > "$r/x.gz"
run 1 gunzip x.gz; has "not in gzip format"; files x.gz
# What it changes names the file that it is about: others put theirs in its place.
fresh; cp "$work/code" "$r/x"
DO="mv x mine; echo theirs > x" FAIL=24:2:do run 0 gzip x; has "not deleted: it is another file now"; files mine x x.gz
fresh; cp "$work/code" "$r/x"
DO="echo more >> x" FAIL=24:2:do run 0 gzip x; has "or was written to"; files x x.gz     # 24:1 asks whether SOS has the call
fresh; cp "$work/code" "$r/x"
DO="echo theirs > x.gz" FAIL=18:1:do run 1 gzip x; has "exists (-f replaces it)"; files x x.gz; [ "$(cat "$r/x.gz")" = theirs ]
fresh; cp "$work/code" "$r/x"
DO="mv x.gz.part mine; echo theirs > x.gz.part" FAIL=18:1:do run 1 gzip x; files mine x x.gz.part; [ "$(cat "$r/x.gz.part")" = theirs ]
# Wrong words, another name, an older SOS.
run 2 gzip; has "usage: gzip"
run 2 zcat; has "usage: zcat"
NAME=unpack run 2 gzip x; has "gzip, gunzip or zcat"
fresh; cp "$work/code" "$r/x"
SOS_OLD=1 run 2 gzip x; has "this SOS is too old for it"; files x
FAIL=24:1:22 run 2 gzip x; has "this SOS is too old for it"; files x      # nor one that knows only the call's first form
cmp "$r/x" "$work/code"
echo "gzip: passed ($(stat -c %s "$work/bin/gzip") bytes; code of 200000 bytes: $(cat "$work/size-code-6"), with -9 $(cat "$work/size-code-9"))"
