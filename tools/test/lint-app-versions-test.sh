#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# tools/lint-app-versions.py on a small repository of its own, with a branch of packages that pack.py made there,
# unsigned: an app in Lua and two programs in C (stand-ins), one with part of its source in the other's.
set -euo pipefail
top=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
d=$(mktemp -d)
trap 'rm -rf "$d"' EXIT
unset GITHUB_BASE_REF GITHUB_REF_NAME    # CI's, which would say what branch this is
export GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_SYSTEM=/dev/null
export GIT_AUTHOR_NAME=t GIT_AUTHOR_EMAIL=t@example.invalid GIT_COMMITTER_NAME=t GIT_COMMITTER_EMAIL=t@example.invalid
t=$d/t
mkdir -p "$t"/tools "$t"/apps/{note/bin,note/man,note/tests,kit,game} "$t"/sdk/{tests,examples} "$t/made/lic"
cp "$top/apps/pack.py" "$t/apps/"
cp "$top/tools/lint-app-versions.py" "$t/tools/"
cd "$t"
printf '%s\n' 'name: note' 'version: 1.2.0' 'about: notes' 'files: *.lua' > apps/note/PKG.in
echo 'print(1)' > apps/note/note.lua
echo '#!/bin/sh' > apps/note/bin/note
echo 'note' > apps/note/man/note.txt
echo 'test' > apps/note/tests/t.lua
echo 'read me' > apps/note/README.md
printf '%s\n' 'name: kit' 'version: 1.0.0' 'bin: kit made/kit' \
    'source: apps/kit/README.md=README.md sdk apps/kit/kit.c made/lic/=sdk/made' > apps/kit/PKG.in
printf '%s\n' 'name: game' 'version: 1.0.0' 'bin: game made/game' 'tree: made/lic' 'source: apps/game=.' \
    'source-with: kit' > apps/game/PKG.in
echo 'kit' > apps/kit/README.md
echo 'game' > apps/game/README.md
echo 'int kit;' > apps/kit/kit.c
echo 'int game;' > apps/game/game.c
echo 'int c;' > sdk/c.c
echo 'licences' > sdk/LICENCES.md
echo 'sdk' > sdk/README.md
echo 'int t;' > sdk/tests/t.c
echo 'int e;' > sdk/examples/e.c
git init -q -b main
git add apps sdk tools
git commit -qm one
echo 'a licence' > made/lic/LICENCE
echo 'a program' | tee made/kit > made/game

check() { tools/lint-app-versions.py "$@" > "$d/out" 2>&1; }
fail() { echo "lint-app-versions-test: $1"; cat "$d/out"; exit 1; }
passes() { check "${@:2}" || fail "$1: failed"; }
refused() {     # <what was done> <what it says>...
    if check packages; then fail "$1: passed"; fi
    for says in "${@:2}"; do
        grep -qF -- "$says" "$d/out" || fail "$1: doesn't say '$says'"
    done
}
back() { git checkout -q -- apps sdk; git clean -qfd apps sdk; }
version() { sed -i "s/^version: .*/version: $2/" "apps/$1/PKG.in"; }

# Nothing published.
passes 'no branch'
[[ $(cat "$d/out") == *'nothing published'* && $(wc -l < "$d/out") == 1 ]] || fail "no branch: not said in one line"
if check packages; then fail "a ref that was named and isn't there: passed"; fi

# Publish: what pack.py makes, on a branch of its own.
apps/pack.py --out "$d/repo" kit > /dev/null
apps/pack.py --out "$d/repo" game note > /dev/null
publish() {
    local index=$d/index f
    rm -f "$index"
    for f in "$d"/repo/*; do
        GIT_INDEX_FILE=$index git update-index --add --cacheinfo "100644,$(git hash-object -w "$f"),${f##*/}"
    done
    git update-ref refs/heads/packages "$(git commit-tree -m packages "$(GIT_INDEX_FILE=$index git write-tree)")"
}
publish
passes 'as published' packages
grep -q '3 apps as published' "$d/out" || fail "as published: not all compared"
git update-ref refs/remotes/origin/packages packages
passes 'the default ref'
grep -q '3 apps as published' "$d/out" || fail "the default ref isn't used"
# Without anything built, as in CI.
mv made "$d/made"
passes 'nothing built' packages
mv "$d/made" made

