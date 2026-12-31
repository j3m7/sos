#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# The manual pages: check man/*.txt and build man/pages.tar.gz from them, the one file
# `man install` downloads from GitHub (#991): a gzipped ustar archive of <topic>.txt files at its
# top level, as `tar tzf man/pages.tar.gz` lists.
#
#   tools/man-bundle.sh                  check the pages, rebuild docs/commands.md
#   tools/man-bundle.sh --check          check the pages and that docs/commands.md is current (a
#                                        host test); an archive older than the pages is only noted
#   tools/man-bundle.sh --archive        check the pages, rebuild both: for a release
#   tools/man-bundle.sh --check-archive  --check, and the archive must be current: the release gate
#   tools/man-bundle.sh --out FILE       check the pages, write their archive to FILE and change
#                                        nothing here (tools/man-install.sh)
#
# The committed archive is rebuilt for a release only (docs/releasing.md, step 0), not with every
# page: it is binary, so any two branches that rebuilt it would conflict. In between, `man install`
# gives the pages as last rebuilt; the firmware has the hash of the archive at its own commit, so
# the download is accepted all the same.
#
# docs/commands.md is generated from the pages by tools/man-docs.py (see there).
#
# A page is man/<topic>.txt: the topic is a command name (letters, digits, '-', '_'); it starts
# with "NAME" and a line "    <topic> - <one-line description>"; lines are at most 80 columns,
# no tabs, and the file ends with a newline.
#
# The archive is reproducible: names sorted, one date, owner and mode, so the same pages give
# the same tar bytes. --check compares those tar bytes with the committed archive inflated, not
# the gzip bytes: another gzip version may compress the same tar differently.
#
# The date is the archive's own: every entry carries the date of the commit the checkout was on
# when the pages last changed (`git log -1 --format=%ct`, or $SOURCE_DATE_EPOCH when set), so a
# page unpacked by hand (`tar xf`) is dated about when it was written, not 1970. It can't be the
# date of the commit that holds the archive: that commit doesn't exist yet when the archive is
# built, and the firmware is built with the archive's hash. While the pages are what the
# archive holds, its date is kept and a rebuild changes nothing; --check reads the date from
# the archive, needs no git (the pre-commit hook runs it on a copy of the staged files), and
# --check-archive refuses an archive with no date (0, as it was built before).

