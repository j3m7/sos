#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# test.sh <compiler's directory>: `make` as our compiler makes it, in the emulator ($PYTHON has the `unicorn` package), which runs the recipes with
# this PC's sh. The language and the walk are tests/test_make.c's; here is what sos.c does. Which lines SOS runs, and with whose rights, is
# tests/test_shell_line.c's and tests/test_native_host.c's.
set -euo pipefail
trap 'echo "make: test.sh: line $LINENO"' ERR
export LC_ALL=C.UTF-8
tcc=$(cd "${1:?usage: test.sh <compiler\'s directory>}" && pwd)
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)
cd "$sos/sdk"
tools/libc.sh "$tcc" > /dev/null
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
r=$work/root
mkdir -p "$r"
../apps/make/build.sh "$tcc" -O2 "$work"
[ "$(tests/marked.sh "$work/make")" = "open lines" ]

# The package's source has every file that it is made from.
source=" $(sed -n 's/^source: //p' "$sos/apps/make/PKG.in") "
(cd "$sos" && gcc -MM -DSOS_PROGRAM -DSOS_BOARD_PLUS2=1 -Iapps/tar -Isrc apps/make/{make,makefile,sos}.c src/files/{path,untrusted}.c src/shell/words.c) |
    grep -oE '(src|apps/tar)/[^ ]*' | sort -u | while read -r file; do
    [[ $source == *" $file "* ]] || { echo "make: PKG.in's source has no $file"; exit 1; }
done

# run <status> <argument>...: what it and its lines say is in $work/said, in order
run() {
    local want=$1 status=0
    shift
    LINES_RUN=1 timeout -k 5 60 "${PYTHON:-python3}" tools/run.py "$sos" "$r" "$work/make" "$@" > "$work/said" 2>&1 || status=$?
    [ "$status" = "$want" ] || { echo "make $*: ended with $status, not $want"; cat "$work/said"; exit 1; }
}
has() { grep -qF -- "$1" "$work/said" || { echo "no '$1' in:"; cat "$work/said"; exit 1; }; }
hasnt() { ! grep -qF -- "$1" "$work/said" || { echo "there is '$1' in:"; cat "$work/said"; exit 1; }; }
fresh() { rm -rf "$r"; mkdir -p "$r"; cat > "$r/Makefile"; }

# What it says and what its lines say come in order; then nothing is left to do; then one file is newer.
fresh << 'M'
prog: a.o b.o
	cat a.o b.o > prog
	@echo made prog
%.o: %.c
	cp $< $@
	@echo made $@
M
echo a > "$r/a.c"; echo b > "$r/b.c"
touch -d '1 minute ago' "$r"/*.c
run 0
grep -v '^memory:\|^it ' "$work/said" | head -6 | diff - <(printf '%s\n' "cp a.c a.o" "made a.o" "cp b.c b.o" "made b.o" "cat a.o b.o > prog" "made prog")
[ "$(cat "$r/prog")" = $'a\nb' ]
run 0
has "make: prog is up to date"
touch -d '1 minute' "$r/b.c"
run 0
has "cp b.c b.o"; hasnt "cp a.c"; has "dated in the future"
run 0 -n -B
has "cp a.c a.o"; has "echo made a.o"
if grep -q "^made" "$work/said"; then cat "$work/said"; exit 1; fi

# A line that fails, one that may, one that SOS refuses before it runs, and one that it ends.
fresh << 'M'
bad:
	-false
	-refused nosuch: unknown command
	echo half > bad; false
	echo no
never:
	refused nosuch: unknown command
asks:
	-asks asks a question
M
run 1
has "make: Makefile:2: bad: failed, ignored"; has "make: Makefile:3: nosuch: unknown command"; has "make: Makefile:3: bad: failed, ignored"; has "make: Makefile:4: bad: failed; stopped"; has "make: removed bad"; hasnt "echo no"
[ ! -e "$r/bad" ]
run 1 never
has "make: Makefile:7: nosuch: unknown command"; has "never: failed; stopped"
run 1 asks
has "make: Makefile:9: asks: asks a question; stopped"

# Ctrl-C: what was half-written goes, and the log says so; nobody else hears it. A program that is still ending has the file open.
fresh << 'M'
prog:
	stopped echo half > prog
	echo no
M
run 1
has "log: removed /prog: its recipe was stopped"; hasnt "echo no"; [ ! -e "$r/prog" ]
FAIL="9:1:16 9:2:16" run 1
has "log: removed /prog: its recipe was stopped"; [ ! -e "$r/prog" ]
FAIL="9:*:13" run 1
has "log: /prog may be half-written and is still there: "; [ -e "$r/prog" ]

# It comes between two lines.
fresh << 'M'
prog:
	leaves echo half > prog
	@echo no
M
run 1
has "log: removed /prog: its recipe was stopped"; hasnt "echo no"; [ ! -e "$r/prog" ]

# In a line that a make runs itself: at once.
fresh <<< "all:"
run 0
IN_A_LINE=1 run 1
has "make: a recipe can't run make"

# Too large, not there, no regular file, in a directory.
fresh < <(head -c 70000 /dev/zero | tr '\0' '#')
run 1
has "make: Makefile: too large for a Makefile"
run 1 -f none
has "make: none: no such file"
mkdir "$r/d"
run 1 -f d
has "make: d: not a file"
printf 'x:\n\techo in $$?\n' > "$r/d/Makefile"
IN=/d run 0
has "echo in"

# Root reads no Makefile that others can change, nor what it includes.
fresh <<< $'-include a.d\nall:\n\t@echo ran'
echo 'all: b' > "$r/a.d"; : > "$r/b"
chmod 755 "$r"; chmod 644 "$r"/*
RUN_USER=root OWNER=0 run 0
has "ran"
chmod 664 "$r/a.d"
RUN_USER=root OWNER=0 run 1
has "make: a.d: isn't root's, or group or others can write it: root's make doesn't read it. Build as a user; or first 'chown root' and 'chmod go-w' it"; hasnt "ran"
chmod 644 "$r/a.d"; chmod 777 "$r"
RUN_USER=root OWNER=0 run 1 -n
has "make: Makefile: is in a directory that isn't root's alone"; hasnt "echo ran"
chmod 755 "$r"
chmod 1777 "$r"                         # as /tmp: nobody else can put another file in its place
RUN_USER=root OWNER=0 run 0
chmod 755 "$r"
RUN_USER=root OWNER=1000 run 1
has "root's make doesn't read it"
RUN_USER=ann OWNER=1000 run 0
has "ran"
echo "make: passed"
