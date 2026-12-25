#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of tools/test-changed.py: which sweeps run for which change, on a small repository of its
# own with two sweeps (one of a storage source, one of a mail source) and a test that isn't one.
# Exits with the number of failed checks.
#
# Usage: tools/test/test-changed-test.sh

set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
failed=0
fail() { echo "FAIL: $*"; failed=$((failed + 1)); }
export GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_SYSTEM=/dev/null
unset GIT_DIR GIT_WORK_TREE GIT_INDEX_FILE

mkdir -p "$tmp"/{tools,tests,src/{fs,mail,core},config/lwext4,docs}
cd "$tmp" || exit 1
cp "$root/tools/test-changed.py" tools/
echo 'int fs(void);' >src/fs/fs.h
echo '#define SHELL 0' >src/core/shell.h
echo '#define JOURNAL 1' >config/lwext4/ext4_config.h
printf '#include "fs.h"\n#include "../../config/lwext4/ext4_config.h"\n#include "../core/shell.h"\nint fs(void) { return SHELL; }\n' >src/fs/fs.c
echo 'int sync(void) { return 0; }' >src/mail/sync.c
printf '#include "../src/fs/fs.h"\nint main(void) { return fs(); }\n' >tests/cuts.c
printf 'int sync(void);\nint main(void) { return sync(); }\n' >tests/mail.c
echo 'int main(void) { return 0; }' >tests/plain.c
echo 'int unused;' >src/fs/gone.c
echo text >docs/a.md
cat >tests/CMakeLists.txt <<'CM'
cmake_minimum_required(VERSION 3.20)
project(t C)
enable_testing()
add_library(fs STATIC ../src/fs/fs.c)
add_executable(cuts cuts.c)
target_link_libraries(cuts PRIVATE fs)
add_executable(mail mail.c ../src/mail/sync.c)
add_executable(plain plain.c)
add_test(NAME cuts_0 COMMAND cuts)
add_test(NAME cuts_1 COMMAND cuts)
add_test(NAME mail_cuts COMMAND mail)
add_test(NAME plain COMMAND plain)
set_tests_properties(cuts_0 cuts_1 mail_cuts PROPERTIES LABELS sweep)
CM
echo /b/ >.gitignore
git init -q . && git add . && git -c user.name=t -c user.email=t@t commit -qm base || exit 1
if ! { cmake -G Ninja -S tests -B b && cmake --build b; } >/dev/null; then
    echo "FAIL: build"
    exit 1
fi

# ran <what> <expected tests>: the tests that ran for the change in the tree, then the tree back.
ran() {
    local out got
    out=$(tools/test-changed.py b HEAD 2>&1) || fail "$1: exit $?: $out"
    got=$(sed -nE 's/^ *[0-9]+\/[0-9]+ Test +#[0-9]+: ([a-z0-9_]+) .*Passed.*/\1/p' <<<"$out" | sort | xargs)
    [[ $got == "$2" ]] || fail "$1: ran '$got', not '$2': $out"
    git reset -q --hard
}
all="cuts_0 cuts_1 mail_cuts plain"
ran "no change" "plain"
echo more >>docs/a.md;               ran "a document" "plain"
echo >>src/fs/fs.c;                  ran "a source in a library" "cuts_0 cuts_1 plain"
echo >>src/fs/fs.h;                  ran "a storage header" "cuts_0 cuts_1 plain"
echo >>config/lwext4/ext4_config.h;   ran "lwext4's configuration" "cuts_0 cuts_1 plain"
echo >>src/core/shell.h;             ran "a header from elsewhere" "plain"
echo >>src/mail/sync.c;              ran "a mail source" "mail_cuts plain"
echo >>tests/cuts.c;                 ran "a sweep's own test" "cuts_0 cuts_1 plain"
echo >>tests/plain.c;                ran "another test" "plain"
rm src/fs/gone.c;                    ran "a storage source removed" "$all"
echo "# more" >>tests/CMakeLists.txt;        ran "CMakeLists.txt, elsewhere" "plain"
# Lines that can change the sweeps (as comments here: what they say is what counts), and one that
# can't.
for line in "the sweep" "target_compile_definitions(sos_ext4_host PUBLIC X=1)" \
        "set(FS_EXT4_TEST_SOURCES x.c)" "add_compile_definitions(X=1)" \
        "sos_ext4_twin(test_stage NO_TEST)" "two_failures_1=x" \
        "sos_ext4_twin(test_mail_reader NO_TEST)" \
        "target_compile_definitions(test_mail_change PRIVATE X=1)"; do
    echo "# $line" >>tests/CMakeLists.txt
    ran "CMakeLists.txt: $line" "$all"
done
printf 'function(sos_ext4_twin)\nendfunction()\n' >>tests/CMakeLists.txt
git -c user.name=t -c user.email=t@t commit -qam twin
echo "sos_ext4_twin(test_tail)" >>tests/CMakeLists.txt
ran "CMakeLists.txt: another suite's twin" "plain"
echo "# more" >>tools/test-changed.py;       ran "the script" "$all"

# What can't be worked out runs everything: no such base, and a program with no recorded headers.
out=$(tools/test-changed.py --print b no-such-commit 2>&1)
[[ $out == *"every ext4 sweep runs: couldn't tell"* ]] || fail "a bad base: $out"
mv b/.ninja_deps b/.ninja_deps.off
out=$(tools/test-changed.py --print b HEAD 2>&1)
[[ $out == *"every ext4 sweep runs: couldn't tell"* ]] || fail "no headers recorded: $out"
mv b/.ninja_deps.off b/.ninja_deps

# A failing test is ctest's failure, and the caller's.
echo 'int main(void) { return 1; }' >tests/plain.c
cmake --build b >/dev/null
tools/test-changed.py b HEAD >/dev/null 2>&1 && fail "a failed test exits 0"

((failed)) || echo "test-changed: passed"
exit "$failed"
