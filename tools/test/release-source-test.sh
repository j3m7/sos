#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of tools/release/source.sh, in a scratch repository of its own (a copy of the script and
# five stand-in submodules): the archive holds the committed tree and each submodule at its pin,
# never an ignored or untracked file, is the same bytes when made again, and nothing is written
# when a submodule is at another commit, has changes or is missing. Exits with the number of
# failed checks.
#
# Usage: tools/test/release-source-test.sh

set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
failed=0
export GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1
export GIT_AUTHOR_NAME=t GIT_AUTHOR_EMAIL=t@t GIT_COMMITTER_NAME=t GIT_COMMITTER_EMAIL=t@t
export GIT_CONFIG_COUNT=3 GIT_CONFIG_KEY_0=init.defaultBranch GIT_CONFIG_VALUE_0=main
export GIT_CONFIG_KEY_1=commit.gpgsign GIT_CONFIG_VALUE_1=false
export GIT_CONFIG_KEY_2=protocol.file.allow GIT_CONFIG_VALUE_2=always
unset WOLFSSL_ROOT WOLFSSH_ROOT SDCARD_ROOT LUA_ROOT ZLIB_ROOT
q() { "$@" >/dev/null 2>&1; }
T=v0.1.0-rc.9
fail() { echo "FAIL: $1"; failed=$((failed + 1)); }

# The libraries, each a repository with two commits.
for s in wolfssl wolfssh sdcard lua zlib; do
    q git init -q "$tmp/up/$s"
    echo "$s one" > "$tmp/up/$s/README"
    q git -C "$tmp/up/$s" add -A
    q git -C "$tmp/up/$s" commit -qm one
done
repo=$tmp/repo
mkdir -p "$repo/tools/release"
cp "$root/tools/release/source.sh" "$repo/tools/release/"
q git init -q "$repo"
for s in wolfssl wolfssh sdcard lua zlib; do
    q git -C "$repo" submodule add "$tmp/up/$s" "lib/$s"
done
echo "local.cmake" > "$repo/.gitignore"
echo 'set(SOS_WIFI_PASSWORD "secret")' > "$repo/local.cmake"
echo "int main;" > "$repo/main.c"
q git -C "$repo" add -A
q git -C "$repo" commit -qm sos
echo "untracked" > "$repo/notes.txt"
src="$repo/tools/release/source.sh"
out=$tmp/out

# A library moves on upstream; the tree still pins the first commit.
echo "wolfssl two" > "$tmp/up/wolfssl/README"
q git -C "$tmp/up/wolfssl" commit -qam two

if ! "$src" "$T" "$out" >"$tmp/log" 2>&1; then
    fail "an archive of a clean tree: $(cat "$tmp/log")"
fi
a=$out/sos-$T-source.tar.gz
list=$(tar -tzf "$a" 2>/dev/null)
for want in main.c .gitmodules tools/release/source.sh lib/wolfssl/README lib/zlib/README; do
    grep -qx "sos-$T-source/$want" <<<"$list" || fail "the archive has no $want"
done
for not in local.cmake notes.txt; do
    ! grep -q "/$not\$" <<<"$list" || fail "the archive holds $not"
done
[[ $(tar -xzOf "$a" "sos-$T-source/lib/wolfssl/README") == "wolfssl one" ]] ||
    fail "lib/wolfssl isn't at its pin"
[[ $(gzip -dc "$a" | git get-tar-commit-id) == $(git -C "$repo" rev-parse HEAD) ]] ||
    fail "the archive doesn't record the commit"
sum=$(sha256sum < "$a")
sleep 1
q "$src" "$T" "$out"
[[ $(sha256sum < "$a") == "$sum" ]] || fail "the archive isn't the same bytes made again"

# refuse <description>: source.sh exits 1 and writes nothing.
refuse() {
    rm -rf "$out"
    if "$src" "$T" "$out" >"$tmp/log" 2>&1; then
        fail "$1: it made an archive"
    elif [[ -e $out/sos-$T-source.tar.gz ]]; then
        fail "$1: it left an archive"
    fi
}
q git -C "$repo/lib/wolfssl" pull -q origin HEAD
refuse "a submodule at another commit than its pin"
q git -C "$repo/lib/wolfssl" checkout -q HEAD~1
echo "changed" > "$repo/lib/lua/README"
refuse "a submodule with changes"
q git -C "$repo/lib/lua" checkout -q -- README
mv "$repo/lib/zlib" "$tmp/zlib-away"; mkdir "$repo/lib/zlib"
refuse "a submodule not checked out"
rmdir "$repo/lib/zlib"; mv "$tmp/zlib-away" "$repo/lib/zlib"
ZLIB_ROOT=$repo/lib/zlib/.. refuse "an override that isn't a checkout of its own"
if ! ZLIB_ROOT=$tmp/up/zlib "$src" "$T" "$out" >"$tmp/log" 2>&1; then
    fail "an override at the pinned commit: $(cat "$tmp/log")"
fi

[[ $failed -eq 0 ]] && echo "release source: all checks passed"
exit "$failed"
