#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of tools/lint-fixed-creds.py on fixtures: a fixed credential listed by its function or by
# a line's text passes; a new use not on the list fails, named with its line and function, and
# so does one outside any function; the root flag (FS_CRED_ROOT) and files_cred_own() or
# files_cred_of() asked for a number or a root-uid macro count too, and a variable doesn't;
# comments, strings and src/fs don't count; an entry that
# matches no use fails as stale, and a malformed one fails. Exits with the number of failed
# checks. The second half (the places that run a file, tools/lint-run-files.allow) is tested the
# same way: an FS_O_EXEC use or a handing of text to an interpreter that isn't listed fails, a
# listed function that lost its token fails, a stale entry fails.
#
# Usage: tools/test/lint-fixed-creds-test.sh

set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
failed=0
fail() { echo "FAIL: $*"; failed=$((failed + 1)); }

fresh() {
    rm -rf "$tmp/t"
    mkdir -p "$tmp/t/src/core" "$tmp/t/src/fs" "$tmp/t/tools"
    cat >"$tmp/t/src/core/log.c" <<'C'
#define WRITER (&FS_SYSTEM)
// FS_ROOT in a comment, and "FS_USER" in a string, are no uses
static fs_err_t log_open(fs_file_t *f, const char *path) {
    return fs_open(f, &FS_SYSTEM, path, FS_O_READ);
}
static __attribute__((noinline)) fs_err_t log_stat(const char *path,
                                                   fs_stat_t *st) {
    if (path) {
        return fs_stat(&FS_SYSTEM, path, st);
    }
    return FS_OK;
}
C
    echo 'const fs_cred_t FS_ROOT = { 0 }; void f(void) { g(&FS_USER); }' >"$tmp/t/src/fs/fs.c"
    cat >"$tmp/t/tools/lint-fixed-creds.allow" <<'L'
# the list
src/core/log.c:"#define WRITER" | the log's writer
src/core/log.c:log_open | the log's own files
src/core/log.c:log_stat | the log's own files
L
}
run() {
    out=$(python3 "$root/tools/lint-fixed-creds.py" "$tmp/t" 2>&1)
    status=$?
}

fresh
run
[[ $status -eq 0 ]] || fail "clean tree: status $status: $out"

# A new use in another function: named with its line and function.
fresh
printf 'void copy_typed(shell_t *sh, const char *typed) {\n    fs_remove(&FS_SYSTEM, typed);\n}\n' \
    >>"$tmp/t/src/core/log.c"
run
[[ $status -eq 1 ]] || fail "new use: status $status, not 1: $out"
[[ $out == *'src/core/log.c:14: a fixed credential in copy_typed(), not on the list'* ]] ||
    fail "new use not named: $out"

# A new file's use outside any function.
fresh
echo 'static const fs_cred_t *who = &FS_ROOT;' >"$tmp/t/src/core/other.c"
run
[[ $status -eq 1 ]] || fail "top-level use: status $status, not 1: $out"
[[ $out == *'src/core/other.c:1: a fixed credential outside any function'* ]] ||
    fail "top-level use not named: $out"

# An entry that matches nothing is stale.
fresh
echo 'src/core/log.c:log_close | gone' >>"$tmp/t/tools/lint-fixed-creds.allow"
run
[[ $status -eq 1 ]] || fail "stale entry: status $status, not 1: $out"
[[ $out == *'src/core/log.c:log_close matches no use'* ]] || fail "stale entry not named: $out"

# An entry with no reason.
fresh
echo 'src/core/log.c:log_open' >>"$tmp/t/tools/lint-fixed-creds.allow"
run
[[ $status -eq 1 ]] || fail "malformed entry: status $status, not 1: $out"

# The list of another file's function doesn't cover this one's.
fresh
sed -i 's|^src/core/log.c:log_open|src/core/other.c:log_open|' "$tmp/t/tools/lint-fixed-creds.allow"
run
[[ $status -eq 1 && $out == *'src/core/log.c:4: a fixed credential in log_open()'* ]] ||
    fail "entry of another file: $out"

# The root flag outside src/fs is a use like the credentials.
fresh
printf 'bool is_root(const fs_cred_t *c) {\n    return c->flags & FS_CRED_ROOT;\n}\n' \
    >>"$tmp/t/src/core/log.c"
run
[[ $status -eq 1 && $out == *'src/core/log.c:14: the root flag in is_root(), not on the list'* ]] ||
    fail "FS_CRED_ROOT: status $status: $out"
echo 'src/core/log.c:is_root | tests the flag, never grants it' >>"$tmp/t/tools/lint-fixed-creds.allow"
run
[[ $status -eq 0 ]] || fail "FS_CRED_ROOT listed: status $status: $out"
echo '// FS_CRED_ROOT in a comment, and "FS_CRED_ROOT" in a string, are no uses' >"$tmp/t/src/core/c.c"
echo 'const fs_cred_t X = { .flags = FS_CRED_ROOT };' >"$tmp/t/src/fs/fs.h"
run
[[ $status -eq 0 ]] || fail "FS_CRED_ROOT in a comment, a string, src/fs: status $status: $out"

