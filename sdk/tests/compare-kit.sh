#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# compare-kit.sh <tree> <compiler's directory> <directory> [<tree of the tests>]: the programs of one build for compare-board.py, in
# <directory>: from this compiler, and from the tree's C library. So two compilers are one tree and two directories. Two C
# libraries are two trees and one compiler; as both must run the same tests, name one tree for them each time, --want's too.
# Everything is copied to a temporary folder first: nothing is written in a tree. A program that doesn't build
# is named in <directory>/MISSING, with the first error; the run needs that file to be empty. The programs share their libraries:
# the board needs the packages libc and libscreen.
#
# compare-kit.sh --want <tree> <directory>: what they must print, from the same sources and this PC's compiler and library,
# and the files they read.
#
# compare-kit.sh --mail <tree> <a mail program> <directory>: a mail folder of 20 messages, as `mail sync` makes it in the emulator
# ($PYTHON has the `unicorn` package) from the tests' server.
set -euo pipefail
if [ "${1:-}" = --want ]; then
    tree=$(cd "$2" && pwd)
    mkdir -p "$3/mime"
    to=$(cd "$3" && pwd)
    work=$(mktemp -d)
    trap 'rm -rf "$work"' EXIT
    app=$tree/apps/mail
    mapfile -t text < <(cd "$app/proto" && ls "$PWD"/mime_{text,parse,hdr,html,cs,qp,b64}.c)
    text+=("$tree/src/files/path.c" "$tree/src/shell/termtext.c")
    gcc -w -funsigned-char -D_GNU_SOURCE "$tree/sdk/tests/libc/check.c" -o "$work/check"
    gcc -w -std=gnu11 -O1 "$tree/sdk/tests/libc/more.c" -o "$work/more" -lm
    gcc -w -D_GNU_SOURCE "$tree/sdk/tests/libc/ends.c" -o "$work/ends"
    gcc -std=gnu11 -w -O1 "-I$tree/src" "-I$app" "${text[@]}" "$app/view.c" -o "$work/view"
    gcc -std=gnu11 -w -O1 "-I$tree/src" "-I$app" "${text[@]}" "$app/tests/check.c" -o "$work/mail-check"
    gcc -std=gnu11 -w -O1 "-I$tree/apps/tetris" "$tree/apps/tetris/rules.c" "$tree/apps/tetris/tests/check.c" -o "$work/tetris-check" -lm
    cp "$tree"/tests/data/mime/*.eml "$to/mime/"
    (cd "$to" && ls mime/*.eml > list && "$work/mail-check" list 40 > mail-check.txt
     for f in mime/*.eml; do "$work/view" "$f" > "$f.txt"; done)
    "$work/tetris-check" > "$to/tetris-check.txt"
    mkdir "$work/w"
    cd "$work/w"
    status=0
    USER=somebody "$work/check" arg > "$to/check.txt" || status=$?
    [ "$status" = 3 ]
    TZ=UTC0 "$work/more" > "$to/more-UTC0.txt"
    TZ=PST8PDT,M3.2.0,M11.1.0 "$work/more" > "$to/more-PST8PDT.txt"
    for part in return exit reopen closed rest grow100000; do
        rm -f ./*
        status=0
        "$work/ends" "$part" > "$work/said" 2>&1 || status=$?
        { echo "status $status"; cat "$work/said"; printf '\n== files\n'; for f in a b c d gone pieces; do [ ! -e $f ] || sha256sum $f; done; } > "$to/ends-$part.txt"
    done
    echo "expected results: $to"
    exit 0
fi
if [ "${1:-}" = --mail ]; then
    tree=$(cd "$2" && pwd)
    program=$(realpath "$3")
    mkdir -p "$4"
    to=$(cd "$4" && pwd)
    work=$(mktemp -d)
    trap 'rm -rf "$work"' EXIT
    box=$work/root/var/mail/$(id -u)
    mkdir -p "$box/_accounts"
    printf 'imap = mail.example\nuser = ann\n' > "$box/_accounts/cmp-mail"
    python3 -I "$tree/apps/mail/tests/server.py" "$work/port" "$work/log" AGFubgBzM2NyZXQ= 20 & server=$!
    trap 'kill "$server" 2> /dev/null || true; rm -rf "$work"' EXIT
    for _ in $(seq 100); do [ -e "$work/port" ] && break; sleep 0.05; done
    NET=$(cat "$work/port") SECRETS="cmp-mail=s3cret" MEM=$((1376 << 10)) "${PYTHON:-python3}" "$tree/sdk/tools/run.py" "$tree" "$work/root" "$program" sync cmp-mail
    [ "$(find "$box/cmp-mail/cur" -name '*.sos:2,' | wc -l)" = 20 ]
    cp -R "$box/." "$to/"
    echo "a mail folder: $to"
    exit 0
fi
tree=$(cd "${1:?usage: compare-kit.sh <tree> <compiler\'s directory> <directory> [<tree of the tests>]}" && pwd)
tcc=$(cd "$2" && pwd)
mkdir -p "$3"
to=$(cd "$3" && pwd)
[ -z "$(ls -A "$to")" ] || { echo "$to isn't empty" >&2; exit 1; }
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir "$work/t"
(cd "$tree" && cp -R --parents sdk apps src include third_party "$work/t" 2>/dev/null) || true
[ -d "$work/t/sdk" ] && [ -d "$work/t/apps" ] && [ -d "$work/t/src" ]
rm -rf "$work/t/sdk/out"
if [ $# -gt 3 ]; then
    rm -rf "$work/t/sdk/tests"
    cp -R "$4/sdk/tests" "$work/t/sdk/tests"
fi
mkdir "$work/t/sdk/out"
cd "$work/t/sdk"
: > "$to/MISSING"
make_() {                                       # <name> <command>...: the command's last word is the file it writes
    local name=$1; shift
    if ! "$@" > "$work/said" 2>&1; then
        echo "$name: $(grep -m1 -i 'error\|undefined\|usage' "$work/said" || head -n 1 "$work/said")" >> "$to/MISSING"
        rm -f "$to/$name"
    fi
}
tools/libc.sh "$tcc" > "$work/said" 2>&1 || { cat "$work/said"; exit 1; }
if [ -x tools/screen-so.sh ]; then              # an older tree has none, and mail and irc don't need it there
    tools/screen-so.sh "$tcc" > "$work/said" 2>&1 || { cat "$work/said"; exit 1; }
fi
for c in examples/{hello,args,ask,clock,copy,doubles,files,tables}.c \
    tests/hostile/{dirty,read_sram,run_data,write_code,write_flash,deep_stack,loop,flood,sleeps,bad_calls,bad_spans,forged_return,leaves_open,keeps,spins}.c; do
    make_ "$(basename "$c" .c)" tools/cc.sh "$tcc" -O2 "$c" -o "$to/$(basename "$c" .c)"
done
for c in check more ends maths; do
    make_ "$c" tools/cc.sh "$tcc" --libc -O2 "tests/libc/$c.c" -o "$to/$c"
done
mapfile -t text < <(ls "$PWD"/../apps/mail/proto/mime_{text,parse,hdr,html,cs,qp,b64}.c)
text+=(../src/files/path.c ../src/shell/termtext.c)
make_ mail-check tools/cc.sh "$tcc" --libc -O2 -I../src -I../apps/mail "${text[@]}" ../apps/mail/tests/check.c -o "$to/mail-check"
make_ mail-view tools/cc.sh "$tcc" --libc -O2 -I../src -I../apps/mail "${text[@]}" ../apps/mail/view.c -o "$to/mail-view"
make_ tetris-check tools/cc.sh "$tcc" --libc -O2 -I../apps/tetris ../apps/tetris/rules.c ../apps/tetris/tests/check.c -o "$to/tetris-check"
make_ in_screen tools/cc.sh "$tcc" --libc -O2 tests/in_screen.c -o "$to/in_screen"
make_ tetris tools/cc.sh "$tcc" --libc -O2 -heap-size=16384 ../apps/tetris/rules.c ../apps/tetris/tetris.c -o "$to/tetris"
make_ irc ../apps/irc/build.sh "$tcc" -O2 "$to/irc"
make_ mail ../apps/mail/build.sh "$tcc" -O2 "$to/mail"
(cd "$to" && find . -maxdepth 1 -type f ! -name MISSING -printf '%f\n' | sort | xargs sha256sum) > "$work/sums"
mv "$work/sums" "$to/SHA256SUMS"
echo "$(wc -l < "$to/SHA256SUMS") programs, $(wc -l < "$to/MISSING") missing: $to"
cat "$to/MISSING"
