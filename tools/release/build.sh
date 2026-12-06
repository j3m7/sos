#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# One release image (issue #658), as .github/workflows/release.yml builds it: a CMake preset from
# scratch in a build directory of its own, then sos.uf2, sos.bin and sos.elf copied out under
# release names. The ELF keeps its symbols, for addr2line against a fault record's addresses.
# release.yml builds every preset below but release-dev as a check and publishes none of them
# (docs/design/build-targets.md §6, THIRD_PARTY.md): people build their target from the tag, as
# the release notes and docs/building.md show; release-dev is for testing a candidate on a
# development board (docs/releasing.md).
#
#   tools/release/build.sh PRESET TAG OUTDIR [--describe WANT]
#
# PRESET: one of the supported set (release, minsize, offline, pico2, headless, plus2w), built as
# Release
# (minsize: MinSizeRel) and unsigned:
# the user signs (or seals) for a board, never CI (docs/releasing.md). Or release-dev: the
# release preset signed with the public development key keys/dev-INSECURE-1.pem, for development
# boards that trust it; never for a board that should only run the user's images.
#
# Writes OUTDIR/sos-TAG-PRESET.{uf2,bin,elf,unsealed.elf} (release-dev:
# sos-TAG-release-dev-INSECURE.*). The .unsealed.elf is the ELF as linked, before any seal: what
# tools/release/seal.sh seals with a board owner's key.
# Refuses, exit 1, when the build fails or warns, when the image's SOS-COMMIT isn't this
# checkout's HEAD or is -dirty, or with --describe, when its SOS-VERSION isn't WANT (the tag, for
# a real release: the image must say what it is).

set -euo pipefail
usage='tools/release/build.sh PRESET TAG OUTDIR [--describe WANT]'
cd "$(dirname "$0")/../.."
root=$PWD

if [[ $# -ne 3 && ! ($# -eq 5 && $4 == --describe) ]]; then
    echo "usage: $usage" >&2
    exit 2
fi
preset=$1 tag=$2 out=$3 want=${5:-}

# Every release image is optimised: Release (-O2, set in CMakeLists.txt), or MinSizeRel (-Os)
# for minsize. offline, pico2, headless and plus2w inherit the debug preset's build type (`just
# features` builds them so); the -D below, given with --preset, overrides it.
build_type=Release
case $preset in
    minsize)
        cmake_preset=$preset key=none name=$preset build_type=MinSizeRel ;;
    release|offline|pico2|headless|plus2w)
        cmake_preset=$preset key=none name=$preset ;;
    release-dev)
        cmake_preset=release key=$root/keys/dev-INSECURE-1.pem name=release-dev-INSECURE ;;
    *)
        echo "build: $preset is not a release preset (release, minsize, offline, pico2, headless, plus2w, release-dev)" >&2
        exit 2 ;;
esac

dir=build-rel-$preset
tools/build-dir.sh "$dir"
rm -rf "${dir:?}"/*
mkdir -p "$out"
log=$out/build-$preset.log
echo "build: $preset (cmake --preset $cmake_preset, $build_type, SOS_SIGN_KEY=$key) in $dir"
# With --describe, the image records exactly that tag (cmake/version.cmake), whatever other tag
# the commit carries.
if ! { cmake --preset "$cmake_preset" -B "$dir" -DCMAKE_BUILD_TYPE="$build_type" \
             -DSOS_SIGN_KEY="$key" -DSOS_DESCRIBE_TAG="$want" &&
       cmake --build "$dir"; } >"$log" 2>&1; then
    tail -40 "$log"
    echo "build: $preset FAILED (log: $log)" >&2
    exit 1
fi
# The build type the cache ended up with: a preset's own can't win over the -D.
if ! grep -qx "CMAKE_BUILD_TYPE:STRING=$build_type" "$dir/CMakeCache.txt"; then
    echo "build: $preset: not configured as $build_type ($(grep '^CMAKE_BUILD_TYPE:' "$dir/CMakeCache.txt"))" >&2
    exit 1
fi
# A release builds without a warning, as every `just features` combination must.
warnings=$(grep -c 'warning:' "$log" || true)
if ((warnings)); then
    grep -n 'warning:' "$log"
    echo "build: $preset: $warnings compiler warning(s)" >&2
    exit 1
fi

# The records (cmake/version.cmake): this commit, clean, and the tag when one is expected.
head=$(git rev-parse --short=12 HEAD)
commit=$(grep -aoE 'SOS-COMMIT=[0-9a-f]{12}(-dirty)?' "$dir/sos.bin" | sort -u || true)
describe=$(grep -aoE 'SOS-VERSION=[[:alnum:].+-]+' "$dir/sos.bin" | sort -u || true)
if [[ $commit != "SOS-COMMIT=$head" ]]; then
    echo "build: $preset: the image says ${commit:-no SOS-COMMIT}, not SOS-COMMIT=$head (clean)" >&2
    exit 1
fi
if [[ -n $want && $describe != "SOS-VERSION=$want" ]]; then
    echo "build: $preset: the image says ${describe:-no SOS-VERSION}, not SOS-VERSION=$want" >&2
    exit 1
fi
echo "build: $preset: $commit $describe"

for ext in uf2 bin elf unsealed.elf; do
    cp "$dir/sos.$ext" "$out/sos-$tag-$name.$ext"
done
ls -l "$out"/sos-"$tag"-"$name".*
