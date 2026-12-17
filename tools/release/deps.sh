#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# The release notes' dependency table (issue #658): each library a release image is built from,
# with the version its own headers state and the commit it was taken at. Run with the SDK and
# libraries the release builds with (.github/workflows/release.yml, the deps job): the Pico SDK at $PICO_SDK_PATH, the
# others as the build takes them, the submodules in lib/ unless WOLFSSL_ROOT, WOLFSSH_ROOT,
# LUA_ROOT or ZLIB_ROOT name other trees (local.cmake's overrides, given in the environment).
# The SD card library, FatFs and lwext4 are copies in this repository (lib/sdcard, lib/fatfs,
# lib/lwext4): their rows give the upstream release and commit each copy's UPSTREAM file
# records, SOS's changes being part of this tree (each copy's SOS-CHANGES.md). lwext4's copy
# is of upstream's master, later than its last release: its row gives the copy's date.
#
#   tools/release/deps.sh > deps.md
#
# Exits 1 if a library or its version can't be found, or a tree has changes from its commit: the
# table is never written with a gap.

set -euo pipefail
cd "$(dirname "$0")/../.."
root=$PWD

sdk=${PICO_SDK_PATH:?PICO_SDK_PATH is not set}
wolfssl=${WOLFSSL_ROOT:-$root/lib/wolfssl}
wolfssh=${WOLFSSH_ROOT:-$root/lib/wolfssh}
sdcard=$root/lib/sdcard
fatfs_dir=$root/lib/fatfs
lwext4=$root/lib/lwext4
lua=${LUA_ROOT:-$root/lib/lua}
zlib=${ZLIB_ROOT:-$root/lib/zlib}

# define <file> <macro>: the value of #define <macro> in <file>, quotes dropped.
define() {
    local v
    v=$(sed -nE "s/^#define[[:space:]]+$2[[:space:]]+\"?([^\"[:space:]]+)\"?.*/\1/p" "$1" | head -1)
    [[ -n $v ]] || { echo "deps: no $2 in $1" >&2; exit 1; }
    echo "$v"
}
# commit <dir>: the commit a tree is checked out at, all 40 digits (the release notes pin the
# Pico SDK with it). Exits 1 if the tree has changes:
# the table names commits, and a changed tree is not one.
# Each tree must be a checkout of its own: a plain copy would give the enclosing repository's
# commit (git walks up to it).
commit() {
    local c top
    top=$(git -C "$1" rev-parse --show-toplevel 2>/dev/null) ||
        { echo "deps: $1 is not a git checkout" >&2; exit 1; }
    if [[ $(cd "$1" && pwd -P) != "$(cd "$top" && pwd -P)" ]]; then
        echo "deps: $1 is not a checkout of its own (it is inside $top)" >&2
        exit 1
    fi
    # Stat everything again, so that a file marked assume-unchanged is compared too.
    git -C "$1" update-index -q --really-refresh >/dev/null 2>&1 || true
    c=$(git -C "$1" describe --always --dirty --abbrev=40 --exclude='*' 2>/dev/null) ||
        { echo "deps: $1 is not a git checkout" >&2; exit 1; }
    [[ $c != *-dirty ]] || { echo "deps: $1 has changes from commit ${c%-dirty}" >&2; exit 1; }
    echo "$c"
}

# upstream <dir> <key>: <key>=<value> in a copy's UPSTREAM file.
upstream() {
    local v
    v=$(sed -nE "s/^$2=(.+)$/\1/p" "$1/UPSTREAM" 2>/dev/null | head -1)
    [[ -n $v ]] || { echo "deps: no $2 in $1/UPSTREAM" >&2; exit 1; }
    echo "$v"
}
ff=$fatfs_dir/source/ff.h
[[ -f $ff ]] || { echo "deps: no $ff" >&2; exit 1; }
fatfs=$(sed -nE 's/.*FatFs - Generic FAT Filesystem module +(R[0-9.a-z]+).*/\1/p' "$ff" | head -1)
[[ -n $fatfs ]] || { echo "deps: no FatFs release in $ff" >&2; exit 1; }
# cmakeset <name>: set(<name> <value>) in the SDK's pico_sdk_version.cmake.
cmakeset() {
    local v
    v=$(sed -nE "s/^[[:space:]]*set\($1 ([0-9]+)\)/\1/p" "$sdk/pico_sdk_version.cmake" | head -1)
    [[ -n $v ]] || { echo "deps: no $1 in $sdk/pico_sdk_version.cmake" >&2; exit 1; }
    echo "$v"
}
# One substitution per assignment, so that set -e stops at the first value missing.
sdk_major=$(cmakeset PICO_SDK_VERSION_MAJOR)
sdk_minor=$(cmakeset PICO_SDK_VERSION_MINOR)
sdk_rev=$(cmakeset PICO_SDK_VERSION_REVISION)
lwip_h=$sdk/lib/lwip/src/include/lwip/init.h
lwip_major=$(define "$lwip_h" LWIP_VERSION_MAJOR)
lwip_minor=$(define "$lwip_h" LWIP_VERSION_MINOR)
lwip_rev=$(define "$lwip_h" LWIP_VERSION_REVISION)
wolfssl_v=$(define "$wolfssl/wolfssl/version.h" LIBWOLFSSL_VERSION_STRING)
wolfssh_v=$(define "$wolfssh/wolfssh/version.h" LIBWOLFSSH_VERSION_STRING)
# Lua 5.5's LUA_VERSION_MAJOR and its kin are made from these with a macro: the numbers are here.
lua_major=$(define "$lua/lua.h" LUA_VERSION_MAJOR_N)
lua_minor=$(define "$lua/lua.h" LUA_VERSION_MINOR_N)
lua_rev=$(define "$lua/lua.h" LUA_VERSION_RELEASE_N)
zlib_v=$(define "$zlib/zlib.h" ZLIB_VERSION)
sdk_c=$(commit "$sdk")
lwip_c=$(commit "$sdk/lib/lwip")
wolfssl_c=$(commit "$wolfssl")
wolfssh_c=$(commit "$wolfssh")
sdcard_v=$(upstream "$sdcard" tag)
sdcard_c=$(upstream "$sdcard" commit)
fatfs_c=$(upstream "$fatfs_dir" commit)
lwext4_d=$(upstream "$lwext4" date)
lwext4_c=$(upstream "$lwext4" commit)
lua_c=$(commit "$lua")
zlib_c=$(commit "$zlib")

echo "| Library | Version | Commit |"
echo "|---|---|---|"
echo "| Pico SDK | $sdk_major.$sdk_minor.$sdk_rev | $sdk_c |"
echo "| lwIP (the Pico SDK's) | $lwip_major.$lwip_minor.$lwip_rev | $lwip_c |"
echo "| wolfSSL | $wolfssl_v | $wolfssl_c |"
echo "| wolfSSH | $wolfssh_v | $wolfssh_c |"
echo "| SD card library (carlk3; lib/sdcard, with SOS's changes) | $sdcard_v | $sdcard_c |"
echo "| FatFs (the SD card library's; lib/fatfs, with SOS's changes) | $fatfs | $fatfs_c |"
echo "| lwext4 (lib/lwext4, with SOS's changes) | master, $lwext4_d | $lwext4_c |"
echo "| Lua | $lua_major.$lua_minor.$lua_rev | $lua_c |"
echo "| zlib | $zlib_v | $zlib_c |"
