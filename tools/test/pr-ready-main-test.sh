#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of tools/pr-ready.sh: what its "main merged" line says when main has moved, and that it fails when
# the checkout changes under it. In a small repository where every other check is a stub that passes.
# Exits with the number of failed checks.
#
# Usage: tools/test/pr-ready-main-test.sh

set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
failed=0
fail() { echo "FAIL: $*"; failed=$((failed + 1)); }
export GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_SYSTEM=/dev/null TMPDIR=$tmp
export GIT_AUTHOR_NAME=t GIT_AUTHOR_EMAIL=t@t GIT_COMMITTER_NAME=t GIT_COMMITTER_EMAIL=t@t
unset GIT_DIR GIT_WORK_TREE GIT_INDEX_FILE

mkdir -p "$tmp"/bin "$tmp"/r/{tools,tests,src,docs,lib/a}
printf '#!/bin/sh\nexit 0\n' | tee "$tmp/bin/just" "$tmp"/r/tools/{test-changed.py,tidy-changed.sh} >/dev/null
cd "$tmp/r" || exit 1
cp "$root/tools/pr-ready.sh" "$root/tools/clean-tmp.sh" tools/
chmod +x "$tmp/bin/just" tools/*
PATH=$tmp/bin:$PATH
for f in src/a.c src/b.c lib/a/README.md tests/CMakeLists.txt docs/a.md CMakeLists.txt; do
    seq 20 >"$f"
done
git init -q -b main . && git add . && git commit -qm base || exit 1
base=$(git rev-parse HEAD)

# main_moved <what> <PASS|WARN|FAIL> <text in the line> <main's change> <the branch's change>:
# each change is a command run in the tree; pr-ready's status must match (1 on FAIL).
main_moved() {
    local out line rc=0 want=0
    git checkout -q -B upstream "$base" && eval "$4" && git add -A
    git commit -q --allow-empty -m main && git update-ref refs/remotes/origin/main HEAD
    git checkout -q -B work "$base" && eval "$5" && git add -A && git commit -qm work
    out=$(tools/pr-ready.sh --quick --no-fetch 2>&1) || rc=$?
    line=$(grep 'main merged' <<<"$out")
    [[ $2 == FAIL ]] && want=1
    [[ $line == "$2 "*"$3"* && $rc == "$want" ]] || fail "$1: status $rc (want $want), '$line'"
    if grep -q 'just lint' <<<"$out"; then out=1; else out=0; fi
    [[ $out == $((1 - want)) ]] || fail "$1: checks ran: $out, though main must come first: $want"
}
# shellcheck disable=SC2329  # called through main_moved's eval
top() { sed -i '1s/$/ top/' "$1"; }
# shellcheck disable=SC2329  # called through main_moved's eval
end() { sed -i '20s/$/ end/' "$1"; }
main_moved "other files"          WARN "in other files"         "top src/a.c" "end src/b.c"
main_moved "a shared test list"   WARN "tests/CMakeLists.txt"   "top tests/CMakeLists.txt" "end tests/CMakeLists.txt"
main_moved "a shared document"    WARN "docs/a.md"              "top docs/a.md" "end docs/a.md"
main_moved "a conflict in it"     FAIL "they conflict"          "echo x >docs/a.md" "echo y >docs/a.md"
main_moved "a shared source"      FAIL "both changed src/a.c:"  "top src/a.c" "end src/a.c"
main_moved "a library's document" WARN "lib/a/README.md"        "top lib/a/README.md" "end lib/a/README.md"
main_moved "the build file"       FAIL "both changed CMakeLists.txt:" "top CMakeLists.txt" "end CMakeLists.txt"
main_moved "a source and a test list" FAIL "both changed src/a.c:" \
    "top src/a.c; top tests/CMakeLists.txt" "end src/a.c; end tests/CMakeLists.txt"
main_moved "a source moved on main" FAIL "src/a.c" "git mv src/a.c src/c.c" "end src/a.c"
git update-ref refs/remotes/origin/main "$base"
out=$(tools/pr-ready.sh --quick --no-fetch 2>&1) || fail "main is in the branch: exit $?"
grep -q '^PASS  main merged' <<<"$out" || fail "main is in the branch: $out"

# The checkout changes while it runs, during `just lint`: nothing counts, whatever the checks said.
changed_by() {
    local out rc=0
    # shellcheck disable=SC2016  # the stub's own $1
    printf '#!/bin/sh\n[ "$1" = lint ] || exit 0\n%s\n' "$2" >"$tmp/bin/just"
    out=$(tools/pr-ready.sh --quick --no-fetch 2>&1) || rc=$?
    [[ $rc == "$3" ]] || fail "$1: status $rc (want $3)"
    ! grep -q 'fatal' <<<"$out" || fail "$1: $out"
    [[ $3 == 0 ]] || grep -q '^FAIL  checkout left alone' <<<"$out" || fail "$1: $out"
}
changed_by "touched only"   "touch src/a.c"                                    0
changed_by "a new commit"   "git commit -q --allow-empty -m more"              1
changed_by "an edit"        "echo more >>src/a.c"                              1
changed_by "edited already" "true"                                             0
changed_by "a second edit"  "echo again >>src/a.c"                             1
changed_by "a new file"     "echo new >src/new.c"                              1
changed_by "there already"  "touch src/new.c"                                  0
changed_by "an edit in it"  "echo more >>src/new.c"                            1
git add src/a.c
changed_by "a staged edit"  "echo again >>src/a.c; git add src/a.c"            1
ln -s nowhere link
changed_by "a dangling link" "true"                                            0
changed_by "a link moved"   "ln -sfn elsewhere link"                           1
echo local.cmake >.git/info/exclude
echo one >local.cmake
changed_by "local settings" "echo two >local.cmake"                            1
changed_by "settled"        "true"                                             0

((failed)) || echo "pr-ready, main moved and the checkout changed: passed"
exit "$failed"
