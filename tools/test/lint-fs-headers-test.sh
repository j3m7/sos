#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of tools/lint-fs-headers.py (#1198) on fixtures: an include of ff.h or of lwext4's
# ext4.h outside src/fs fails, whatever its spelling; src/fs, tests/, lib/ and the layer's own
# fs/ext4_*.h pass; a stale allow-list entry fails. Exits with the number of failed checks.
#
# Usage: tools/test/lint-fs-headers-test.sh

set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
failed=0
fail() { echo "FAIL: $*"; failed=$((failed + 1)); }

# A clean tree: what may include the headers, and an allow-list entry that is true.
fresh() {
    rm -rf "$tmp/t"
    mkdir -p "$tmp/t/tools" "$tmp/t/src/fs" "$tmp/t/src/files" "$tmp/t/tests/stubs" "$tmp/t/lib/x"
    echo '#include "ff.h"' >"$tmp/t/src/fs/fs_fat.c"
    echo '#include <ext4.h>' >"$tmp/t/src/fs/ext4_board.c"
    echo '/* the layer'"'"'s own */' >"$tmp/t/src/fs/ext4_format.h"
    echo '#include "ff.h"' >"$tmp/t/tests/test_x.c"
    echo '#include "ff.h"' >"$tmp/t/tests/stubs/ff.h"
    echo '#include "ext4_fs.h"' >"$tmp/t/lib/x/x.c"
    printf '#include "fs/fs.h"\n#include "fs/ext4_format.h"\n// #include "ff.h"\n' \
        >"$tmp/t/src/files/clean.c"
    printf '#include <stdint.h>\n#include "diskio.h"\n' >"$tmp/t/src/files/sdcard.c"
    echo 'src/files/sdcard.c | diskio.h | the fixture' >"$tmp/t/tools/lint-fs-headers.allow"
}
run() {
    out=$(python3 "$root/tools/lint-fs-headers.py" "$tmp/t" 2>&1)
    status=$?
}

fresh
run
[[ $status -eq 0 ]] || fail "clean tree: status $status: $out"

# A file not on the list that includes ff.h: named with its line and the header.
fresh
printf '#include <stdio.h>\n#include "ff.h"\n' >"$tmp/t/src/files/new.c"
run
[[ $status -eq 1 ]] || fail "ff.h: status $status, not 1: $out"
[[ $out == *'src/files/new.c:2: includes "ff.h"'* ]] || fail "ff.h not reported: $out"

# Other spellings: a path before the name, <...>, `# include`, ffx.h, ffconf.h, a tools/ source.
fresh
printf '# include <fatfs/source/ffconf.h>\n  #include "files/ffx.h"\n' >"$tmp/t/src/files/spelt.h"
echo '#include "../lib/fatfs/source/ff.h"' >"$tmp/t/tools/host.c"
run
[[ $status -eq 1 ]] || fail "spellings: status $status, not 1: $out"
[[ $out == *'src/files/spelt.h:1: includes "fatfs/source/ffconf.h"'* ]] || fail "ffconf.h: $out"
[[ $out == *'src/files/spelt.h:2: includes "files/ffx.h"'* ]] || fail "ffx.h: $out"
[[ $out == *'tools/host.c:1: includes "../lib/fatfs/source/ff.h"'* ]] || fail "tools/: $out"

# lwext4's headers: ext4.h, and one of its ext4_*.h behind a path that isn't the layer's.
fresh
mkdir -p "$tmp/t/src/core"
printf '#include <ext4.h>\n#include "lwext4/include/ext4_fs.h"\n#include "fs/ext4_nope.h"\n' \
    >"$tmp/t/src/core/x.c"
run
[[ $status -eq 1 ]] || fail "ext4.h: status $status, not 1: $out"
[[ $out == *'src/core/x.c:1: includes "ext4.h"'* ]] || fail "ext4.h not reported: $out"
[[ $out == *'src/core/x.c:2: includes "lwext4/include/ext4_fs.h"'* ]] || fail "ext4_fs.h: $out"
[[ $out == *'src/core/x.c:3: includes "fs/ext4_nope.h"'* ]] || fail "fs/ext4_nope.h: $out"

# An allowed file that adds a header its entry doesn't list.
fresh
echo '#include "ff.h"' >>"$tmp/t/src/files/sdcard.c"
run
[[ $status -eq 1 ]] || fail "unlisted header: status $status, not 1: $out"
[[ $out == *'src/files/sdcard.c:3: includes "ff.h"'* ]] || fail "unlisted header: $out"

# Stale entries: the file no longer includes it, includes less than listed, is gone, isn't checked.
fresh
echo '#include <stdint.h>' >"$tmp/t/src/files/sdcard.c"
run
[[ $status -eq 1 ]] || fail "stale: status $status, not 1: $out"
[[ $out == *'lint-fs-headers.allow:1: stale entry: src/files/sdcard.c no longer includes diskio.h; remove it'* ]] ||
    fail "stale entry not reported: $out"

fresh
echo 'src/files/sdcard.c | diskio.h ff.h | the fixture' >"$tmp/t/tools/lint-fs-headers.allow"
run
[[ $status -eq 1 && $out == *'no longer includes ff.h; take it off the entry'* ]] ||
    fail "a header gone from an entry: status $status: $out"

fresh
rm "$tmp/t/src/files/sdcard.c"
run
[[ $status -eq 1 && $out == *'stale entry: src/files/sdcard.c no longer exists; remove it'* ]] ||
    fail "a gone file: status $status: $out"

fresh
echo 'tests/test_x.c | ff.h | the fixture' >>"$tmp/t/tools/lint-fs-headers.allow"
run
[[ $status -eq 1 && $out == *"stale entry: tests/test_x.c isn't checked"* ]] ||
    fail "an unchecked file: status $status: $out"

# A bad allow-list: status 2.
fresh
echo 'src/files/sdcard.c | diskio.h' >"$tmp/t/tools/lint-fs-headers.allow"
run
[[ $status -eq 2 ]] || fail "no reason: status $status, not 2: $out"
fresh
echo 'src/files/sdcard.c | stdio.h | the fixture' >"$tmp/t/tools/lint-fs-headers.allow"
run
[[ $status -eq 2 ]] || fail "a header not refused: status $status, not 2: $out"

if [[ $failed -eq 0 ]]; then
    echo "lint-fs-headers: all passed"
fi
exit "$failed"
