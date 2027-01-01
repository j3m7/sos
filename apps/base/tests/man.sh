#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# man.sh <compiler's directory>: `man` in the emulator ($PYTHON has the `unicorn` package): the list, a page, and what is none.
set -euo pipefail
trap 'echo "man.sh: line $LINENO"' ERR
export LC_ALL=C.UTF-8
tcc=$(cd "${1:?usage: man.sh <compiler\'s directory>}" && pwd)
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)
cd "$sos/sdk"
tools/libc.sh "$tcc" > /dev/null
tools/screen-so.sh "$tcc"
mkdir -p out/base
../apps/base/build.sh "$tcc" -O2 out/base
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
r=$work/root
mkdir -p "$r/sys/man" "$r/var/man"
run() { PYTHONUNBUFFERED=1 timeout 60 "${PYTHON:-python3}" tools/run.py "$sos" "$r" out/base/man "$@"; }
# says <status> [<argument>...]: without a terminal
says() {
    local wanted=$1 status=0
    run "${@:2}" > "$work/out" 2>&1 || status=$?
    [ "$status" = "$wanted" ] || { echo "ended with $status, not $wanted"; cat "$work/out"; exit 1; }
}
has() { grep -qF -- "$1" "$work/out" || { echo "no '$1' in:"; cat "$work/out"; exit 1; }; }
hasnt() { ! grep -qF -- "$1" "$work/out" || { echo "there is '$1' in:"; cat "$work/out"; exit 1; }; }

says 1; has "No manual pages on the card"
says 1 wifi; has "No manual pages on the card"
page() { printf 'NAME\n    %s - %s\n\nDESCRIPTION\n' "$2" "$3" > "$r/$1/$2.txt"; seq -f "line %g of $2" 100 >> "$r/$1/$2.txt"; }
page sys/man wifi "the network"
page sys/man cat "print a file"
page var/man wifi "mine"
page var/man zoo $'a \e[31mred\x07 \xc2\x9bone'
# No pages: another name, a capital, a directory.
echo x > "$r/sys/man/notes"; echo x > "$r/sys/man/Big.txt"; mkdir "$r/sys/man/dir.txt"; : > "$r/sys/man/empty.txt"
says 0
cat > "$work/want" <<'L'
manual pages ('man <topic>' shows one; in it, q quits, h lists the keys):
  cat          print a file
  empty        
  wifi         the network
local pages (/var/man):
  wifi         mine
  zoo          a .[31mred. ..one
L
cmp "$work/out" "$work/want" || { cat "$work/out"; exit 1; }
# A page, in capitals too; the installed one first; on a screen and without.
says 0 WiFi; cmp "$work/out" "$r/sys/man/wifi.txt"
says 0 zoo; cmp "$work/out" "$r/var/man/zoo.txt"
KEYS="show G show q" says 0 wifi
has " man wifi "; has "the network"; has "line 100 of wifi"
for t in nosuch "$(printf 'y%.0s' {1..33})" ../man/wifi notes dir empty; do says 1 "$t"; done
has "/sys/man/empty.txt: not a page"
says 1 nosuch; has "man: no page for 'nosuch'"
says 1 ../var/man/zoo; hasnt "line 1"
says 2 a b; has "usage: man"
says 1 install; has "the firmware's own"
# A long line, cut between characters; many pages.
page var/man long "x$(printf 'ä%.0s' {1..60})"
page var/man long-er "sorted by topic, not by file name"
for i in $(seq 200); do page sys/man "p$i" "page $i"; done
says 0
[[ $(grep -A1 -x "  long         x$(printf 'ä%.0s' {1..31})" "$work/out") == *$'\n  long-er '* ]]
[ "$(grep -c '^  p[0-9]* *page ' "$work/out")" = 200 ]
y=$(printf 'y%.0s' {1..32}); page sys/man "$y" "the longest topic"
says 0 "$y"; says 1 "${y}y"
# What can't be read is no list that looks whole.
FAIL=21:1:5 says 1; has "/sys/man: I/O error"
echo "man lists and shows the pages"
