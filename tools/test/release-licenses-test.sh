#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of tools/release/licenses.sh: with stand-in source trees, no SDK or submodules. It must
# write the bundle with every text when all are there, and refuse (exit 1, no bundle) when any
# one is missing or empty, when a header has no notice, or when lua.h has no license text.
# Exits with the number of failed checks.
#
# Usage: tools/test/release-licenses-test.sh

set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
licenses=$root/tools/release/licenses.sh
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
failed=0
T=v0.1.0-rc.9
bundle=sos-$T-licenses.tar.gz

ok() { echo "ok: $1"; }
fail() { echo "FAIL: $1"; failed=$((failed + 1)); }

# The source files licenses.sh reads, relative to the stand-in trees in $tmp/src. The SD card
# library's and lwext4's licenses are read from their copies in this repository (lib/sdcard,
# lib/lwext4), not from a stand-in.
SOURCES=(
    sdk/LICENSE.TXT
    sdk/lib/lwip/COPYING
    sdk/lib/tinyusb/LICENSE
    sdk/lib/cyw43-driver/LICENSE
    sdk/lib/cyw43-driver/LICENSE.RP
    sdk/src/rp2_common/pico_printf/printf.c
    sdk/src/rp2_common/pico_stdio_usb/stdio_usb_descriptors.c
    sdk/src/rp2_common/cmsis/stub/CMSIS/Device/RP2350/Source/system_RP2350.c
    newlib/COPYING.NEWLIB
    wolfssl/COPYING
    wolfssl/LICENSING
    wolfssh/LICENSING
    zlib/LICENSE
    lua/lua.h
)

# The bundle's entries when every text is there.
ENTRIES=(
    LICENSE THIRD_PARTY.md
    licenses/pico-sdk.txt licenses/lwip.txt licenses/tinyusb.txt
    licenses/cyw43-driver.txt licenses/cyw43-driver-raspberry-pi.txt
    licenses/pico-sdk-printf-mit.txt licenses/pico-sdk-usb-descriptors-mit.txt
    licenses/cmsis-apache-2.0.txt licenses/newlib.txt licenses/wolfssl-gpl-3.0.txt
    licenses/wolfssl.txt licenses/wolfssh.txt licenses/sd-card-library.txt
    licenses/lwext4.txt licenses/lwext4-gpl-2.0.txt licenses/micropython-mit.txt
    licenses/micropython-re1.5-bsd-3-clause.txt licenses/zlib.txt licenses/unicode.txt licenses/lua.txt
)

# stand_in: fresh stand-in trees, every file with what licenses.sh looks for.
stand_in() {
    rm -rf "$tmp/src"
    local f
    for f in "${SOURCES[@]}"; do
        mkdir -p "$(dirname "$tmp/src/$f")"
        case $f in
        *.c)
            printf '/*\n * Copyright (c) 2026 Someone\n * SPDX-License-Identifier: MIT\n */\n\n#include <x.h>\nint x;\n' \
                > "$tmp/src/$f" ;;
        lua/lua.h)
            printf '#define LUA_VERSION 5\n/*****\n* Copyright (C) 1994-2025 Lua.org, PUC-Rio.\n*\n* Permission is hereby granted, free of charge, ...\n*/\n' \
                > "$tmp/src/$f" ;;
        *) echo "license text of $f" > "$tmp/src/$f" ;;
        esac
    done
}

# run <out dir>: licenses.sh on the stand-in trees; prints its output, returns its status.
# Under a UTF-8 locale where there is one: its file order differs from C's, and the bundle's
# must not (the lwext4 sections below).
utf8=$(grep -i '^en_US\.utf-\?8$' <<< "$(locale -a 2>/dev/null)" | head -n 1 || true)
utf8=${utf8:-C}
run() {
    LC_ALL=$utf8 PICO_SDK_PATH=$tmp/src/sdk NEWLIB_LICENSE=$tmp/src/newlib/COPYING.NEWLIB \
        WOLFSSL_ROOT=$tmp/src/wolfssl WOLFSSH_ROOT=$tmp/src/wolfssh \
        LUA_ROOT=$tmp/src/lua ZLIB_ROOT=$tmp/src/zlib "$licenses" "$T" "$1" 2>&1
}

# refused <description> <out dir>: licenses.sh must exit 1 and write no bundle.
refused() {
    local out got
    out=$(run "$2"); got=$?
    if [[ $got == 1 && ! -e $2/$bundle ]]; then
        ok "$1"
    else
        fail "$1: exit $got, want 1 and no bundle"; echo "$out" | sed 's/^/  /'
    fi
}

