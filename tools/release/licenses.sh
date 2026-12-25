#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# The license texts an image built from a release must ship with: SOS's LICENSE and
# THIRD_PARTY.md, and the license of each library an image links (BSD, MIT, Apache-2.0 and zlib
# ask for their notice to go with a binary; wolfSSL's GPL and lwext4's with the
# source offer).
# The Wi-Fi driver's two licenses are among them: every target with networking links it, and a
# license text is not the driver (a release publishes no image, docs/design/build-targets.md §6).
# Published with every release, for anyone who builds and passes an image on. Run with the SDK the release builds with (.github/workflows/release.yml,
# the deps job), like tools/release/deps.sh: the Pico SDK at $PICO_SDK_PATH, the submodules in lib/ unless
# WOLFSSL_ROOT, WOLFSSH_ROOT, LUA_ROOT or ZLIB_ROOT name other trees, the SD card library's
# driver and lwext4 from their copies in this repository (lib/sdcard, lib/lwext4), and the C
# library's license at $NEWLIB_LICENSE (default: the Arch package's, as in the release
# container). OUTDIR is relative to the repository's top.
# The list follows what the release preset's image links (its link map, 2026-12-06: the others
# link less): the SDK is BSD-3 but for three files under other terms, whose own notices are taken
# from their headers, and the Wi-Fi driver.
#
#   tools/release/licenses.sh TAG OUTDIR
#
# Writes OUTDIR/sos-TAG-licenses.tar.gz, unpacking to sos-TAG-licenses/ with LICENSE,
# THIRD_PARTY.md and licenses/<library>.txt. Exits 1 if any text is missing: the bundle is never
# written with a gap.

set -euo pipefail
export LC_ALL=C     # a glob's order is the locale's: the same bytes wherever this runs
cd "$(dirname "$0")/../.."
root=$PWD

if [[ $# -ne 2 ]]; then
    echo "usage: tools/release/licenses.sh TAG OUTDIR" >&2
    exit 2
fi
tag=$1 out=$2
sdk=${PICO_SDK_PATH:?PICO_SDK_PATH is not set}
wolfssl=${WOLFSSL_ROOT:-$root/lib/wolfssl}
wolfssh=${WOLFSSH_ROOT:-$root/lib/wolfssh}
sdcard=$root/lib/sdcard
lwext4=$root/lib/lwext4
# What the build takes of lwext4. The two variables are the test's, for a list that is wrong.
lwext4_list=${LWEXT4_LIST:-$root/cmake/lwext4.cmake}
lwext4_users=${LWEXT4_USERS:-$root/CMakeLists.txt}
lua=${LUA_ROOT:-$root/lib/lua}
zlib=${ZLIB_ROOT:-$root/lib/zlib}
newlib=${NEWLIB_LICENSE:-/usr/share/licenses/arm-none-eabi-newlib/COPYING.NEWLIB}

name=sos-$tag-licenses
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
dir=$work/$name
mkdir -p "$dir/licenses"

# take <source file> <name in licenses/>
take() {
    [[ -s $1 ]] || { echo "licenses: no $1" >&2; exit 1; }
    cp "$1" "$dir/licenses/$2.txt"
}
cp LICENSE THIRD_PARTY.md "$dir/"
take "$sdk/LICENSE.TXT" pico-sdk                    # also covers the copied pico-examples files
take "$sdk/lib/lwip/COPYING" lwip
take "$sdk/lib/tinyusb/LICENSE" tinyusb
take "$sdk/lib/cyw43-driver/LICENSE" cyw43-driver                # non-commercial use only
take "$sdk/lib/cyw43-driver/LICENSE.RP" cyw43-driver-raspberry-pi  # with Raspberry Pi chips only
# header <file> <name>: a source file's leading comment (its notice), up to its first code line.
header() {
    [[ -s $1 ]] || { echo "licenses: no $1" >&2; exit 1; }
    sed '/^[[:space:]]*#\|^[A-Za-z_]/,$d' "$1" > "$dir/licenses/$2.txt"
    grep -qi 'copyright\|license' "$dir/licenses/$2.txt" ||
        { echo "licenses: no notice at the top of $1" >&2; exit 1; }
}
header "$sdk/src/rp2_common/pico_printf/printf.c" pico-sdk-printf-mit
header "$sdk/src/rp2_common/pico_stdio_usb/stdio_usb_descriptors.c" pico-sdk-usb-descriptors-mit
header "$sdk/src/rp2_common/cmsis/stub/CMSIS/Device/RP2350/Source/system_RP2350.c" cmsis-apache-2.0
take "$newlib" newlib
take "$wolfssl/COPYING" wolfssl-gpl-3.0
take "$wolfssl/LICENSING" wolfssl
take "$wolfssh/LICENSING" wolfssh
take "$sdcard/LICENSE" sd-card-library
# lwext4 (the card's file system since ext4.md §17, step 1) has no one notice: each file is
# under the one in its header, and they differ (BSD-3-Clause with several sets of names; the
# hash's with RSA Data Security's MD4 notice; queue.h's and tree.h's own BSD notices;
# ext4_extent.c GPL-2.0-or-later). So lwext4.txt is the leading comment of every file the image
# builds or includes, each under its path: every source but ext4_xattr.c (not built: extended
# attributes are compiled out, cmake/lwext4.cmake) and every header. Upstream's LICENSE, the
# GPL-2.0 text ext4_extent.c's notice refers to, goes beside it (THIRD_PARTY.md).
: > "$dir/licenses/lwext4.txt"
for f in "$lwext4"/src/*.c "$lwext4"/include/*.h "$lwext4"/include/misc/*.h; do
    [[ $f == */src/ext4_xattr.c ]] && continue
    [[ -s $f ]] || { echo "licenses: no $f" >&2; exit 1; }
    notice=$(sed '/^[[:space:]]*#\|^[A-Za-z_]/,$d' "$f")
    grep -qi 'copyright' <<<"$notice" ||
        { echo "licenses: no notice at the top of $f" >&2; exit 1; }
    printf '==== lwext4: %s ====\n%s\n\n' "${f#"$lwext4"/}" "$notice" >> "$dir/licenses/lwext4.txt"
