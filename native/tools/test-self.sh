#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# test-self.sh <compiler's directory> <SOS checkout>: builds the compiler as a program for SOS (build-self.sh), then
# lets that program, in the emulator, compile and link its own sources, and compares every file with what the PC's
# compiler makes. About 35 minutes of processor time; JOBS (4) at once. PYTHON: one with the `unicorn` package.
set -euo pipefail
tcc=$(cd "${1:?usage: test-self.sh <compiler\'s directory> <SOS checkout>}" && pwd)
sos=$(cd "${2:?usage: test-self.sh <compiler\'s directory> <SOS checkout>}" && pwd)
cd "$(dirname "${BASH_SOURCE[0]}")/.."
export MEM=8388608 tcc sos                  # the most `native -m` gives
one() {                                     # a line of out/self/jobs, with the paths of out/root
    local line=$1 o rest
    o=$(basename "${line%% *}")
    rest=$(sed -E 's, -I\./, -Iself/,g; s, -I\.( |$), -Iself ,g; s, -I/[^ ]*/out/self/src/?, -Iself/,g
                   s,-c (/[^ ]*/out/self/src/)?source/,-c self/source/,; s/ -DTCC_GITHASH=[^ ]*//' <<< "${line#* }")
    # shellcheck disable=SC2086 # words
    tools/both.sh "$tcc" "$sos" "tmp/$o" $rest -O2 -DCONFIG_TCC_SEMLOCK=0 -DCONFIG_TCC_STATIC -DCONFIG_TCC_BCHECK=0 \
        -DCONFIG_TCC_BACKTRACE=0 -DLIBTCCAPI=
}
if [ "${ONE:-}" ]; then one "$ONE"; exit; fi
tools/libc.sh "$tcc" > /dev/null
tools/build-self.sh "$tcc"
tools/root.sh "$tcc"
mkdir out/root/self
(cd out/self/src && tar cf - --exclude=lib --exclude=win32 --exclude=docs .) | tar xf - -C out/root/self
failed=0
xargs -d '\n' -P "${JOBS:-4}" -I{} env ONE={} nice "$0" "$tcc" "$sos" < out/self/jobs > out/self/result || failed=1
grep -v '^same' out/self/result || true
echo "$(grep -c '^same' out/self/result) of $(wc -l < out/self/jobs) files are the same"
[ $failed = 0 ] || exit 1
objects=$(cd out/root && ls tmp/[0-9][0-9][0-9].o)
# Without --gc-sections the linker holds all of the objects at once, and 8 MB is about what it needs.
# shellcheck disable=SC2086 # words
tools/both.sh "$tcc" "$sos" tmp/tcc -Wl,--gc-sections lib/tcc/sos.o $objects lib/tcc/libc.a lib/tcc/libtcc1.a \
    lib/tcc/fp/libtcc1-fp-vfpv4-sp-armv8m.a
