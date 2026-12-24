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
echo 'int only;' >other/only.h
# The header is read either way, so that only the question's answer differs.
printf '#include "other/only.h"\n#if __has_include("only.h")\nint o;\n#endif\n' >has.c
printf '#define GLUE(x) OPT_##x##_ON\n#if GLUE(NET)\nint n;\n#endif\n' >paste3.c
printf '#if GLUE(OPT_, NET)\nint n;\n#endif\n' >paste_d.c
printf '#ifdef __clang_analyzer__\n#include "deep.h"\n#endif\n' >tidy_only.c
printf 'int alone;\n#ifdef BACK\nint back;\n#endif\n' >b.c
mkdir -p nest/in
echo 'int nested;' >nest/in/n.h
echo '#include "in/n.h"' >nest.c
printf '#define G(a, b) a %%:%%: b\nint n = G(OPT_, NET);\n' >digraph.c
printf '#include "other/only.h"\n#if HAS\nint o;\n#endif\n' >has_d.c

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
keeps "a value naming a flag before it" 2 a.c "-DN=1 -DSIZE=N -Ireal" "-DN=2 -DSIZE=N -Ireal"
keeps "a flag given twice, in another order" 2 a.c "-DSIZE=1 -DSIZE=2 -Ireal" "-DSIZE=2 -DSIZE=1 -Ireal"
keeps "a flag taken back" 2 b.c "-DBACK" "-DBACK -UBACK"
keeps "a pasted name" 2 paste.c "-DOPT_NET=0" "-DOPT_NET=1"
keeps "a name pasted from three" 2 paste3.c "-DOPT_NET_ON=0" "-DOPT_NET_ON=1"
keeps "a pasting macro in a flag" 2 paste_d.c "'-DGLUE(a,b)=a##b' -DOPT_NET=0" \
    "'-DGLUE(a,b)=a##b' -DOPT_NET=1"
keeps "a header only clang-tidy includes" 2 tidy_only.c "-Ireal" "-Ireal -DDEEP"
keeps "__has_include" 2 has.c "-I." "-I. -Iother"
keeps "a system directory" 2 a.c "$s" "-DSIZE=1 -isystem real"
keeps "a system directory of the other kind" 2 a.c "$s" "-DSIZE=1 -idirafter real"
keeps "a system directory, also a plain one" 2 a.c "-DSIZE=1 -isystem . -isystem real" \
    "-DSIZE=1 -isystem . -Ireal"
keeps "directories of two kinds, one in the other" 2 nest.c "-isystem nest -Inest/in" \
    "-Inest -isystem nest/in"
keeps "a name pasted by digraphs" 2 digraph.c "-DOPT_NET=0" "-DOPT_NET=1"
keeps "__has_include in a flag" 2 has_d.c "'-DHAS=__has_include(\\\"only.h\\\")' -I." \
    "'-DHAS=__has_include(\\\"only.h\\\")' -I. -Iother"
keeps "another option" 2 a.c "$s" "$s -funsigned-char"
keeps "a warning turned off" 2 a.c "$s" "$s -w"

# A response file: the scan reads it, this doesn't: kept, and counted.
echo '-DSIZE=1 -Ireal' >flags.rsp
db a.c "$s" "@flags.rsp" "@flags.rsp"
got=$(echo "$tmp/a.c" | "$root/tools/tidy-reads.py" compile_commands.json out 2>&1)
[[ $got == "3 3 2" ]] || fail "a response file: '$got'"

# An option that hands a macro on: the same.
db a.c "$s" "$s -Wp,-DX=1" "$s -Xclang -DX=1"
got=$(echo "$tmp/a.c" | "$root/tools/tidy-reads.py" compile_commands.json out 2>&1)
[[ $got == "3 3 2" ]] || fail "options handed on: '$got'"
db a.c "$s" "$s --sysroot=/" "$s --sysroot=/"
got=$(echo "$tmp/a.c" | "$root/tools/tidy-reads.py" compile_commands.json out 2>&1)
[[ $got == "3 3 2" ]] || fail "a long option: '$got'"

# The same relative directory from two places, one with the header asked for.
mkdir asked
: >asked/maybe.h
printf '#include "asked/maybe.h"\n#if __has_include("maybe.h")\nint m;\n#endif\n' >ask.c
db ask.c "-I$tmp -Iasked" "-I$tmp -Iasked"
sed -i "2s|\"directory\": \"$tmp\"|\"directory\": \"$tmp/bin\"|" compile_commands.json
grep -q "$tmp/bin" compile_commands.json || fail "two directories: the database wasn't changed"
got=$(echo "$tmp/ask.c" | "$root/tools/tidy-reads.py" compile_commands.json out 2>&1)
[[ $got == "2 2 0" ]] || fail "two directories: '$got'"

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
PATH="$tmp/bin:$PATH" gives_up "a scanner that says nothing" a.c

# Its answer fits no entry: for another source, two for one output, a file that can't be read,
# names make has quoted.
printf '#!/bin/sh\necho "o1.o: %s/b.c"\n' "$tmp" >bin/clang-scan-deps
PATH="$tmp/bin:$PATH" gives_up "an answer for another source" a.c
printf '#!/bin/sh\necho "o1.o: %s/a.c"\necho "o1.o: %s/a.c"\n' "$tmp" "$tmp" >bin/clang-scan-deps
PATH="$tmp/bin:$PATH" gives_up "two answers for one output" a.c
printf '#!/bin/sh\necho "o1.o: %s/a.c %s/gone.h"\n' "$tmp" "$tmp" >bin/clang-scan-deps
PATH="$tmp/bin:$PATH" gives_up "a file it includes that can't be read" a.c
# shellcheck disable=SC2016    # the dollars are the name's
: >'x$$y.h'
: >"sp\\"
: >ace.h
# shellcheck disable=SC2016    # the dollars are the name's
for name in 'x$$y.h' 'sp\ ace.h'; do
    printf '#!/bin/sh\necho '\''o1.o: %s/a.c %s'\''\n' "$tmp" "$name" >bin/clang-scan-deps
    PATH="$tmp/bin:$PATH" gives_up "a quoted name, $name" a.c
done

((failed)) || echo "tidy-reads: passed"
exit "$failed"