done
# Every file of LWEXT4_SOURCES (cmake/lwext4.cmake), the list an image builds, is among them:
# one added there under a directory the loop above doesn't read stops here instead of shipping
# without its notice. The list is named once in its file, so nothing is added to it out of this
# check's sight. ext4_xattr.c is in a list of its own, and CMakeLists.txt may name neither it
# nor that list until this script takes its notice too.
# shellcheck disable=SC2016  # ${LWEXT4_DIR} is CMake's text, matched as it stands
lwext4_var='${LWEXT4_DIR}/'
[[ -s $lwext4_list && -s $lwext4_users ]] ||
    { echo "licenses: no $lwext4_list or no $lwext4_users" >&2; exit 1; }
named=$(grep -c 'LWEXT4_SOURCES' "$lwext4_list" || true)
[[ $named == 1 ]] ||
    { echo "licenses: $lwext4_list names LWEXT4_SOURCES $named times: the list is read where it is set, once" >&2; exit 1; }
built_list=$(awk '/^set\(LWEXT4_SOURCES/ { on = 1; sub(/^set\(LWEXT4_SOURCES/, "") }
    on { sub(/#.*/, ""); end = sub(/\).*/, ""); for (i = 1; i <= NF; i++) print $i; if (end) exit }' \
    "$lwext4_list")
built=0
while read -r s; do
    [[ -n $s ]] || continue
    [[ $s == "$lwext4_var"* ]] ||
        { echo "licenses: cmake/lwext4.cmake builds $s, which isn't under lib/lwext4" >&2; exit 1; }
    grep -qxF "==== lwext4: ${s#"$lwext4_var"} ====" "$dir/licenses/lwext4.txt" ||
        { echo "licenses: cmake/lwext4.cmake builds $s, and its notice wasn't taken" >&2; exit 1; }
    built=$((built + 1))
done <<< "$built_list"
((built >= 1)) || { echo "licenses: no lwext4 sources read from cmake/lwext4.cmake" >&2; exit 1; }
if grep -q 'LWEXT4_XATTR_SOURCES\|ext4_xattr' "$lwext4_users"; then
    echo "licenses: $lwext4_users builds ext4_xattr.c, and its notice isn't taken" >&2
    exit 1
fi
take "$lwext4/LICENSE" lwext4-gpl-2.0
# MicroPython, in images with SOS_FEATURE_PYTHON only (no preset has it), and the regular expressions in it.
take lib/micropython/LICENSE micropython-mit
take lib/micropython/lib/re1.5/LICENSE micropython-re1.5-bsd-3-clause
take "$zlib/LICENSE" zlib
take src/shell/UNICODE-LICENSE.txt unicode              # the column-width table's data
# Lua's license is the comment at the end of lua.h, from its copyright line to the comment's end.
[[ -s $lua/lua.h ]] || { echo "licenses: no $lua/lua.h" >&2; exit 1; }
sed -n '/^\* Copyright (C) [0-9-]* Lua\.org/,/^\*\//p' "$lua/lua.h" > "$dir/licenses/lua.txt"
grep -q 'Permission is hereby granted' "$dir/licenses/lua.txt" ||
    { echo "licenses: no license text at the end of $lua/lua.h" >&2; exit 1; }

# The same bytes from the same texts: fixed modes, owner, order and times, and no gzip time.
find "$work/$name" -type d -exec chmod 755 {} + && find "$work/$name" -type f -exec chmod 644 {} +
mkdir -p "$out"
tar -c --sort=name --owner=0 --group=0 --numeric-owner --mtime=@0 -C "$work" "$name" |
    gzip -n -9 > "$out/$name.tar.gz"
echo "licenses: $out/$name.tar.gz:"
tar -tzf "$out/$name.tar.gz" | sed 's/^/  /'