# All there: the bundle has exactly the expected entries, and the notices are the headers'.
stand_in
out=$(run "$tmp/out"); got=$?
if [[ $got == 0 && -s $tmp/out/$bundle ]]; then
    ok "all texts there: bundle written"
    listing=$(tar -tzf "$tmp/out/$bundle" | grep -v '/$' | sed "s|^sos-$T-licenses/||" | sort)
    want=$(printf '%s\n' "${ENTRIES[@]}" | sort)
    if [[ $listing == "$want" ]]; then
        ok "bundle has the ${#ENTRIES[@]} expected entries"
    else
        fail "bundle entries differ"; diff <(echo "$want") <(echo "$listing") | sed 's/^/  /'
    fi
    mkdir -p "$tmp/x" && tar -xzf "$tmp/out/$bundle" -C "$tmp/x"
    d=$tmp/x/sos-$T-licenses/licenses
    if grep -q 'SPDX-License-Identifier: MIT' "$d/pico-sdk-printf-mit.txt" &&
        ! grep -q 'include\|int x' "$d/pico-sdk-printf-mit.txt"; then
        ok "a header notice stops before the code"
    else
        fail "header notice: $(cat "$d/pico-sdk-printf-mit.txt")"
    fi
    if grep -q 'Permission is hereby granted' "$d/lua.txt" && ! grep -q LUA_VERSION "$d/lua.txt"
    then
        ok "lua.txt is the license comment of lua.h"
    else
        fail "lua.txt: $(cat "$d/lua.txt")"
    fi
    # lwext4's files carry different notices: each one's is in lwext4.txt under its path, the
    # ones with other names or terms among them, the code left out, and the file SOS doesn't
    # build not there. The GPL-2.0 text is upstream's LICENSE.
    lw=$d/lwext4.txt
    missing=""
    for want in '==== lwext4: src/ext4_fs.c ====' '==== lwext4: include/misc/tree.h ====' \
                'Niels Provos' 'RSA Data Security, Inc. MD4 Message-Digest' 'Zheng Liu' \
                'Kaho Ng' 'Regents of the University of California' 'Frantisek Princ' \
                'either version 2'; do
        grep -qF -- "$want" "$lw" || missing+=" [$want]"
    done
    if [[ -z $missing ]] && ! grep -q 'ext4_xattr\.c ====\|^#include\|^#define' "$lw" &&
       cmp -s "$d/lwext4-gpl-2.0.txt" "$root/lib/lwext4/LICENSE"; then
        ok "lwext4.txt has each file's own notice, and its GPL text is upstream's LICENSE"
    else
        fail "lwext4's notices: missing$missing, or code or ext4_xattr.c in $lw, or another GPL text"
    fi
    # The sections are in the C locale's order whatever the caller's is, so the bundle's bytes
    # are the same wherever it is made: ext4.c before ext4_balloc.c ('.' sorts before '_' in C,
    # after it in en_US.UTF-8, which run() asks for). A machine without that locale can't show
    # the difference, and says so.
    sections=$(grep '^==== lwext4: ' "$lw")
    first=$(grep -n 'src/ext4\.c ====' <<< "$sections" | cut -d: -f1)
    second=$(grep -n 'src/ext4_balloc\.c ====' <<< "$sections" | cut -d: -f1)
    if [[ $utf8 == C ]]; then
        echo "skipped: lwext4.txt's order under another locale (this machine has no en_US.UTF-8)"
    elif [[ -n $first && -n $second && $first -lt $second ]]; then
        ok "lwext4.txt's sections are in the C locale's order, made under $utf8"
    else
        fail "lwext4.txt's sections aren't in the C locale's order"; echo "$sections" | head -5
    fi
    # The Wi-Fi driver's two licenses ship too: a text, not the driver (build-targets.md §6).
    if cmp -s "$d/cyw43-driver.txt" "$tmp/src/sdk/lib/cyw43-driver/LICENSE" &&
       cmp -s "$d/cyw43-driver-raspberry-pi.txt" "$tmp/src/sdk/lib/cyw43-driver/LICENSE.RP"; then
        ok "the cyw43-driver's two licenses are its own texts"
    else
        fail "the cyw43-driver's licenses aren't its LICENSE and LICENSE.RP"
    fi
else
    fail "all texts there: exit $got"; echo "$out" | sed 's/^/  /'
fi

# Each source missing, then empty: refused with no bundle.
n=0
for f in "${SOURCES[@]}"; do
    n=$((n + 1))
    stand_in; rm "$tmp/src/$f"
    refused "missing $f" "$tmp/out-gone-$n"
    stand_in; : > "$tmp/src/$f"
    refused "empty $f" "$tmp/out-empty-$n"
done

