#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of tools/man-bundle.sh, on a copy of the pages in a temporary directory. The everyday run
# and --check leave man/pages.tar.gz alone and accept one older than the pages; --check-archive
# (a release's) refuses it; --out writes the pages' archive elsewhere. The date --archive gives:
# one for every entry; --check-archive needs no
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

# The committed archive may be older than the pages: --check passes, without git. It is dated (one
# date, not 1970).
out=$(bundle --check) || fail "the committed pages, no git: $out"
d=$(dates)
[[ $d =~ ^[1-9][0-9]*$ ]] || fail "the committed archive's dates: $d"

# From here, an archive that is current.
out=$(SOURCE_DATE_EPOCH=1750000000 bundle --archive) || fail "--archive: $out"
out=$(bundle --check-archive) || fail "a current archive, no git: $out"
d=$(dates)
[[ $d =~ ^[1-9][0-9]*$ ]] || fail "the current archive's dates: $d"
[[ $out == *"(dated $(date -u -d "@$d" +%Y-%m-%d))"* ]] || fail "--check-archive doesn't say the date: $out"

# Nothing changed: nothing rewritten, git or not.
before=$(sum)
out=$(bundle --archive) || fail "a rebuild with nothing changed: $out"
[[ $out == *unchanged* && $(sum) == "$before" ]] || fail "an unchanged rebuild rewrote it: $out"

# A page changed: the everyday run and --check pass and leave the archive alone; --check-archive
# refuses; --out has the new page, and this archive stays; with no commit and no SOURCE_DATE_EPOCH there is no date,
# and the archive stays as it was.
printf '    One more line.\n' >> man/tar.txt
out=$(bundle) || fail "a changed page, the everyday run: $out"
out=$(bundle --check) || fail "a changed page, --check: $out"
[[ $out == *"older than they are"* ]] || fail "--check doesn't say the archive is older: $out"
out=$(bundle --check-archive) && fail "--check-archive passed with a changed page"
[[ $out == *"out of date"* ]] || fail "a changed page, --check-archive: $out"
out=$(cd "$tmp" && SOURCE_DATE_EPOCH=1800000000 bash "$w/tools/man-bundle.sh" --out out.tgz 2>&1) ||
    fail "--out: $out"
tar -xzOf "$tmp/out.tgz" tar.txt | cmp -s - man/tar.txt || fail "--out hasn't the changed page"
[[ $(sum) == "$before" ]] || fail "the everyday run, a check or --out rewrote the archive"
out=$(bundle --archive) && fail "rebuilt with no date to give"
[[ $out == *"no date for the archive"* && $(sum) == "$before" ]] ||
    fail "no date to give: $out"
out=$(SOURCE_DATE_EPOCH=0 bundle --archive) && fail "rebuilt with SOURCE_DATE_EPOCH=0"
[[ $(sum) == "$before" ]] || fail "SOURCE_DATE_EPOCH=0 rewrote the archive"

# SOURCE_DATE_EPOCH dates it; the same pages and date give the same tar.
out=$(SOURCE_DATE_EPOCH=1800000000 bundle --archive) || fail "SOURCE_DATE_EPOCH: $out"
[[ $(dates) == 1800000000 ]] || fail "SOURCE_DATE_EPOCH: dated $(dates)"
[[ $out == *"dated 2027-01-15"* ]] || fail "the rebuild doesn't say the date: $out"
out=$(bundle --check-archive) || fail "the archive just built isn't current: $out"
gzip -dc man/pages.tar.gz > "$tmp/first.tar"
rm man/pages.tar.gz
SOURCE_DATE_EPOCH=1800000000 bundle --archive >/dev/null
gzip -dc man/pages.tar.gz | cmp -s - "$tmp/first.tar" || fail "the same pages and date, another tar"

# In a checkout: the date of the commit it is on, and kept while the pages stay as they are.
if command -v git >/dev/null; then
    if ! { git init -q . && git add -A &&
            GIT_COMMITTER_DATE='1790000000 +0000' GIT_AUTHOR_DATE='1790000000 +0000' \
                git -c user.name=t -c user.email=t@example.invalid -c commit.gpgsign=false \
                    commit -q --no-verify -m one; }; then
        fail "git commit"
    fi
    out=$(bundle --archive) || fail "in a checkout, nothing changed: $out"
    [[ $(dates) == 1800000000 ]] || fail "a commit alone changed the date to $(dates)"
    printf '    And another.\n' >> man/tar.txt
    out=$(bundle --archive) || fail "in a checkout, a page changed: $out"
    [[ $(dates) == 1790000000 ]] || fail "in a checkout: dated $(dates), not the commit's"
    out=$(bundle --check-archive) || fail "in a checkout, after the rebuild: $out"
else
    echo "note: no git on this host: the commit's date isn't checked"
fi

# A damaged archive, and none: --check refuses both.
cp man/pages.tar.gz "$tmp/good.tgz"
head -c 5000 "$tmp/good.tgz" > man/pages.tar.gz
out=$(bundle --check) && fail "--check passed a damaged archive"
[[ $out == *"missing or damaged"* ]] || fail "a damaged archive: $out"
rm man/pages.tar.gz
out=$(bundle --check) && fail "--check passed with no archive"
[[ $out == *"missing or damaged"* ]] || fail "no archive: $out"
cp "$tmp/good.tgz" man/pages.tar.gz

# An archive with no date, as it was built before: refused, and a rebuild dates it.
export LC_COLLATE=C                     # the pages in byte order, as the script takes them
pages=()
for f in man/*.txt; do
    [[ $f == man/index.txt ]] || pages+=("${f#man/}")
done
tar --sort=name --mtime=@0 --owner=0 --group=0 --numeric-owner --mode=0644 --format=ustar \
    -cf "$tmp/zero.tar" -C man "${pages[@]}"
gzip -9n < "$tmp/zero.tar" > man/pages.tar.gz
out=$(bundle --check-archive) && fail "--check-archive passed an archive with no date"
[[ $out == *"has no date"* ]] || fail "an archive with no date, --check-archive: $out"
out=$(SOURCE_DATE_EPOCH=1800000001 bundle --archive) || fail "an archive with no date, rebuilt: $out"
[[ $(dates) == 1800000001 ]] || fail "an archive with no date, rebuilt: dated $(dates)"

[[ $failed -eq 0 ]] && echo "man-bundle-test: all checks passed"
exit "$failed"
