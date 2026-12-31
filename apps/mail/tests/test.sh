#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# test.sh <compiler's directory>: messages as text (check.c: the MIME fixtures, the fuzzers' corpus for mail and MIME, and
# messages made at random) with the PC's compiler and library and, in the emulator ($PYTHON has the `unicorn`
# package), with ours at -O0 and -O2. The texts must agree. Then the viewer itself, on the fixtures.
# MADE: how many are made at random (100).
set -euo pipefail
tcc=$(cd "${1:?usage: test.sh <compiler\'s directory>}" && pwd)
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)
app=$sos/apps/mail
made=${MADE:-100}
cd "$sos/sdk"
tools/libc.sh "$tcc" > /dev/null
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir "$work/root"
for d in "$sos"/tests/data/mime "$sos"/tests/fuzz/corpus/m{ail,ime}_*; do
    mkdir "$work/root/$(basename "$d")"
    find "$d" -type f -exec cp -t "$work/root/$(basename "$d")" {} +
done
(cd "$work/root" && find . -type f -printf '%P\n' | LC_ALL=C sort > "$work/list")
cp "$work/list" "$work/root/list"
grep '^mime/' "$work/list" > "$work/fixtures"
source=("$sos"/apps/mail/proto/mime_{text,parse,hdr,html,cs,qp,b64}.c "$sos/src/files/path.c" "$sos/src/shell/termtext.c")
pc=(gcc -std=gnu11 -Wall -Wextra -Werror -O1 -g "-fsanitize=address,undefined" -fno-sanitize-recover=all "-I$sos/src" "-I$app" "${source[@]}")
"${pc[@]}" "$app/tests/check.c" -o "$work/check"
"${pc[@]}" "$app/view.c" -o "$work/view"
(cd "$work/root" && "$work/check" list "$made") > "$work/pc" || { grep -E "in pieces|not there" "$work/pc"; echo "the PC's: failed"; exit 1; }
while read -r f; do (cd "$work/root" && echo "$f" && "$work/view" "$f" && "$work/view" -t "$f"); done < "$work/fixtures" > "$work/views"
one() {
    local level=$1 status=0 f
    tools/cc.sh "$tcc" --libc "$level" "-I$sos/src" "-I$app" "${source[@]}" "$app/tests/check.c" -o "out/mail-check$level"
    tools/cc.sh "$tcc" --libc "$level" "-I$sos/src" "-I$app" "${source[@]}" "$app/view.c" -o "out/mail-view$level"
    python3 -I tools/apart.py "out/mail-check$level" "out/mail-view$level" > /dev/null
    "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "out/mail-check$level" list "$made" > "$work/sos$level" || status=$?
    if diff "$work/pc" "$work/sos$level" > "$work/diff$level" && [ "$status" = 0 ]; then
        echo "$level: $(wc -l < "$work/pc") messages agree"
    else
        head -20 "$work/diff$level"; echo "$level: they differ, or it ended with $status"; return 1
    fi
    while read -r f; do
        echo "$f"
        "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "out/mail-view$level" "$f"
        "${PYTHON:-python3}" tools/run.py "$sos" "$work/root" "out/mail-view$level" -t "$f"
    done < "$work/fixtures" > "$work/views$level"
    cmp "$work/views" "$work/views$level" || { echo "$level: the viewer's text differs"; return 1; }
    echo "$level: the viewer, $(wc -l < "$work/fixtures") fixtures agree"
}
[ "$(tools/levels.sh "$tcc")" = -O2 ] || one -O0 & first=$!     # our compiler has one level
one -O2 & second=$!
failed=
wait "$first" || failed=1
wait "$second" || failed=1
[ -z "$failed" ]