# files_cred_own() and files_cred_of() with a literal or a root-uid macro: root's record asked for
# by name. A variable, or a cast variable, is the caller's own.
for call in 'files_cred_own(0)' 'files_cred_of(0u)' 'files_cred_own(0x0)' 'files_cred_of(CONFIG_UID_ROOT)' \
            'files_cred_own( SHELL_UID_ROOT )' 'files_cred_of((uint16_t)0)' 'files_cred_own(1000)'; do
    fresh
    printf 'void who(void) {\n    const fs_cred_t *c = %s;\n}\n' "$call" >>"$tmp/t/src/core/log.c"
    run
    [[ $status -eq 1 && $out == *"src/core/log.c:14: root's record asked for by number in who()"* ]] ||
        fail "$call: status $status: $out"
    echo 'src/core/log.c:who | the board'"'"'s own record' >>"$tmp/t/tools/lint-fixed-creds.allow"
    run
    [[ $status -eq 0 ]] || fail "$call listed: status $status: $out"
done
fresh
printf 'void who(uint16_t uid) {\n    const fs_cred_t *c = files_cred_own(uid);\n    c = files_cred_of((uint16_t)uid);\n    c = files_cred_own(root_uid);\n}\n' \
    >>"$tmp/t/src/core/log.c"
printf 'uint16_t f(void) { return 0; }\n// files_cred_own(0) in a comment\n' >"$tmp/t/src/core/c.c"
run
[[ $status -eq 0 ]] || fail "a variable's record, a comment: status $status: $out"

# --- the places that run a file ------------------------------------------------------------------

runfresh() {
    fresh
    printf 'static fs_err_t read_at(fs_file_t *f, const char *p) {\n    return fs_open(f, who, p, FS_O_READ | FS_O_EXEC);\n}\nvoid run_it(void) {\n    script_command(sh, 1, v, &fs);\n}\n' \
        >"$tmp/t/src/core/run.c"
    cat >"$tmp/t/tools/lint-run-files.allow" <<'L'
opens src/core/run.c:read_at | FS_O_EXEC | the script's own reads
site src/core/run.c:run_it | its text is read by read_at
L
}
runlint() {
    out=$(python3 "$root/tools/lint-fixed-creds.py" "$tmp/t" 2>&1)
    status=$?
}

runfresh
runlint
[[ $status -eq 0 ]] || fail "run places listed: status $status: $out"

# A new open to run, not listed.
runfresh
printf 'static fs_err_t more(fs_file_t *f) {\n    return fs_open(f, who, "/x", FS_O_READ | FS_O_EXEC);\n}\n' >>"$tmp/t/src/core/run.c"
runlint
[[ $status -eq 1 && $out == *'src/core/run.c:8: FS_O_EXEC in more, not an'* ]] || fail "new FS_O_EXEC: $status: $out"

# A new hand-over of text to an interpreter, not listed.
runfresh
printf 'void load(void) {\n    luaL_loadbufferx(L, s, n, "x", "t");\n}\n' >>"$tmp/t/src/core/run.c"
runlint
[[ $status -eq 1 && $out == *'src/core/run.c:8: a card file'* ]] || fail "new interpreter site: $status: $out"

# The same named by a macro, outside any function: listed by the line's text, which covers no function.
macro='#define luaL_loadfilex(L, f, m) 1'
runfresh
echo "$macro" >>"$tmp/t/src/core/run.c"
runlint
[[ $status -eq 1 && $out == *'in no function()'* ]] || fail "macro: $status: $out"
echo 'site src/core/run.c:"#define luaL_loadfilex(" | loads nothing' >>"$tmp/t/tools/lint-run-files.allow"
runlint
[[ $status -eq 0 ]] || fail "listed macro: $status: $out"
printf 'void load(void) {\n    luaL_loadfilex(L, s, 0); // #define luaL_loadfilex(\n}\n' >>"$tmp/t/src/core/run.c"
runlint
[[ $status -eq 1 && $out == *'in load()'* ]] || fail "a text entry in a function: $status: $out"

# A listed place that no longer opens to run.
runfresh
sed -i 's/ | FS_O_EXEC);/);/' "$tmp/t/src/core/run.c"
runlint
[[ $status -eq 1 && $out == *'read_at() no longer contains FS_O_EXEC'* ]] || fail "lost the flag: $status: $out"

# A stale entry of either kind.
runfresh
echo 'site src/core/run.c:gone | nothing' >>"$tmp/t/tools/lint-run-files.allow"
runlint
[[ $status -eq 1 && $out == *'matches no use: remove the entry'* ]] || fail "stale site: $status: $out"
runfresh
echo 'opens src/core/run.c:gone | FS_O_EXEC | nothing' >>"$tmp/t/tools/lint-run-files.allow"
runlint
[[ $status -eq 1 && $out == *'is no function: remove the entry'* ]] || fail "stale opens: $status: $out"

# The checkout's own tree is clean.
out=$(python3 "$root/tools/lint-fixed-creds.py" "$root" 2>&1) || fail "the tree: $out"

echo "lint-fixed-creds-test: $failed failed"
exit "$failed"