set -euo pipefail
[[ ${1:-} != --out || ${2:-} == /* ]] || set -- --out "$PWD/${2:-}"
cd "$(dirname "$0")/.."
# The pages in byte order, whatever the locale (en_US and C sort log.txt and log-*.txt apart).
export LC_COLLATE=C

mode=docs out=''
case ${1:-} in
    '') ;;
    --check) mode=check ;;
    --check-archive) mode=check-archive ;;
    --archive) mode=archive ;;
    --out) mode=out out=${2:?--out needs a file} ;;
    *) sed -n '/^#   tools\/man-bundle.sh /,/^#$/s/^# \{0,1\}//p' "$0" >&2; exit 2 ;;
esac

status=0
fail() { echo "$1" >&2; status=1; }

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

names=()
for f in man/*.txt; do
    [[ -e $f ]] || { fail "no pages in man/"; break; }
    [[ $f == man/index.txt ]] && continue       # the sections of docs/commands.md, not a page
    names+=("${f#man/}")
done
# Every page in one process: a few for each of 80-odd pages took seconds.
((${#names[@]} == 0)) || python3 -I -c '
import re, sys
bad = False
def fail(text):
    global bad
    bad = True
    print(text, file=sys.stderr)
for name in sys.argv[1:]:
    f, t = "man/" + name, name[:-4]
    if not re.fullmatch("[a-z0-9][a-z0-9_-]{0,31}", t):
        fail(f"{f}: the topic must be a command name")
    text = open(f, encoding="utf-8", errors="replace", newline="").read()
    lines = text.split("\n")
    if lines[0] != "NAME":
        fail(f"{f}: line 1 must be NAME")
    if len(lines) < 2 or not re.match(f"    {re.escape(t)} - .", lines[1]):
        fail(f"{f}: line 2 must be \x27    {t} - <description>\x27")
    if not text.endswith("\n"):
        fail(f"{f}: must end with a newline")
    for i, line in enumerate(lines, 1):
        if len(line) > 80:
            fail(f"{f}: line {i} is longer than 80 columns")
        if "\t" in line:
            fail(f"{f}: line {i} has a tab")
sys.exit(bad)
' "${names[@]}" || status=1
n=${#names[@]}
if [[ -f src/man/man.c ]]; then       # not in the pre-commit hook's copy
    most=$(sed -n 's/^#define MAN_KEEP_MAX *\([0-9]*\).*/\1/p' src/man/man.c)
    ((n <= ${most:?no MAN_KEEP_MAX in src/man/man.c})) ||
        fail "man/ has $n pages; 'man install' takes $most at most (MAN_KEEP_MAX in src/man/man.c)"
fi

# `man install` tells pages apart by a 32-bit FNV-1a hash of the topic (topic_hash() in
# src/man/man.c): two topics with one hash would make every install refuse the second as a copy.
if ((n)) && ! python3 -I -c '
import sys
seen = {}
for name in sys.argv[1:]:
    t = name[:-4]
    h = 2166136261
    for c in t.encode():
        h = ((h ^ c) * 16777619) & 0xFFFFFFFF
    if h in seen:
        sys.exit(f"man/{seen[h]}.txt and man/{t}.txt have the same topic hash: rename one")
    seen[h] = t
' "${names[@]}"; then
    status=1
fi

# The tar dated $1 (seconds since 1970), the same bytes for the same pages and date (the names
# are already in byte order).
build() {
    tar --sort=name --mtime="@$1" --owner=0 --group=0 --numeric-owner --mode=0644 \
        --format=ustar -cf "$tmp/pages.tar" -C man "${names[@]}"
}

# The date the committed archive carries: its first entry's (octal, bytes 136 to 147 of the
# header), which every entry has. Nothing when there is no archive or it can't be read.
archive_date() {
    local field
    gzip -t man/pages.tar.gz 2>/dev/null || return 0
    field=$(gzip -dc man/pages.tar.gz 2>/dev/null | head -c 148 | tail -c 12 | tr -d '\0 ') || true
    [[ $field =~ ^[0-7]+$ ]] && echo $((8#$field))
    return 0
}

# The date for an archive whose pages changed: the commit the checkout is on.
new_date() {
    local d=${SOURCE_DATE_EPOCH:-}
    [[ -n $d ]] || d=$(git log -1 --format=%ct HEAD 2>/dev/null) || d=
    if [[ ! $d =~ ^[1-9][0-9]*$ ]]; then
        echo "man-bundle: no date for the archive: not a git checkout with a commit, and" \
             "SOURCE_DATE_EPOCH isn't set to seconds since 1970" >&2
        return 1
    fi
    echo "$d"
}

day() { date -u -d "@$1" +%Y-%m-%d; }

# Is the archive these pages, with a date?
date=$(archive_date)
current=false
if ((n)) && [[ -n $date && $date -gt 0 ]]; then
    build "$date"
    gzip -dc man/pages.tar.gz 2>/dev/null | cmp -s - "$tmp/pages.tar" && current=true
fi

if [[ $mode == check* ]]; then
    if [[ -z $date ]]; then
        fail "man/pages.tar.gz is missing or damaged: run tools/man-bundle.sh --archive and commit it"
    elif [[ $date == 0 ]]; then
        fail "man/pages.tar.gz has no date: run tools/man-bundle.sh --archive and commit it"
    elif [[ $mode == check-archive ]] && ! $current; then
        fail "man/pages.tar.gz is out of date: run tools/man-bundle.sh --archive and commit it"
    fi
    if [[ $status == 0 ]] && $current; then
        echo "man: $n pages, archive current (dated $(day "$date"))"
    elif [[ $status == 0 ]]; then
        echo "man: $n pages; the archive is older than they are (a release rebuilds it)"
    fi
    python3 -I tools/man-docs.py --check || status=1
    exit $status
fi
[[ $status == 0 ]] || { echo "not rebuilt: fix the pages first" >&2; exit 1; }
if [[ $mode == out ]]; then
    $current || { date=$(new_date) && build "$date"; } || exit 1
    gzip -9n < "$tmp/pages.tar" > "$out"
    exit 0
fi
if [[ $mode == archive ]] && $current; then
    echo "man/pages.tar.gz: $n pages, unchanged (dated $(day "$date"))"
elif [[ $mode == archive ]]; then
    date=$(new_date) || exit 1
    build "$date"
    gzip -9n < "$tmp/pages.tar" > "$tmp/pages.tar.gz"
    mv "$tmp/pages.tar.gz" man/pages.tar.gz
    echo "man/pages.tar.gz: $n pages, $(wc -c < man/pages.tar.gz) bytes, dated $(day "$date")"
fi
python3 -I tools/man-docs.py || status=1
exit $status