# A header without a notice, and lua.h without its license comment.
stand_in
printf '/* just a comment */\n#include <x.h>\n' > "$tmp/src/sdk/src/rp2_common/pico_printf/printf.c"
refused "printf.c header without a notice" "$tmp/out-nonotice"
stand_in
printf '#define LUA_VERSION 5\n' > "$tmp/src/lua/lua.h"
refused "lua.h without its license comment" "$tmp/out-nolua"

# lwext4's list (cmake/lwext4.cmake) against the notices taken: a built file whose notice the
# script doesn't take is refused, wherever it is and however the list spells it.
list=$tmp/lwext4.cmake
with_list() {                           # <sed expression on the real list>
    sed "$1" "$root/cmake/lwext4.cmake" > "$list"
}
stand_in
# shellcheck disable=SC2016  # ${...} below is CMake's text
{
with_list 's|^set(LWEXT4_SOURCES$|&\n    ${LWEXT4_DIR}/blockdev/linux/file_dev.c|'
LWEXT4_LIST=$list refused "lwext4: a built file in a directory that isn't read" "$tmp/out-lw-dir"
with_list 's|^set(LWEXT4_SOURCES$|&\n    ${LWEXT4_DIR}/src/ext4_xattr.c|'
LWEXT4_LIST=$list refused "lwext4: ext4_xattr.c among the built files" "$tmp/out-lw-xattr"
with_list 's|^set(LWEXT4_SOURCES$|&\n    ${CMAKE_CURRENT_LIST_DIR}/../lib/lwext4/src/ext4_fs.c|'
LWEXT4_LIST=$list refused "lwext4: a built file named another way" "$tmp/out-lw-spelt"
with_list 's|${LWEXT4_DIR}/src/ext4_trans.c)|${LWEXT4_DIR}/src/ext4-new.c ${LWEXT4_DIR}/src/ext4_trans.c)|'
LWEXT4_LIST=$list refused "lwext4: two files on a line, one without a notice" "$tmp/out-lw-two"
with_list 's|^set(LWEXT4_SOURCES$|set(LWEXT4_FILES|'
LWEXT4_LIST=$list refused "lwext4: no list read" "$tmp/out-lw-none"
{ cat "$root/cmake/lwext4.cmake"; echo 'list(APPEND LWEXT4_SOURCES ${LWEXT4_DIR}/blockdev/linux/file_dev.c)'; } > "$list"
LWEXT4_LIST=$list refused "lwext4: a file appended to the list" "$tmp/out-lw-append"
printf 'target_sources(sos PRIVATE ${LWEXT4_SOURCES} ${LWEXT4_XATTR_SOURCES})\n' > "$tmp/users.txt"
LWEXT4_USERS=$tmp/users.txt refused "lwext4: the image builds ext4_xattr.c" "$tmp/out-lw-users"
printf 'target_sources(sos PRIVATE ${LWEXT4_DIR}/src/ext4_xattr.c)\n' > "$tmp/users.txt"
LWEXT4_USERS=$tmp/users.txt refused "lwext4: the image builds ext4_xattr.c by its path" "$tmp/out-lw-path"
LWEXT4_USERS=$tmp/none.txt refused "lwext4: no file to read the image's sources from" "$tmp/out-lw-nousers"
LWEXT4_LIST=$tmp/none.cmake refused "lwext4: no list file" "$tmp/out-lw-nolist"
}
# shellcheck disable=SC2016
with_list 's|^    ${LWEXT4_DIR}/src/ext4_fs.c$|    # a comment in the list\n&  # and one after a name|'
out=$(LWEXT4_LIST=$list run "$tmp/out-lw-same"); got=$?
if [[ $got == 0 ]]; then ok "lwext4: the list as it is, with comments in it, read from another file"
else fail "lwext4: the real list refused: exit $got"; echo "$out" | sed 's/^/  /'; fi

# package.sh refuses a bundle without each text it lists: the list is this bundle's, so a text
# added to licenses.sh is required there too (#895).
required=$(sed -n '/^for want in /,/; do$/p' "$root/tools/release/package.sh" |
           sed -e 's/^for want in //' -e 's/; do$//' -e 's/\\$//' | tr -s ' \n' '\n' |
           grep -v '^$' | sort)
if [[ $required == "$(printf '%s\n' "${ENTRIES[@]}" | sort)" ]]; then
    ok "package.sh requires every entry of the bundle"
else
    fail "package.sh's required list differs from the bundle's entries"
    diff <(printf '%s\n' "${ENTRIES[@]}" | sort) <(echo "$required") | sed 's/^/  /'
fi

# Bad usage.
"$licenses" "$T" >/dev/null 2>&1; got=$?
if [[ $got == 2 ]]; then ok "one argument: usage, exit 2"; else fail "one argument: exit $got"; fi

echo "release-licenses-test: $failed failed"
exit "$failed"
