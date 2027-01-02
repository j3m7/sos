#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of tools/man-docs.py, on a copy of the pages in a temporary directory: it takes the pages as
# they are, refuses each kind of badly formed page and names it, and --check refuses a
# docs/commands.md that isn't what the pages give. Exits with the number of failed checks.
#
# Usage: tools/test/man-docs-test.sh

set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
failed=0
fail() { echo "FAIL: $*"; failed=$((failed + 1)); }

mkdir -p "$tmp/tools" "$tmp/docs"
cp -R "$root/man" "$tmp/man"
cp "$root/docs/commands.md" "$tmp/docs/"
cp "$root/tools/man-docs.py" "$tmp/tools/"
cd "$tmp" || exit 99
docs() { python3 -I tools/man-docs.py "$@" 2>&1; }

out=$(docs --check) || fail "the pages as they are: $out"

# refused <what> <words of the message>: both modes refuse man/led.txt as it is now, and
# docs/commands.md isn't written. Then the page is put back.
cp man/led.txt good
refused() {
    local out
    out=$(docs --check) && fail "--check takes $1"
    [[ $out == *"man/led.txt: "*"$2"* ]] || fail "$1: $out"
    out=$(docs) && fail "a run takes $1"
    cmp -s docs/commands.md "$root/docs/commands.md" || fail "$1: docs/commands.md was written"
    cp good man/led.txt
}
sed -i '1s/.*/LED/' man/led.txt; refused "a page without NAME" "line 1 must be NAME"
sed -i '2s/led - /lamp - /' man/led.txt; refused "another topic in line 2" "line 2 must be"
printf '    %081d\n' 0 >> man/led.txt; refused "a long line" "longer than 80 columns"
printf '    a\tb\n' >> man/led.txt; refused "a tab" "has a tab"
printf '    no newline' >> man/led.txt; refused "a last line cut short" "must end with a newline"
: > man/led.txt; refused "an empty page" "line 1 must be NAME"
cp good "man/Led_2.txt"
out=$(docs --check) && fail "--check takes a capital in a topic"
[[ $out == *"man/Led_2.txt: the topic must be a command name"* ]] || fail "a capital in a topic: $out"
rm man/Led_2.txt

# A page changed: --check says that the list is old, a run writes it.
sed -i '2s/ - .*/ - another line/' man/led.txt
out=$(docs --check) && fail "--check takes an old docs/commands.md"
[[ $out == *"docs/commands.md is out of date"* ]] || fail "an old docs/commands.md: $out"
out=$(docs) || fail "a run after a change: $out"
grep -q "another line" docs/commands.md || fail "the change isn't in docs/commands.md"
out=$(docs --check) || fail "--check after the run: $out"

[[ $failed -eq 0 ]] && echo "man-docs-test: all checks passed"
exit "$failed"
