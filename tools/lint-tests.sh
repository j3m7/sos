#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Finds host tests that are defined but never run: a TEST(name) in tests/*.c with no RUN(name)
# in the same file. Such a test compiles (GCC only warns about an unused function) and the
# suite passes without it (#340).
#
# Comments and `#if 0` blocks don't count: a RUN() there runs nothing, and a TEST() anywhere on
# its line (indented, too) is a test (#551).
#
#   tools/lint-tests.sh            check tests/ in the working tree (`just lint`, ctest)
#   tools/lint-tests.sh <dir>      check <dir>/tests, a checkout of the repository
#
# Exits 0 when every test is run, 1 listing the ones that aren't, 2 when there are no tests/*.c
# to check (a wrong directory must not pass).

set -euo pipefail
shopt -s nullglob
cd "${1:-$(dirname "$0")/..}"

files=(tests/*.c)
if [[ ${#files[@]} -eq 0 ]]; then
    echo "lint-tests: no tests/*.c under $(pwd)" >&2
    exit 2
fi

tmp=$(mktemp)
trap 'rm -f "$tmp"' EXIT

# The file as the compiler reads it: comments gone (the preprocessor's own pass, which keeps
# directives and line numbers apart from that), then the lines inside `#if 0` blocks blanked.
code() {
    ${CC:-cc} -fpreprocessed -dD -E -P -x c "$1" 2>/dev/null |
        awk '/^[ \t]*#[ \t]*if[ \t]+0[ \t]*$/ { if (!dead) { dead = 1; depth = 0 } else depth++; next }
             dead && /^[ \t]*#[ \t]*if/ { depth++; next }
             dead && /^[ \t]*#[ \t]*endif/ { if (depth) depth--; else dead = 0; next }
             !dead { print }'
}

status=0
for f in "${files[@]}"; do
    code "$f" >"$tmp"
    while IFS= read -r name; do
        if ! grep -qE "\bRUN\(${name}\)" "$tmp"; then
            line=$(grep -nE "(^|[^A-Za-z0-9_])TEST\(${name}\)" "$f" | head -n1 | cut -d: -f1)
            echo "$f:$line: TEST($name) is never RUN" >&2
            status=1
        fi
    done < <(sed -nE 's/(^|.*[^A-Za-z0-9_])TEST\(([A-Za-z_][A-Za-z0-9_]*)\).*/\2/p' "$tmp")
done
exit $status
