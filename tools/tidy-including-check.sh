#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# tools/tidy.sh --including finds a header's users as the compile databases see them (#1068):
#   - every source that includes the header directly, unconditionally, is among them (a grep of
#     its #include lines, for a few headers of each kind), and one left out would be noticed;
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

# The host tests' sources that get <name> from tests/stubs/, by the include directories of their
# entries in build-tests/: a test may have a stub of its own (tests/sd_mount/stubs), and a source
# only such tests build isn't a user of the common one.
stub_sources() {     # stub_sources <name>
    python3 - "$PWD" "$1" <<'EOF'
import json, os, shlex, sys
root, name = sys.argv[1:]
order = ("-iquote", "-I", "-isystem", "-idirafter")     # as the compiler searches them
found = set()
with open("build-tests/compile_commands.json", encoding="utf-8") as f:
    entries = json.load(f)
for e in entries:
    dirs = {kind: [] for kind in order}
    words = iter(e.get("arguments") or shlex.split(e["command"]))
    for w in words:
        kind = next((k for k in order if w.startswith(k)), None)
        if kind:
            dirs[kind].append(os.path.join(e["directory"], w[len(kind):] or next(words)))
    first = next((d for kind in order for d in dirs[kind]
                  if os.path.exists(os.path.join(d, name))), None)
    if first and os.path.normpath(first) == os.path.join(root, "tests/stubs"):
        found.add(os.path.relpath(os.path.join(e["directory"], e["file"]), root))
print("\n".join(sorted(found)))
EOF
}

# The users <direct> has and <listed> hasn't.
left_out() { comm -23 <(sort -u <<<"$1") <(sort -u <<<"$2"); }

# A header's direct users by grep, against --including's list (files only, any database). A stub
# under tests/stubs/ stands in only in the host tests' database: the firmware's sources get the
# SDK's header of the same name.
whole_list=$(tools/tidy.sh --list 2>/dev/null) || exit 2
for h in src/fs/fs_vol.h src/shell/globexp.h src/core/heaptag.h lib/sdcard/include/hw_config.h \
         tests/stubs/pico/stdlib.h; do
    listed=$(tools/tidy.sh --list --including "$h" 2>/dev/null | awk '{print $2}' | sort -u) ||
        exit 2
    [[ -n $listed ]] || bad "$h: nothing listed"
    # The name as an #include writes it: the path below the include directory used.
    case $h in
        src/*) name=${h#src/} ;;
        lib/sdcard/include/*) name=${h#lib/sdcard/include/} ;;
        tests/stubs/*) name=${h#tests/stubs/} ;;
    esac
    all=$(awk '{print $2}' <<<"$whole_list" | sort -u)
    if [[ $h == tests/stubs/* ]]; then
        stubbed=$(stub_sources "$name") || exit 2
        all=$(comm -12 <(sort -u <<<"$all") <(sort -u <<<"$stubbed"))
    fi
    direct=''
    while read -r f; do
        # Only an include outside any #if: grep can't tell the rest.
        if [[ -n $f ]] && awk -v n="$name" 'BEGIN { d = 0 }
                /^[ \t]*#[ \t]*if/ { d++ } /^[ \t]*#[ \t]*endif/ { d-- }
                d == 0 && index($0, "#include \"" n "\"") == 1 { found = 1 }
                END { exit !found }' "$f"; then
            direct+="$f"$'\n'
        fi
    done <<<"$all"
    direct=${direct%$'\n'}
    [[ -n $direct ]] || { bad "$h: no source found that includes it directly"; continue; }
    while read -r f; do
        [[ -z $f ]] || bad "$h: $f includes it but isn't listed"
    done < <(left_out "$direct" "$listed")
    # This check itself: a real user taken off the list is noticed.
    one=${direct%%$'\n'*}
    grep -qxF "$one" <<<"$(left_out "$direct" "$(grep -vxF "$one" <<<"$listed")")" ||
        bad "$h: $one taken off the list isn't noticed"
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
out=$(PATH="$tmp:$PATH" tools/tidy.sh --list --including src/fs/fs_vol.h 2>"$tmp/err") ||
    exit 2
[[ $(wc -l <<<"$out") -eq $whole ]] || bad "a failed scan listed $(wc -l <<<"$out") of $whole pairs"
grep -qF "scan failed: full check" "$tmp/err" || bad "a failed scan didn't say so"

if ((fail)); then
    exit 1
fi
echo "tidy-including-check: users found, the gated header from build-tidy only, unused named, a failed scan full"
