#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of tools/lint-fs-headers.py (#1198) on fixtures: an include of ff.h or of lwext4's
# ext4.h outside src/fs fails, whatever its spelling; src/fs, tests/, lib/ and the layer's own
# fs/ext4_*.h pass. Exits with the number of failed checks.
#
# Usage: tools/test/lint-fs-headers-test.sh

set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
failed=0
fail() { echo "FAIL: $*"; failed=$((failed + 1)); }

# A clean tree: what may include the headers.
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
    echo '#include <stdint.h>' >"$tmp/t/src/files/sdcard.c"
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

# A file that had none and gains one.
fresh
printf '#include "diskio.h"\n' >>"$tmp/t/src/files/sdcard.c"
run
[[ $status -eq 1 ]] || fail "diskio.h: status $status, not 1: $out"
[[ $out == *'src/files/sdcard.c:2: includes "diskio.h"'* ]] || fail "diskio.h: $out"

if [[ $failed -eq 0 ]]; then
    echo "lint-fs-headers: all passed"
fi
exit "$failed"
