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
mkdir -p "$t"/{perm-soak-old45678,perm-soak-new45678,perm-soak-used5678,perm-soak-dev1,test_make.abcdef,sos-run-x2345678,mine,tmp.abcdefghij}
touch "$t"/{sos-ext4-abcdef,sos-ext4-newdef,sos-ext4-debug.img,sos_test_tar_abcdef.arc,pr-ready.abcdef,pr-ready-notes,perm-soak-old45678/big,perm-soak-used5678/put0,mine/perm-soak-in345678}
ln -s "$t/mine" "$t/perm-soak-link5678"
find "$t" -mindepth 1 -depth ! -name '*-new*' ! -name put0 -exec touch -h -d '2 days ago' {} +
TMPDIR=$t "$root/tools/clean-tmp.sh" || fail "status $?"
got=$(cd "$t" && find . -mindepth 1 | LC_ALL=C sort | tr '\n' ' ')
want="./mine ./mine/perm-soak-in345678 ./perm-soak-dev1 ./perm-soak-link5678 ./perm-soak-new45678 ./perm-soak-used5678 ./perm-soak-used5678/put0 "
want+="./pr-ready-notes ./sos-ext4-debug.img ./sos-ext4-newdef ./tmp.abcdefghij "
[[ $got == "$want" ]] || fail "left: $got"
if [[ $failed -eq 0 ]]; then
    echo "clean tmp: all passed"
fi
exit "$failed"
