#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# build.sh <compiler's directory> <-O0 or -O2> <directory>: `lua` there, with the library that sdk/tools/libc.sh has built. Lua is upstream's,
# unchanged; settings.h, signal.h and start.c are ours. Its sources come from SOS_LUA, a directory; or from upstream/ here, in this package's source
# package; or, without git, from lib/lua; or from the tree of lib/lua's commit that tools/deps.sh finds on this PC or fetches. What was used is
# left in sdk/out/lua-source, for the source package.
# LUA_DEFINES and STACK: other settings, for tests/stack.sh and tests/upstream.sh.
set -euo pipefail
tcc=$(cd "${1:?usage: build.sh <compiler\'s directory> <level> <directory>}" && pwd)
level=$2
out=$(cd "$3" && pwd)
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
sos=$(cd "$here/../.." && pwd)
if [[ ${SOS_LUA-} ]]; then
    from=$(cd "$SOS_LUA" && pwd)
elif [[ -d $here/upstream ]]; then
    from=$here/upstream
elif [[ ! -e $sos/.git ]]; then         # a release's source archive
    from=$sos/lib/lua
else
    commit=$("$sos/tools/deps.sh" pins | awk '$1 == "lua" { print $2 }')
    from=$("$sos/tools/deps.sh" copy "$sos/sdk/out/deps" lua "$commit")
fi
core=(lapi lcode lctype ldebug ldo ldump lfunc lgc llex lmem lobject lopcodes lparser lstate lstring ltable ltm lundump lvm lzio)
libraries=(lauxlib lbaselib lcorolib ldblib liolib lmathlib loadlib loslib lstrlib ltablib lutf8lib linit)
files=("${core[@]}" "${libraries[@]}" lua)
files=("${files[@]/%/.c}")
used=$sos/sdk/out/lua-source
rm -rf "$used"
mkdir -p "$used"
cp "$from"/l*.h "${files[@]/#/$from/}" "$used/"
rm -f "$used/ltests.h"                  # only for upstream's own test build
# The heap: 1 MB holds what scripts commonly need, measured in README.md, "Memory". The stack: for LUAI_MAXCCALLS nested calls, with what README.md says to spare.
read -ra defines <<< "${LUA_DEFINES-}"
"$sos/sdk/tools/cc.sh" "$tcc" --libc "$level" -heap-size=1048576 "-stack-size=${STACK:-262144}" "${defines[@]}" -include "$here/settings.h" "-I$here" "-I$used" \
    "${files[@]/#/$used/}" "$here/start.c" -o "$out/lua"
python3 -I "$sos/sdk/tools/apart.py" "$out/lua" > /dev/null
