#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of tools/tidy-changed.sh: which sources a change checks, in a small repository with a
# tools/tidy.sh that only prints its arguments. Exits with the number of failed checks.
#
# Usage: tools/test/tidy-changed-test.sh

set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
failed=0
fail() { echo "FAIL: $*"; failed=$((failed + 1)); }
export GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_SYSTEM=/dev/null
unset GIT_DIR GIT_WORK_TREE GIT_INDEX_FILE

mkdir -p "$tmp"/{tools,tests,src/a}
cd "$tmp" || exit 1
cp "$root/tools/tidy-changed.sh" tools/
printf '#!/bin/sh\necho "TIDY:$*"\n' >tools/tidy.sh
chmod +x tools/tidy.sh
touch src/a/{x,y}.c src/a/x.h tools/tidy-reads.py
printf 'add_executable(sos\n    src/a/x.c\n)\n' >CMakeLists.txt
echo 'project(t C)' >tests/CMakeLists.txt
git init -q . && git add .
commit() { git -c user.name=t -c user.email=t@t commit -qam "$1"; }
commit base || exit 1
base=$(git rev-parse HEAD)

# checks <what> <tidy.sh's arguments, or none>: for the change in the tree; then the tree back.
checks() {
    local out got
    git add -A && commit "$1"
    out=$(tools/tidy-changed.sh "$base" 2>&1) || fail "$1: exit $?: $out"
    got=$(sed -n 's/^TIDY://p' <<<"$out")
    grep -q '^TIDY:' <<<"$out" || got=none
    [[ $got == "$2" ]] || fail "$1: '$got', not '$2': $out"
    git reset -q --hard "$base"
}
t=tests/CMakeLists.txt
echo x >a.md;                                       checks "a document" none
echo >>src/a/x.c;                                   checks "a source" "src/a/x.c"
echo >>src/a/x.h;                                   checks "a header" "--including src/a/x.h"
echo 'add_test(NAME x COMMAND y)' >>$t;             checks "a suite, no source" none
# shellcheck disable=SC2016  # CMake's variable
echo 'add_executable(t ${SOS_ROOT}/src/a/y.c)' >>$t; checks "a suite of a source" "src/a/y.c"
echo 'target_compile_options(t PRIVATE -O1)' >>$t;  checks "one suite's flags" none
echo '    add_compile_options(-O1)' >>$t;           checks "every suite's flags" ""
echo 'set(CMAKE_C_STANDARD 17)' >>$t;               checks "every suite's standard" ""
sed -i '2a\    src/a/y.c   # new' CMakeLists.txt;   checks "a source listed" "src/a/y.c"
echo 'add_compile_options(-O1)' >>CMakeLists.txt;   checks "the firmware's flags" ""
sed -i '2a\    src/a/y.c' CMakeLists.txt; echo >>src/a/y.c; checks "changed and listed" "src/a/y.c"
rm src/a/x.c; sed -i '/x\.c/d' CMakeLists.txt;      checks "a source removed and unlisted" none
# shellcheck disable=SC2016  # CMake's variable
echo 'add_executable(t ${DEP}/src/z/crc.c)' >>$t;    checks "a dependency's source" none
echo >>tools/tidy-reads.py;                         checks "which repeats are left out" ""
rm src/a/x.h;                                       checks "a header removed" ""

((failed)) || echo "tidy-changed: passed"
exit "$failed"
