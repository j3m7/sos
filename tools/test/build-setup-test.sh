#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of what stands between a checkout and its first build, in a scratch directory of its own:
#   tools/build-dir.sh and `just clean-all` with a symlink whose target isn't there (a folder that two computers share),
#   cmake/pico-sdk-version.cmake with an SDK that is too old, and with a PICO_SDK_PATH that begins with ~.
# Exits with the number of failed checks.
#
# Usage: tools/test/build-setup-test.sh

set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
tmp=$(mktemp -d) || exit 1
tmp=$(cd "$tmp" && pwd -P) || exit 1
trap 'rm -rf "$tmp"' EXIT
failed=0
check() {       # check <what> <command...>
    local what=$1
    shift
    if "$@"; then echo "ok: $what"; else echo "FAILED: $what"; failed=$((failed + 1)); fi
}
# shellcheck disable=SC2329  # called by check(), as the next two
says() { grep -qF -- "$1" "$tmp/out" || { cat "$tmp/out"; return 1; }; }
# shellcheck disable=SC2329
refused() { [[ $status != 0 ]]; }
# shellcheck disable=SC2329
passed() { [[ $status == 0 ]]; }
run() { status=0; "$@" > "$tmp/out" 2>&1 || status=$?; }

mkdir -p "$tmp/co/tools" "$tmp/cache"
cp "$root/tools/build-dir.sh" "$tmp/co/tools/"
cp "$root/justfile" "$tmp/co/"
cd "$tmp/co" || exit 1

# --- a checkout that builds in place, and one that keeps its builds under a root
for at in "" "$tmp/cache"; do
    export SOS_BUILD_ROOT=$at
    ln -s "$tmp/elsewhere/build-x" build-x
    run tools/build-dir.sh build-y build-x
    check "root '$at': a link that leads nowhere is refused" refused
    check "... with its target" says "build-x is a link to $tmp/elsewhere/build-x, which isn't on this computer"
    check "... and what to do" says "rm build-x"
    check "... the link is left alone" test -L build-x
    rm -rf build-x build-y
done

# --- the checkout's own link, whose target was deleted
run tools/build-dir.sh build-x
check "a build directory is made" passed
rm -rf "$(readlink build-x)"
run tools/build-dir.sh build-x
check "its own link with the target deleted: made again" passed
check "... and it can be written" touch build-x/file
run tools/build-dir.sh build-x
check "a link that works is left alone" test -f build-x/file

# --- just clean-all
if command -v just > /dev/null; then
    own=$(readlink build-x)
    mkdir -p "$tmp/other" build-real
    touch "$tmp/other/keep" kept
    ln -s "$tmp/other" build-other
    ln -s "$tmp/elsewhere/build-gone" build-gone
    run just --yes clean-all
    check "clean-all passes" passed
    check "... says that a target isn't there" says "build-gone: removing the symlink; what it points to isn't on this computer"
    check "... no build directory or link is left" test -z "$(find . -maxdepth 1 -name 'build*')"
    check "... its own target is gone" test ! -e "$own"
    check "... another's target stays" test -f "$tmp/other/keep"
    check "... other files stay" test -f kept
    run tools/build-dir.sh build-gone
    check "after it the directory is made" test -d build-gone/
else
    echo "no just: clean-all isn't tested"
fi

# --- the SDK
sdk() { run cmake -DFOUND="$1" -DTESTED=2.3.1 -DPICO_SDK_PATH=/opt/sdk -P "$root/cmake/pico-sdk-version.cmake"; }
sdk 2.2.0
check "SDK 2.2.0 is refused" refused
check "... with its place and version" says "The Pico SDK in /opt/sdk is 2.2.0, and SOS needs 2.3.0 or later"
check "... and the command" says "git -C \"/opt/sdk\" checkout 2.3.1"
sdk 2.3.0
check "SDK 2.3.0 is taken" passed
check "... with a warning" says "SOS is built and tested with 2.3.1"
sdk 2.3.1
check "SDK 2.3.1 is taken" passed
check "... without a word" test ! -s "$tmp/out"

cat > "$tmp/home.cmake" <<'C'
include(${ROOT}/cmake/pico-sdk-version.cmake)
sos_pico_sdk_home()
message("path=${PICO_SDK_PATH}=")
C
home() { HOME=/home/ann PICO_SDK_PATH=$1 run cmake -DROOT="$root" "${@:2}" -P "$tmp/home.cmake"; }
# shellcheck disable=SC2088  # the literal ~ is what is tested
home '~/pico/sdk'
check "a ~ in the environment" says "path=/home/ann/pico/sdk="
# shellcheck disable=SC2088
home '/opt/env' '-DPICO_SDK_PATH=~/sdk'
check "a ~ given to CMake, which wins" says "path=/home/ann/sdk="
home '/opt/env' -DPICO_SDK_PATH=/opt/sdk
check "another path stays" says "path=/opt/sdk="
home '/opt/~/sdk'
check "the environment's stays the import's to read" says "path=="

echo "$failed failed"
exit "$failed"
