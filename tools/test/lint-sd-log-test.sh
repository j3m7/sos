#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of tools/lint-sd-log.py on fixtures: in the card's core 1 code, a mention of log_msg()
# and its kin (a call, a macro, a function pointer) or a call of stdio's output fails, outside
# the one log_vmsg() in sd_log()'s body in sdcard.c; comments, strings, character literals and
# other files pass; a checked file that is missing fails. Exits with the number of failed checks.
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
static const char *s = "log_msg( // printf(";
/* log_msg(1, "x");
   printf("y"); */
static const char c = '"', d = '\'';
static const int n = 1'000;
void f(void) { sd_log(1, "x"); shell_printf(sh, "x"); snprintf(b, 1, "x"); }
C
    for f in sdcrypt readahead sdstat sdfail sdfault scan sd_scan probe sd_probe; do echo '// clean' >"$tmp/t/src/files/$f.c"; done
    echo 'void g(void) { log_msg(1, "fine here"); printf("too"); }' >"$tmp/t/src/core/other.c"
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
[[ $out == *'src/files/sdcard.c:14: log_msg: use sd_log()'* ]] || fail "log_msg not named: $out"

# Another log function, in another checked file.
fresh
printf '\nvoid k(void) {\n    log_vmsg_prefixed(1, "p", "f", ap);\n}\n' >"$tmp/t/src/files/readahead.c"
run
[[ $status -eq 1 ]] || fail "readahead.c: status $status, not 1: $out"
[[ $out == *'src/files/readahead.c:3: log_vmsg_prefixed'* ]] || fail "readahead.c not named: $out"

# A helper that isn't there: its log_vmsg() is named.
fresh
sed -i 's/sd_log(int priority, const char \*fmt, ...) {/other(int priority, const char *fmt, ...) {/' \
    "$tmp/t/src/files/sdcard.c"
run
[[ $status -eq 1 ]] || fail "no helper: status $status, not 1: $out"
[[ $out == *'src/files/sdcard.c:4: log_vmsg'* ]] || fail "no helper: log_vmsg not named: $out"

# Inside the helper, only its log_vmsg() passes.
fresh
sed -i 's/^    if (get_core_num() == 0) {/    log_msg(1, "in the helper");\n&/' "$tmp/t/src/files/sdcard.c"
run
[[ $status -eq 1 ]] || fail "log_msg in the helper: status $status, not 1: $out"
[[ $out == *'src/files/sdcard.c:3: log_msg'* ]] || fail "log_msg in the helper not named: $out"

# A helper of the same name in another checked file is no exception.
fresh
printf 'static void sd_log(int p, const char *f, ...) {\n    log_vmsg(p, f, a);\n}\n' \
    >"$tmp/t/src/files/sdstat.c"
run
[[ $status -eq 1 ]] || fail "helper elsewhere: status $status, not 1: $out"
[[ $out == *'src/files/sdstat.c:2: log_vmsg'* ]] || fail "helper elsewhere not named: $out"

# A macro, a function pointer, a call split before its paren, and stdio's output.
fresh
cat >"$tmp/t/src/files/sdfault.c" <<'C'
#define LOGE log_msg
void (*p)(int, const char *, ...) = log_msg;
void q(void) {
    log_msg
        (1, "x");
    printf("x");
    puts("y");
    stdio_flush();
}
C
run
[[ $status -eq 1 ]] || fail "macro etc.: status $status, not 1: $out"
for want in 'sdfault.c:1: log_msg' 'sdfault.c:2: log_msg' 'sdfault.c:4: log_msg:' \
            'sdfault.c:6: printf' 'sdfault.c:7: puts' 'sdfault.c:8: stdio_flush'; do
    [[ $out == *"$want"* ]] || fail "macro etc.: no '$want' in: $out"
done

# A checked file that is missing.
fresh
rm "$tmp/t/src/files/readahead.c"
run
[[ $status -eq 1 ]] || fail "missing file: status $status, not 1: $out"
[[ $out == *'src/files/readahead.c: missing'* ]] || fail "missing file not named: $out"

exit "$failed"
