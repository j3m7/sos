#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of `tools/worktree.sh drop` (#479): a merged branch's worktree with modified or untracked
# files is refused unless --force; a clean one, and one with only lib/zlib initialized, is
# removed. It runs in a scratch repository of its own (a copy of the script inside it, an
# origin, a submodule), never in this checkout or its worktrees. Exits with the number of
# failed checks.
#
# Usage: tools/test/worktree-drop-test.sh

set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
failed=0

# A git of its own: no global settings, an author, file:// submodules allowed.
export GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1
export GIT_AUTHOR_NAME=t GIT_AUTHOR_EMAIL=t@t GIT_COMMITTER_NAME=t GIT_COMMITTER_EMAIL=t@t
export GIT_CONFIG_COUNT=2 GIT_CONFIG_KEY_0=protocol.file.allow GIT_CONFIG_VALUE_0=always
export GIT_CONFIG_KEY_1=init.defaultBranch GIT_CONFIG_VALUE_1=main
export SOS_WORKTREES_CONF=$tmp/absent.conf
q() { "$@" >/dev/null 2>&1; }
# drop runs `just --yes clean-all` in the worktree; just looks for a justfile in the parent
# directories too, so a stand-in that does nothing keeps it away from any real checkout.
mkdir -p "$tmp/bin"
printf '#!/bin/sh\nexit 0\n' > "$tmp/bin/just"
chmod +x "$tmp/bin/just"
export PATH=$tmp/bin:$PATH

# The submodule, the origin, and the main checkout with tools/worktree.sh and lib/zlib.
q git init "$tmp/zlib"
echo z > "$tmp/zlib/z.c"
q git -C "$tmp/zlib" add z.c
q git -C "$tmp/zlib" commit -m z
q git init --bare "$tmp/origin.git"
main=$tmp/main
q git clone "$tmp/origin.git" "$main"
mkdir -p "$main/tools"
cp "$root/tools/worktree.sh" "$main/tools/"
printf 'build-*/\n' > "$main/.gitignore"
echo a > "$main/a.txt"
q git -C "$main" add -A
q git -C "$main" submodule add "$tmp/zlib" lib/zlib
q git -C "$main" commit -m base
q git -C "$main" push origin main
wt=$main/tools/worktree.sh

# merged <branch>: a worktree for it at $tmp/wt/<branch> with lib/zlib initialized, one commit
# merged into origin/main.
merged() {
    local d=$tmp/wt/$1
    q git -C "$main" worktree add -b "$1" "$d" origin/main
    q git -C "$d" submodule update --init lib/zlib
    echo "$1" > "$d/$1.txt"
    q git -C "$d" add "$1.txt"
    q git -C "$d" commit -m "$1"
    q git -C "$d" push origin "$1:main"
}

# drop <expected status> <text expected in the output> <description> <branch> [--force]
drop() {
    local want=$1 text=$2 what=$3 out status=0
    shift 3
    out=$(timeout 60 "$wt" drop "$@" 2>&1) || status=$?
    if [[ $status -ne $want || $out != *"$text"* ]]; then
        echo "FAIL: $what: status $status (wanted $want), output:"
        echo "$out" | sed 's/^/    /'
        failed=$((failed + 1))
    fi
}
gone() {        # gone <description> <branch>: its worktree and branch are gone
    if [[ -e $tmp/wt/$2 ]] || git -C "$main" rev-parse -q --verify "refs/heads/$2" >/dev/null; then
        echo "FAIL: $1: $tmp/wt/$2 or branch $2 is still there"
        failed=$((failed + 1))
    fi
}
kept() {        # kept <description> <file>: the file is still there
    if [[ ! -e $2 ]]; then
        echo "FAIL: $1: $2 is gone"
        failed=$((failed + 1))
    fi
}

# Clean, with lib/zlib initialized and an ignored build directory: removed without --force.
merged clean
mkdir -p "$tmp/wt/clean/build-x" && echo o > "$tmp/wt/clean/build-x/out.o"
drop 0 "dropped" "a clean merged worktree" clean
gone "a clean merged worktree" clean

# A modified tracked file: refused, and nothing is touched.
merged modified
echo changed >> "$tmp/wt/modified/a.txt"
drop 1 "has modified or untracked files" "a modified file" modified
drop 1 "a.txt" "the file is named" modified
kept "a modified file" "$tmp/wt/modified/a.txt"
drop 0 "dropped" "a modified file, --force" modified --force
gone "a modified file, --force" modified

# An untracked file: refused too.
merged untracked
echo note > "$tmp/wt/untracked/notes.txt"
drop 1 "notes.txt" "an untracked file" untracked
kept "an untracked file" "$tmp/wt/untracked/notes.txt"
drop 0 "dropped" "an untracked file, --force" untracked --force
gone "an untracked file, --force" untracked

# A change inside lib/zlib counts.
merged subdirty
echo x >> "$tmp/wt/subdirty/lib/zlib/z.c"
drop 1 "lib/zlib" "a modified submodule" subdirty
drop 0 "dropped" "a modified submodule, --force" subdirty --force

# Not merged: refused as before, whatever the worktree holds.
q git -C "$main" worktree add -b unmerged "$tmp/wt/unmerged" origin/main
echo u > "$tmp/wt/unmerged/u.txt"
q git -C "$tmp/wt/unmerged" add u.txt
q git -C "$tmp/wt/unmerged" commit -m u
drop 1 "isn't merged into origin/main" "an unmerged branch" unmerged
drop 0 "dropped" "an unmerged branch, --force" unmerged --force

if [[ $failed -eq 0 ]]; then
    echo "worktree drop: all checks passed"
fi
exit "$failed"
