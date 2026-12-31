#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of tools/clean-tmp.sh in a directory of its own. Exits with the number of failed checks.
#
# Usage: tools/test/clean-tmp-test.sh

set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
failed=0
fail() { echo "FAIL: $*"; failed=$((failed + 1)); }
t="$tmp/a b"
mkdir -p "$t"/{perm-soak-old,perm-soak-new,perm-soak-used,test_make.abcdef,sos-run-x,mine,tmp.abcdefghij}
touch "$t"/{sos-ext4-abcdef,sos-ext4-new,pr-ready.abcdef,pr-ready-notes,perm-soak-old/big,perm-soak-used/put0,mine/perm-soak-in}
ln -s "$t/mine" "$t/perm-soak-link"
find "$t" -mindepth 1 -depth ! -name '*-new' ! -name put0 -exec touch -h -d '2 days ago' {} +
TMPDIR=$t "$root/tools/clean-tmp.sh" || fail "status $?"
got=$(cd "$t" && find . -mindepth 1 | LC_ALL=C sort | tr '\n' ' ')
want="./mine ./mine/perm-soak-in ./perm-soak-link ./perm-soak-new ./perm-soak-used ./perm-soak-used/put0 "
want+="./pr-ready-notes ./sos-ext4-new ./tmp.abcdefghij "
[[ $got == "$want" ]] || fail "left: $got"
if [[ $failed -eq 0 ]]; then
    echo "clean tmp: all passed"
fi
exit "$failed"
