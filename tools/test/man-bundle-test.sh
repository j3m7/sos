#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of the date tools/man-bundle.sh gives man/pages.tar.gz, on a copy of the pages in a
# temporary directory: the committed archive has a date, one for every entry; --check needs no
# git and refuses an archive with no date; a rebuild with nothing changed changes nothing;
# changed pages take the date of the commit the checkout is on, or $SOURCE_DATE_EPOCH, and
# without either the archive is left as it was. Exits with the number of failed checks.
#
# Usage: tools/test/man-bundle-test.sh

set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
failed=0
fail() { echo "FAIL: $*"; failed=$((failed + 1)); }

w=$tmp/w
mkdir -p "$w/tools" "$w/docs"
cp -R "$root/man" "$w/man"
cp "$root/docs/commands.md" "$w/docs/"
cp "$root/tools/man-bundle.sh" "$root/tools/man-docs.py" "$w/tools/"
cd "$w" || exit 99
unset SOURCE_DATE_EPOCH
# No repository above the copy, wherever the temporary directory is.
export GIT_CEILING_DIRECTORIES=$tmp

bundle() { bash tools/man-bundle.sh "$@" 2>&1; }
sum() { sha256sum man/pages.tar.gz | cut -d' ' -f1; }
# The dates in the archive, one line per distinct date (seconds since 1970).
dates() {
    python3 -I -c '
import sys, tarfile
with tarfile.open(sys.argv[1]) as t:
    print(*sorted({m.mtime for m in t}), sep="\n")' man/pages.tar.gz
}

# The committed archive: current, without git, and dated (one date, not 1970).
out=$(bundle --check) || fail "the committed archive, no git: $out"
d=$(dates)
[[ $d =~ ^[1-9][0-9]*$ ]] || fail "the committed archive's dates: $d"
[[ $out == *"(dated $(date -u -d "@$d" +%Y-%m-%d))"* ]] || fail "--check doesn't say the date: $out"

# Nothing changed: nothing rewritten, git or not.
before=$(sum)
out=$(bundle) || fail "a rebuild with nothing changed: $out"
[[ $out == *unchanged* && $(sum) == "$before" ]] || fail "an unchanged rebuild rewrote it: $out"

# A page changed: --check refuses; with no commit and no SOURCE_DATE_EPOCH there is no date,
# and the archive stays as it was.
printf '    One more line.\n' >> man/tar.txt
out=$(bundle --check) && fail "--check passed with a changed page"
[[ $out == *"out of date"* ]] || fail "a changed page, --check: $out"
out=$(bundle) && fail "rebuilt with no date to give"
[[ $out == *"no date for the archive"* && $(sum) == "$before" ]] ||
    fail "no date to give: $out"
out=$(SOURCE_DATE_EPOCH=0 bundle) && fail "rebuilt with SOURCE_DATE_EPOCH=0"
[[ $(sum) == "$before" ]] || fail "SOURCE_DATE_EPOCH=0 rewrote the archive"

# SOURCE_DATE_EPOCH dates it; the same pages and date give the same tar.
out=$(SOURCE_DATE_EPOCH=1800000000 bundle) || fail "SOURCE_DATE_EPOCH: $out"
[[ $(dates) == 1800000000 ]] || fail "SOURCE_DATE_EPOCH: dated $(dates)"
[[ $out == *"dated 2027-01-15"* ]] || fail "the rebuild doesn't say the date: $out"
out=$(bundle --check) || fail "the archive just built isn't current: $out"
gzip -dc man/pages.tar.gz > "$tmp/first.tar"
rm man/pages.tar.gz
SOURCE_DATE_EPOCH=1800000000 bundle >/dev/null
gzip -dc man/pages.tar.gz | cmp -s - "$tmp/first.tar" || fail "the same pages and date, another tar"

# In a checkout: the date of the commit it is on, and kept while the pages stay as they are.
if command -v git >/dev/null; then
    if ! { git init -q . && git add -A &&
            GIT_COMMITTER_DATE='1790000000 +0000' GIT_AUTHOR_DATE='1790000000 +0000' \
                git -c user.name=t -c user.email=t@example.invalid -c commit.gpgsign=false \
                    commit -q --no-verify -m one; }; then
        fail "git commit"
    fi
    out=$(bundle) || fail "in a checkout, nothing changed: $out"
    [[ $(dates) == 1800000000 ]] || fail "a commit alone changed the date to $(dates)"
    printf '    And another.\n' >> man/tar.txt
    out=$(bundle) || fail "in a checkout, a page changed: $out"
    [[ $(dates) == 1790000000 ]] || fail "in a checkout: dated $(dates), not the commit's"
    out=$(bundle --check) || fail "in a checkout, after the rebuild: $out"
else
    echo "note: no git on this host: the commit's date isn't checked"
fi

# An archive with no date, as it was built before: refused, and a rebuild dates it.
export LC_COLLATE=C                     # the pages in byte order, as the script takes them
pages=()
for f in man/*.txt; do
    [[ $f == man/index.txt ]] || pages+=("${f#man/}")
done
tar --sort=name --mtime=@0 --owner=0 --group=0 --numeric-owner --mode=0644 --format=ustar \
    -cf "$tmp/zero.tar" -C man "${pages[@]}"
gzip -9n < "$tmp/zero.tar" > man/pages.tar.gz
out=$(bundle --check) && fail "--check passed an archive with no date"
[[ $out == *"has no date"* ]] || fail "an archive with no date, --check: $out"
out=$(SOURCE_DATE_EPOCH=1800000001 bundle) || fail "an archive with no date, rebuilt: $out"
[[ $(dates) == 1800000001 ]] || fail "an archive with no date, rebuilt: dated $(dates)"

[[ $failed -eq 0 ]] && echo "man-bundle-test: all checks passed"
exit "$failed"