# Changed, without a new number.
echo 'print(2)' > apps/note/note.lua
refused 'a changed file' 'note: 1.2.0 is published' apps/note/note.lua
for v in 1.2.1 1.3 2.0.0; do
    version note "$v"
    passes "a changed file with $v" packages
done
version note 1.1.9
refused 'a lower number' 'note: 1.1.9 is lower than the published 1.2.0'
back
version note 1.2
echo 'print(2)' > apps/note/note.lua
refused 'the same number written shorter' 'note: 1.2 is published'
back
sed -i 's/^about: .*/about: more notes/' apps/note/PKG.in
refused 'another about line' "PKG.in's about"
back
echo 'x' > apps/note/extra.lua && git add apps/note/extra.lua
refused 'a new file' apps/note/extra.lua
git rm -qf apps/note/extra.lua
git rm -q apps/note/man/note.txt
refused 'a file gone' man/note.txt
git reset -q HEAD apps && back

# What isn't in the archive.
echo 'other' > apps/note/tests/t.lua
echo 'other' > apps/note/README.md
echo 'other' > apps/game/README.md
echo 'other' > sdk/README.md
echo 'int t2;' > sdk/tests/t.c
echo 'int e2;' > sdk/examples/e.c
passes 'tests and documents' packages
back

# Programs: their sources, and the other source package's.
echo 'int game = 1;' > apps/game/game.c
refused "a program's source" 'game: 1.0.0 is published' game.c
if grep -q '^lint-app-versions: kit:' "$d/out"; then fail "a game's source counted for kit"; fi
version game 1.0.1
passes "a program's source with a new number" packages
back
echo 'int c = 1;' > sdk/c.c
refused 'the shared source' 'game: 1.0.0' 'kit: 1.0.0' sdk/c.c
version kit 1.0.1
version game 1.0.1
passes 'the shared source with new numbers' packages
back
echo 'other licences' > sdk/LICENCES.md
refused 'the licences' sdk/LICENCES.md
back
echo 'int kit = 1;' > apps/kit/kit.c
refused "the other program's own source" 'kit: 1.0.0'
if grep -q '^lint-app-versions: game:' "$d/out"; then fail "kit's own source counted for game"; fi
back

# A later publish: an older number still passes with its own contents (a release branch), and the newest counts.
version note 1.3.0
echo 'print(3)' > apps/note/note.lua
apps/pack.py --out "$d/repo" note > /dev/null
publish
passes 'the newest' packages
back
passes 'an older published number with its contents' packages
echo 'print(4)' > apps/note/note.lua
refused 'an older published number, changed' 'note: 1.2.0 is published' 'The newest published is 1.3.0'
back

# A release branch, and a pull request into one: nothing is compared.
echo 'print(4)' > apps/note/note.lua
GITHUB_BASE_REF=release/1 passes 'a pull request into a release branch' packages
grep -q 'nothing compared' "$d/out" || fail "a release branch: not said"
GITHUB_REF_NAME=release/1 passes "a release branch's push" packages
git checkout -q -b release/1
passes 'a release branch' packages
git checkout -q main
back

# An app that isn't published yet.
rm "$d"/repo/note-*
publish
echo 'print(2)' > apps/note/note.lua
passes 'an app not published' packages
grep -q 'not published yet: note' "$d/out" || fail "an app not published: not said"
back

# Versions in a form it doesn't know.
version note 1.2-rc1
refused "PKG.in's version" "its version isn't one"
back
cp "$d/repo/game-1.0.0.tgz" "$d/repo/game-1.0.0b.tgz"
publish
refused "a published name's version" 'game-1.0.0b.tgz: not a name with a version'

echo "lint-app-versions-test: ok"
