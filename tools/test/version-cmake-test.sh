#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of cmake/version.cmake (issue #658): the SOS-COMMIT and SOS-VERSION records it writes, in a
# scratch repository of its own with release tags, never in this checkout. The generated C file is
# compiled and run, so the records are checked as the firmware sees them. Exits with the number of
# failed checks.
#
# Usage: tools/test/version-cmake-test.sh

set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
failed=0

# A git of its own: no global settings (no signing), an author.
export GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1
export GIT_AUTHOR_NAME=t GIT_AUTHOR_EMAIL=t@t GIT_COMMITTER_NAME=t GIT_COMMITTER_EMAIL=t@t
export GIT_CONFIG_COUNT=3 GIT_CONFIG_KEY_0=init.defaultBranch GIT_CONFIG_VALUE_0=main
export GIT_CONFIG_KEY_1=commit.gpgsign GIT_CONFIG_VALUE_1=false
export GIT_CONFIG_KEY_2=tag.gpgsign GIT_CONFIG_VALUE_2=false
q() { "$@" >/dev/null 2>&1; }

cc=$(command -v cc || command -v gcc || command -v clang) || { echo "no C compiler"; exit 1; }
mkdir -p "$tmp/src/core"
cp "$root/src/core/version.h" "$tmp/src/core/"
cat >"$tmp/main.c" <<'C'
#include <stdio.h>
#include "core/version.h"
int main(void) { printf("%s|%s\n", sos_version, sos_describe); return 0; }
C

# records [--tag T] <what> <want commit> <want describe>: what version.cmake writes for the repo
# now (with -DTAG=T: a release build of tag T).
records() {
    local tagarg=()
    if [[ $1 == --tag ]]; then tagarg=(-DTAG="$2"); shift 2; fi
    local what=$1 want="$2|$3" got
    rm -f "$tmp/v.c"
    if ! cmake -DSRC="$tmp/repo" -DOUT="$tmp/v.c" "${tagarg[@]}" -P "$root/cmake/version.cmake" \
            >"$tmp/out" 2>&1 ||
       ! "$cc" -I"$tmp/src" -o "$tmp/v" "$tmp/main.c" "$tmp/v.c" >>"$tmp/out" 2>&1; then
        echo "FAIL: $what: version.cmake or the compile failed:"
        sed 's/^/    /' "$tmp/out"
        failed=$((failed + 1))
        return
    fi
    got=$("$tmp/v")
    if [[ $got != "$want" ]]; then
        echo "FAIL: $what: got \"$got\", wanted \"$want\""
        failed=$((failed + 1))
    fi
    # Both records whole in the file, one string each, as flash.sh and the tools read an image.
    if ! grep -qF "\"SOS-COMMIT=$2\"" "$tmp/v.c" || ! grep -qF "\"SOS-VERSION=$3\"" "$tmp/v.c"; then
        echo "FAIL: $what: the records aren't whole in:"
        sed 's/^/    /' "$tmp/v.c"
        failed=$((failed + 1))
    fi
}
commit() { echo "$1" >>"$tmp/repo/f"; q git -C "$tmp/repo" commit -qam "$1"; }
head12() { git -C "$tmp/repo" rev-parse --short=12 HEAD; }

# Outside git: unknown, both.
mkdir "$tmp/repo"
records "outside git" unknown unknown

q git init -q "$tmp/repo"
echo 0 >"$tmp/repo/f"
q git -C "$tmp/repo" add f
q git -C "$tmp/repo" commit -qm first
h=$(head12)
records "before any tag" "$h" "$h"

echo dirty >>"$tmp/repo/f"
records "before any tag, dirty" "$h-dirty" "$h-dirty"
q git -C "$tmp/repo" checkout -- f

q git -C "$tmp/repo" tag -a -m "SOS v0.1.0" v0.1.0
records "on a tag" "$h" "v0.1.0"

commit two
commit three
h=$(head12)
records "two commits past a tag" "$h" "v0.1.0-2-g$h"

echo dirty >>"$tmp/repo/f"
records "past a tag, dirty" "$h-dirty" "v0.1.0-2-g$h-dirty"
q git -C "$tmp/repo" checkout -- f

# Only release tags count: v<digit>...
q git -C "$tmp/repo" tag -a -m other board-test-1
q git -C "$tmp/repo" tag -a -m other version-x
records "a tag that isn't a release" "$h" "v0.1.0-2-g$h"

q git -C "$tmp/repo" tag -a -m "SOS v0.2.0-rc.1" v0.2.0-rc.1
records "on a candidate" "$h" "v0.2.0-rc.1"
commit four
h=$(head12)
records "past a candidate" "$h" "v0.2.0-rc.1-1-g$h"

# A release and its candidate on one commit (#779): git describe picks the newer annotated tag,
# so a final tag dated before its candidate, or a lightweight one, loses; with TAG the build
# records exactly the tag it is building.
q git -C "$tmp/repo" tag -a -m "SOS v0.2.0-rc.2" v0.2.0-rc.2
GIT_COMMITTER_DATE="2000-01-01T00:00:00Z" q git -C "$tmp/repo" tag -a -m "SOS v0.2.0" v0.2.0
records "a release dated before its candidate, no TAG" "$h" "v0.2.0-rc.2"
records --tag v0.2.0 "a release dated before its candidate, TAG" "$h" "v0.2.0"
records --tag v0.2.0-rc.2 "the candidate on the same commit, TAG" "$h" "v0.2.0-rc.2"
q git -C "$tmp/repo" tag -d v0.2.0
q git -C "$tmp/repo" tag v0.2.0
records --tag v0.2.0 "a lightweight release tag, TAG" "$h" "v0.2.0"
echo dirty >>"$tmp/repo/f"
records --tag v0.2.0 "TAG, dirty" "$h-dirty" "v0.2.0-dirty"
q git -C "$tmp/repo" checkout -- f
# TAG on a commit that doesn't carry it, or a tag that doesn't exist: the build fails.
for t in v0.1.0 v9.9.9; do
    if cmake -DSRC="$tmp/repo" -DOUT="$tmp/v.c" -DTAG=$t -P "$root/cmake/version.cmake" \
            >"$tmp/out" 2>&1; then
        echo "FAIL: TAG $t, not on the commit, was accepted"
        failed=$((failed + 1))
    elif ! grep -q "is not tagged $t" "$tmp/out"; then
        echo "FAIL: TAG $t: no \"is not tagged\" in:"; sed 's/^/    /' "$tmp/out"
        failed=$((failed + 1))
    fi
done

# The file is rewritten only when its text changes (an unchanged tree doesn't relink).
cmake -DSRC="$tmp/repo" -DOUT="$tmp/v.c" -P "$root/cmake/version.cmake" >/dev/null 2>&1
touch -d '2000-01-01' "$tmp/v.c"
cmake -DSRC="$tmp/repo" -DOUT="$tmp/v.c" -P "$root/cmake/version.cmake" >/dev/null 2>&1
if [[ $(stat -c %Y "$tmp/v.c") -ne $(date -d '2000-01-01' +%s) ]]; then
    echo "FAIL: an unchanged version rewrote the file"
    failed=$((failed + 1))
fi

[[ $failed -eq 0 ]] && echo "version.cmake: all checks passed"
exit "$failed"
