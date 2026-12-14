#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of tools/lint-sd-log.py on fixtures: a log_msg() (or any log_*() call) in the card's
# core 1 code fails, outside sd_log()'s body; one inside it, in a comment or in a string passes,
# and so do other files. Exits with the number of failed checks.
#
# Usage: tools/test/lint-sd-log-test.sh

set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
failed=0
fail() { echo "FAIL: $*"; failed=$((failed + 1)); }

fresh() {
    rm -rf "$tmp/t"
    mkdir -p "$tmp/t/src/files" "$tmp/t/src/core"
    cat >"$tmp/t/src/files/sdcard.c" <<'C'
static void sd_log(int priority, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void sd_log(int priority, const char *fmt, ...) {
    if (get_core_num() == 0) {
        log_vmsg(priority, fmt, args);
    }
}
// log_msg() isn't safe from core 1
static const char *s = "log_msg(";
void f(void) { sd_log(1, "x"); }
C
    echo 'void g(void) { log_msg(1, "fine here"); }' >"$tmp/t/src/core/other.c"
}
run() {
    out=$(python3 "$root/tools/lint-sd-log.py" "$tmp/t" 2>&1)
    status=$?
}

fresh
run
[[ $status -eq 0 ]] || fail "clean tree: status $status: $out"

# log_msg() outside the helper: named with its line.
fresh
echo 'void h(void) { log_msg(1, "no"); }' >>"$tmp/t/src/files/sdcard.c"
run
[[ $status -eq 1 ]] || fail "log_msg: status $status, not 1: $out"
[[ $out == *'src/files/sdcard.c:10: log_msg(): use sd_log()'* ]] || fail "log_msg not named: $out"

# Another log function, in another checked file.
fresh
printf '\nvoid k(void) {\n    log_vmsg_prefixed(1, "p", "f", ap);\n}\n' >"$tmp/t/src/files/readahead.c"
run
[[ $status -eq 1 ]] || fail "readahead.c: status $status, not 1: $out"
[[ $out == *'src/files/readahead.c:3: log_vmsg_prefixed()'* ]] || fail "readahead.c not named: $out"

# A helper that isn't there: every call counts.
fresh
sed -i 's/sd_log(int priority, const char \*fmt, ...) {/other(int priority, const char *fmt, ...) {/' \
    "$tmp/t/src/files/sdcard.c"
run
[[ $status -eq 1 ]] || fail "no helper: status $status, not 1: $out"

exit "$failed"
