#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of tools/tidy-reads.py: which entries of a small compile database are repeats and which
# are kept, and that a failed scan leaves nothing to use. Exits with the number of failed checks.
#
# Usage: tools/test/tidy-reads-test.sh

set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
tmp=$(cd "$(mktemp -d)" && pwd -P)
trap 'rm -rf "$tmp"' EXIT
failed=0
fail() { echo "FAIL: $*"; failed=$((failed + 1)); }
cd "$tmp" || exit 1
mkdir -p real stub other bin

echo 'int from_real;' >real/h.h
echo 'int from_stub;' >stub/h.h
printf '#ifdef DEEP\nint deep;\n#endif\n' >real/deep.h
printf '#include "h.h"\n#ifdef WITH\n#include "deep.h"\n#endif\nint v = SIZE;\n' >a.c
printf '#define GLUE(a, b) a##b\n#if GLUE(OPT_, NET)\nint n;\n#endif\n' >paste.c
printf '#if __has_include("only.h")\nint o;\n#endif\n' >has.c
echo 'int only;' >other/only.h
echo 'int alone;' >b.c

# db <file> <flags>...: a database with one entry for each string of flags.
db() {
    local file=$1 n=0 sep='['
    shift
    : >compile_commands.json
    for flags in "$@"; do
        n=$((n + 1))
        printf '%s{"directory": "%s", "file": "%s/%s", "command": "cc %s -o o%d.o -c %s/%s"}\n' \
            "$sep" "$tmp" "$tmp" "$file" "$flags" "$n" "$tmp" "$file" >>compile_commands.json
        sep=,
    done
    echo ']' >>compile_commands.json
}
# keeps <what> <reads> <file> <flags>...: how many of those entries are kept, none in doubt.
keeps() {
    local what=$1 want=$2 got
    shift 2
    db "$@"
    rm -rf out
    got=$(echo "$tmp/$1" | "$root/tools/tidy-reads.py" compile_commands.json out 2>&1) ||
        { fail "$what: exit $?: $got"; return; }
    [[ $got == "$(($# - 1)) $want 0" ]] || fail "$what: '$got', not $want of $(($# - 1))"
    [[ $(cat out/counts) == "$tmp/$1 $want" ]] || fail "$what: counts: $(cat out/counts)"
    [[ $(grep -o '"output"\|"file"' out/compile_commands.json | wc -l) -eq $want ]] ||
        fail "$what: the database: $(cat out/compile_commands.json)"
}
s='-DSIZE=1 -Ireal'
keeps "the same twice" 1 a.c "$s" "$s"
keeps "a flag no file mentions" 1 a.c "$s" "$s -DNOBODY=1" "$s -DNOBODY=2" "$s -UNOBODY"
keeps "a mentioned flag's value" 2 a.c "$s" "-DSIZE=2 -Ireal"
keeps "a stub for the header" 2 a.c "$s" "-DSIZE=1 -Istub"
keeps "another directory, the same header" 1 a.c "$s" "-DSIZE=1 -Iother -Ireal"
keeps "a header behind an #if" 2 a.c "$s" "$s -DWITH"
keeps "a flag only that header mentions" 3 a.c "$s" "$s -DDEEP" "$s -DWITH" "$s -DWITH -DDEEP"
keeps "a value naming another flag" 2 a.c "-DSIZE=N -DN=1 -Ireal" "-DSIZE=N -DN=2 -Ireal"
keeps "a flag given twice, in another order" 2 a.c "-DSIZE=1 -DSIZE=2 -Ireal" "-DSIZE=2 -DSIZE=1 -Ireal"
keeps "a flag taken back" 2 a.c "$s -DWITH" "$s -DWITH -UWITH"
keeps "a pasted name" 2 paste.c "-DOPT_NET=0" "-DOPT_NET=1"
keeps "__has_include" 2 has.c "-Ireal" "-Iother"
keeps "a system directory" 2 a.c "$s" "-DSIZE=1 -isystem real"
keeps "another option" 2 a.c "$s" "$s -funsigned-char"
keeps "a warning turned off" 2 a.c "$s" "$s -w"

# A response file: the scan reads it, this doesn't: kept, and counted.
echo '-DSIZE=1 -Ireal' >flags.rsp
db a.c "$s" "@flags.rsp" "@flags.rsp"
got=$(echo "$tmp/a.c" | "$root/tools/tidy-reads.py" compile_commands.json out 2>&1)
[[ $got == "3 3 2" ]] || fail "a response file: '$got'"

# Nothing to use: a file with no entry, a source that can't be scanned, no scanner.
gives_up() {
    local what=$1 file=$2
    rm -rf out
    if echo "$tmp/$file" | "$root/tools/tidy-reads.py" compile_commands.json out >/dev/null 2>&1; then
        fail "$what: exit 0"
    fi
    [[ ! -e out/compile_commands.json ]] || fail "$what: left a database"
}
db a.c "$s"
gives_up "a file with no entry" b.c
db a.c "$s" "-DSIZE=1"
gives_up "a header not found" a.c
db a.c "$s"
printf '#!/bin/sh\nexit 1\n' >bin/clang-scan-deps
chmod +x bin/clang-scan-deps
PATH="$tmp/bin:$PATH" gives_up "the scanner failing" a.c
printf '#!/bin/sh\nexit 0\n' >bin/clang-scan-deps
got=$(echo "$tmp/a.c" | PATH="$tmp/bin:$PATH" "$root/tools/tidy-reads.py" compile_commands.json out)
[[ $got == "1 1 1" ]] || fail "a scanner that says nothing: '$got'"

((failed)) || echo "tidy-reads: passed"
exit "$failed"
