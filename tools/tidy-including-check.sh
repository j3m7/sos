#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# tools/tidy.sh --including finds a header's users as the compile databases see them (#1068):
#   - every source that includes the header directly, unconditionally, is among them (a grep of
#     its #include lines, for a few headers of each kind);
#   - a header only the option-gated build includes (tls/tls_profile.h, SOS_TLS_PROFILE) comes
#     from build-tidy only;
#   - a header nothing includes checks nothing, and says so;
#   - a scan that fails checks everything and says "scan failed: full check".
#
#   tools/tidy-including-check.sh
#
# CI's first clang-tidy shard runs it, where the compile databases already exist. Exits 1 if a
# check fails, 2 if tools/tidy.sh couldn't list the work.

set -euo pipefail
cd "$(dirname "$0")/.."
fail=0
bad() {
    echo "tidy-including-check: $*" >&2
    fail=1
}

# A header's direct users by grep, against --including's list (files only, any database). A stub
# under tests/stubs/ stands in only in the host tests' database: the firmware's sources get the
# SDK's header of the same name.
whole_list=$(tools/tidy.sh --list 2>/dev/null) || exit 2
for h in src/fs/fat/dirtable_ff.h src/shell/globexp.h src/core/heaptag.h lib/fatfs/source/ffconf.h \
         tests/stubs/pico/stdlib.h; do
    listed=$(tools/tidy.sh --list --including "$h" 2>/dev/null | awk '{print $2}' | sort -u) ||
        exit 2
    [[ -n $listed ]] || bad "$h: nothing listed"
    # The name as an #include writes it: the path below the include directory used.
    case $h in
        src/*) name=${h#src/} ;;
        lib/fatfs/source/*) name=${h#lib/fatfs/source/} ;;
        tests/stubs/*) name=${h#tests/stubs/} ;;
    esac
    if [[ $h == tests/stubs/* ]]; then
        all=$(awk '$1 == "build-tests" {print $2}' <<<"$whole_list" | sort -u)
    else
        all=$(awk '{print $2}' <<<"$whole_list" | sort -u)
    fi
    while read -r f; do
        # Only an include outside any #if: grep can't tell the rest.
        if awk -v n="$name" 'BEGIN { d = 0 }
                /^[ \t]*#[ \t]*if/ { d++ } /^[ \t]*#[ \t]*endif/ { d-- }
                d == 0 && index($0, "#include \"" n "\"") == 1 { found = 1 }
                END { exit !found }' "$f"; then
            grep -qxF "$f" <<<"$listed" || bad "$h: $f includes it but isn't listed"
        fi
    done <<<"$all"
done

# The option-gated build's header: only build-tidy's pair. tls_profile.c is built only with
# SOS_TLS_PROFILE, which only build-tidy turns on, and tls.c includes its header only inside
# #ifdef SOS_TLS_PROFILE. A header whose source a host test also builds won't do (memhold.h was
# the fixture until test_memhold_psram, #1120, built memhold.c on the host).
gated=$(tools/tidy.sh --list --including src/tls/tls_profile.h 2>/dev/null) || exit 2
[[ $gated == "build-tidy src/tls/tls_profile.c" ]] ||
    bad "src/tls/tls_profile.h: wanted only build-tidy's src/tls/tls_profile.c," \
        "got: ${gated:-nothing}"

# A header nothing includes: nothing listed, and named.
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
out=$(tools/tidy.sh --list --including src/no-such-header.h 2>&1) || exit 2
[[ $out == "tidy: no source includes src/no-such-header.h: nothing to check for it" ]] ||
    bad "an unused header: got: $out"

# A scan that fails: everything, and why.
printf '#!/bin/sh\nexit 1\n' >"$tmp/clang-scan-deps"
chmod +x "$tmp/clang-scan-deps"
whole=$(wc -l <<<"$whole_list")
out=$(PATH="$tmp:$PATH" tools/tidy.sh --list --including src/fs/fat/dirtable_ff.h 2>"$tmp/err") ||
    exit 2
[[ $(wc -l <<<"$out") -eq $whole ]] || bad "a failed scan listed $(wc -l <<<"$out") of $whole pairs"
grep -qF "scan failed: full check" "$tmp/err" || bad "a failed scan didn't say so"

if ((fail)); then
    exit 1
fi
echo "tidy-including-check: users found, the gated header from build-tidy only, unused named, a failed scan full"
