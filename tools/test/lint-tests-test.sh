#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of tools/lint-tests.sh (#551) on a fixture: a RUN() only in a comment or inside `#if 0`
# runs nothing, and an indented TEST() is a test. Exits with the number of failed checks.
#
# Usage: tools/test/lint-tests-test.sh

set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
failed=0
fail() { echo "FAIL: $*"; failed=$((failed + 1)); }

mkdir -p "$tmp/tests"
cat >"$tmp/tests/test_fixture.c" <<'C'
#include "test.h"

TEST(in_a_comment) {
}

    TEST(indented) {
    }

TEST(in_if_0) {
}

TEST(run_for_real) {
}

/* RUN(in_a_block_comment) would not count either */
TEST(in_a_block_comment) {
}

TEST_MAIN(
    // RUN(in_a_comment);
#if 0
    RUN(in_if_0);
#endif
    RUN(run_for_real);
)
C
out=$("$root/tools/lint-tests.sh" "$tmp" 2>&1)
status=$?
[[ $status -eq 1 ]] || fail "status $status, not 1: $out"
for name in in_a_comment indented in_if_0 in_a_block_comment; do
    [[ $out == *"TEST($name) is never RUN"* ]] || fail "$name not reported: $out"
done
[[ $out != *"run_for_real"* ]] || fail "run_for_real reported: $out"
[[ $out == *"test_fixture.c:6: TEST(indented)"* ]] || fail "the indented test's line: $out"

if [[ $failed -eq 0 ]]; then
    echo "lint-tests: all passed"
fi
exit "$failed"
