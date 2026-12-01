#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of tools/lint-printf.py (#650): planted shell_printf()/shell_eprintf() formats over its
# limit are flagged (a long literal, joined literals, a string macro, a ternary branch, any first
# argument), short ones and comments are not, and the repository's own src/ passes. Exits with
# the number of failed checks.
#
# Usage: tools/test/lint-printf-test.sh

set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
lint=$root/tools/lint-printf.py
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
failed=0

x100=$(printf 'x%.0s' $(seq 100))

# plant <name> <C source>: a tree with that one file in src/.
plant() {
    rm -rf "$tmp/t"
    mkdir -p "$tmp/t/src"
    printf '%s\n' "$2" > "$tmp/t/src/$1"
}
check() {                               # check <what> <expected status> [text in the output]
    python3 "$lint" "$tmp/t" >"$tmp/out" 2>&1
    local got=$?
    if [[ $got -ne $2 ]] || { [[ -n ${3:-} ]] && ! grep -qF -- "$3" "$tmp/out"; }; then
        echo "FAIL: $1: exit $got, wanted $2${3:+ with \"$3\"}"
        sed 's/^/    /' "$tmp/out"
        failed=$((failed + 1))
    fi
}

plant a.c "void f(shell_t *sh) { shell_eprintf(sh, \"$x100$x100$x100\"); }"
check "a 300-byte literal" 1 "src/a.c:1: a 300-byte format"
plant a.c "void f(shell_t *sh) {
    shell_printf(sh, \"$x100\"
                     \"$x100\"
                     \"x\\n\", 1);
}"
check "joined literals, escapes counted as bytes" 1 "src/a.c:2: a 202-byte format"
plant a.c "#define LONG_TEXT \"$x100\" \"$x100\"
void f(struct job *j) { shell_printf(j->sh, LONG_TEXT \"\\n\"); }"
check "a string macro, any first argument" 1 "src/a.c:2: a 201-byte format"
plant a.c "void f(shell_t *sh, int b) { shell_eprintf(&s->sh, b ? \"short\\n\" : \"$x100$x100$x100\"); }"
check "a ternary branch" 1 "a 300-byte format"
plant a.c "void f(shell_t *sh) {
    shell_printf(sh, \"$x100\" \"$x100\\n\");      // 201 bytes, but the comment's \"$x100$x100\" is not code
    shell_printf(sh, \"%s\\n\", \"$x100$x100$x100\");  // a long argument is shell_printf's to cut
    /* shell_printf(sh, \"$x100$x100$x100\"); */
}"
check "201 bytes fails; a long argument and comments don't" 1 "src/a.c:2: a 201-byte format"
if [[ $(grep -c '^lint-printf: src/' "$tmp/out") -ne 1 ]]; then
    echo "FAIL: only the 201-byte call is flagged:"
    sed 's/^/    /' "$tmp/out"
    failed=$((failed + 1))
fi
plant a.c "void f(shell_t *sh) {
    shell_printf(sh, \"$x100\" \"${x100:1}\\n\");
    shell_printf(sh, \"%s\\n\", \"$x100$x100$x100\");
    /* shell_printf(sh, \"$x100$x100$x100\"); */
}"
check "exactly 200 bytes passes" 0
check "and says nothing" 0
[[ -s $tmp/out ]] && { echo "FAIL: a clean tree printed:"; cat "$tmp/out"; failed=$((failed + 1)); }

if ! python3 "$lint" "$root" >"$tmp/out" 2>&1; then
    echo "FAIL: the repository's src/ doesn't pass:"
    sed 's/^/    /' "$tmp/out"
    failed=$((failed + 1))
fi

[[ $failed -eq 0 ]] && echo "lint-printf: all checks passed"
exit "$failed"
