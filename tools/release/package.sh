#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# A release's files (issue #658), from the images tools/release/build.sh made and this checkout
# at the release commit. .github/workflows/release.yml runs it; so can you, to see what a release
# would hold.
#
#   tools/release/package.sh TAG IMAGES OUT
#
# IMAGES: a directory holding the build jobs' sos-TAG-*.{uf2,bin,elf}, at any depth. OUT gets:
#   sos-TAG-<preset>.uf2/.bin/.elf     the published presets, offline and pico2, unsigned: no
#                                      image with the Wi-Fi driver is published (THIRD_PARTY.md)
#   sos-TAG-<preset>.unsealed.elf      the same ELF before any seal, for tools/release/seal.sh
#   sos-TAG-man.tar.gz                 man/pages.tar.gz (`man install --from`, #991)
#   sos-TAG-tz.bundle.gz               tz/zones.bundle.gz (`timectl zone install --from`, #994)
#   sos-TAG-provision.conf.example     provision.conf.example
#   sos-TAG-licenses.tar.gz            the license texts the images ship with (from the build job:
#                                      tools/release/licenses.sh); refused without every one
#   sos-TAG-tools.tar.gz               flash.sh, provision.sh, tools/board/, tools/host/,
#                                      tools/release/seal.sh with tools/seal-check.sh, and the
#                                      SOS sources those compile on the host, from git
#   SHA256SUMS                         every file above
# The tools tarball is unpacked and its two host programs compiled before it is kept, so it
# can't miss a source. Last, tools/release/no-wifi-check.py checks every file in OUT: no Wi-Fi
# driver, no image of another preset. Exits 1 when an image is missing or a step fails; OUT is
# then incomplete.

set -euo pipefail
usage='tools/release/package.sh TAG IMAGES OUT'
cd "$(dirname "$0")/../.."

if [[ $# -ne 3 ]]; then
    echo "usage: $usage" >&2
    exit 2
fi
tag=$1 images=$2 out=$3
PRESETS=(offline pico2)      # without the Wi-Fi driver: the only images a release publishes

if [[ -n $(git status --porcelain --untracked-files=no) ]]; then
    echo "package: the checkout has changes: a release is packaged from its commit as is" >&2
    exit 1
fi
mkdir -p "$out"

# The images.
for p in "${PRESETS[@]}"; do
    for ext in uf2 bin elf unsealed.elf; do
        f=sos-$tag-$p.$ext
        src=$(find "$images" -name "$f" -type f | head -1)
        [[ -n $src ]] || { echo "package: no $f under $images" >&2; exit 1; }
        cp "$src" "$out/$f"
    done
done

# The license texts (tools/release/licenses.sh, run where the images were built): required,
# and with every text the images need, or the images can't be published.
lic=sos-$tag-licenses.tar.gz
src=$(find "$images" -name "$lic" -type f | head -1)
[[ -n $src ]] || { echo "package: no $lic under $images" >&2; exit 1; }
cp "$src" "$out/$lic"
listing=$(tar -tzf "$out/$lic")     # whole, then searched: grep -q on a pipe would cut tar off
for want in LICENSE THIRD_PARTY.md licenses/pico-sdk.txt licenses/lwip.txt licenses/tinyusb.txt \
            licenses/wolfssl-gpl-3.0.txt licenses/wolfssl.txt licenses/wolfssh.txt \
            licenses/sd-card-library.txt licenses/fatfs.txt licenses/zlib.txt licenses/lua.txt \
            licenses/pico-sdk-printf-mit.txt licenses/pico-sdk-usb-descriptors-mit.txt \
            licenses/cmsis-apache-2.0.txt licenses/newlib.txt licenses/unicode.txt; do
    grep -qx "sos-$tag-licenses/$want" <<<"$listing" ||
        { echo "package: $lic has no $want" >&2; exit 1; }
done

# The bundles and the example configuration, as committed.
cp man/pages.tar.gz "$out/sos-$tag-man.tar.gz"
cp tz/zones.bundle.gz "$out/sos-$tag-tz.bundle.gz"
cp provision.conf.example "$out/sos-$tag-provision.conf.example"

# The tools: the scripts, and every SOS source the host programs they build include (the
# compiler's own list, -MM), so the tarball needs no checkout. The same sources and flags as
# tools/flash.sh (imgkey) and tools/provision.sh (mkconfig).
imgkey_src=(tools/host/imgkey.c src/core/bootkey.c)
mkconfig_src=(tools/host/mkconfig.c src/core/config.c src/core/config_tlv.c src/core/pins.c
              src/time/timeconv.c src/core/sensors.c src/time/tzbundle.c src/time/tzrule.c)
cc=${HOSTCC:-cc}
deps=$({ "$cc" -std=c11 -Isrc -MM "${imgkey_src[@]}"
         "$cc" -std=c11 -D_POSIX_C_SOURCE=200809L -DSOS_BOARD_PLUS2=0 -Isrc -Itools/host -MM "${mkconfig_src[@]}"; } |
       sed 's/^[^:]*://; s/\\$//' | tr ' ' '\n' | grep -v '^$' | grep -v '^/' | sort -u)
mapfile -t files < <( { printf '%s\n' tools/flash.sh tools/provision.sh provision.conf.example \
                          tools/release/seal.sh tools/seal-check.sh \
                          tz/zones.bundle README.md LICENSE
                        git ls-files tools/board tools/host
                        printf '%s\n' "$deps"; } | sort -u)
for f in "${files[@]}"; do
    git ls-files --error-unmatch -- "$f" >/dev/null 2>&1 ||
        { echo "package: $f is not tracked: the tools tarball holds committed files only" >&2; exit 1; }
done
prefix=sos-$tag-tools
git archive --format=tar.gz --prefix="$prefix/" -o "$out/$prefix.tar.gz" HEAD -- "${files[@]}"

# Unpacked on its own, the tarball builds both host programs.
check=$(mktemp -d)
trap 'rm -rf "$check"' EXIT
tar -xzf "$out/$prefix.tar.gz" -C "$check"
(cd "$check/$prefix" &&
 "$cc" -std=c11 -O1 -Isrc -o "$check/imgkey" "${imgkey_src[@]}" &&
 "$cc" -std=c11 -D_POSIX_C_SOURCE=200809L -DSOS_BOARD_PLUS2=0 -O1 -Isrc -Itools/host -o "$check/mkconfig" \
     "${mkconfig_src[@]}") ||
    { echo "package: the tools tarball doesn't build its host programs on its own" >&2; exit 1; }
echo "package: $prefix.tar.gz: ${#files[@]} files, builds imgkey and mkconfig on its own"

(cd "$out" && rm -f SHA256SUMS && sha256sum -- sos-"$tag"-* > SHA256SUMS)
tools/release/no-wifi-check.py "$out" || { echo "package: $out holds what a release never publishes" >&2; exit 1; }
echo "package: $out:"
(cd "$out" && ls -l)
