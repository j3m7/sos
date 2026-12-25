#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# A release's files (issue #658; docs/design/build-targets.md §7 phase 2): no firmware image, only
# what people build their own from, from the deps job of .github/workflows/release.yml and this
# checkout at the release commit. The workflow runs it; so can you, to see what a release would
# hold.
#
#   tools/release/package.sh TAG INPUTS OUT
#
# INPUTS: a directory holding, at any depth, what the deps job made: sos-TAG-source.tar.gz
# (tools/release/source.sh) and sos-TAG-licenses.tar.gz (tools/release/licenses.sh). OUT gets:
#   sos-TAG-source.tar.gz              this tree and its submodules (not the Pico SDK)
#   sos-TAG-licenses.tar.gz            the license texts of SOS and of what its images link;
#                                      refused without every one
#   sos-TAG-man.tar.gz                 man/pages.tar.gz (`man install --from`, #991)
#   sos-TAG-tz.bundle.gz               tz/zones.bundle.gz (`timectl zone install --from`, #994)
#   sos-TAG-provision.conf.example     provision.conf.example
#   SHA256SUMS                         every file above
# No image is published until the Pico SDK carries cyw43-driver v2.0.0 (THIRD_PARTY.md), and no
# tools tarball (the user, 2026-12-06): everyone builds from the tag, whose checkout has the
# tools. Last, tools/release/no-image-check.py --release checks every file in OUT: only these
# names, of one tag, and no image at any depth. Exits 1 when an input is missing or a step
# fails; OUT is then incomplete.

set -euo pipefail
usage='tools/release/package.sh TAG INPUTS OUT'
cd "$(dirname "$0")/../.."

if [[ $# -ne 3 ]]; then
    echo "usage: $usage" >&2
    exit 2
fi
tag=$1 inputs=$2 out=$3

if [[ -n $(git status --porcelain --untracked-files=no) ]]; then
    echo "package: the checkout has changes: a release is packaged from its commit as is" >&2
    exit 1
fi
mkdir -p "$out"

# take <name>: INPUTS' file of that name, into OUT.
take() {
    local src
    src=$(find "$inputs" -name "$1" -type f | head -1)
    [[ -n $src ]] || { echo "package: no $1 under $inputs" >&2; exit 1; }
    cp "$src" "$out/$1"
}

# The source: this commit's, as the deps job archived it.
src=sos-$tag-source.tar.gz
take "$src"
listing=$(tar -tzf "$out/$src")     # whole, then searched: grep -q on a pipe would cut tar off
for need in CMakeLists.txt LICENSE THIRD_PARTY.md lib/wolfssl/COPYING lib/wolfssh/LICENSING \
            lib/sdcard/LICENSE lib/lwext4/LICENSE lib/lua/lua.h \
            lib/zlib/zlib.h; do
    grep -qx "sos-$tag-source/$need" <<<"$listing" ||
        { echo "package: $src has no $need" >&2; exit 1; }
done
# git archive records the commit in the tarball's first header.
want=$(git rev-parse HEAD)
got=$(gzip -dc "$out/$src" | git get-tar-commit-id || true)
[[ $got == "$want" ]] ||
    { echo "package: $src isn't an archive of this commit (${want:0:12})" >&2; exit 1; }

# The license texts: required, and with every text.
lic=sos-$tag-licenses.tar.gz
take "$lic"
listing=$(tar -tzf "$out/$lic")
for want in LICENSE THIRD_PARTY.md licenses/pico-sdk.txt licenses/lwip.txt licenses/tinyusb.txt \
            licenses/cyw43-driver.txt licenses/cyw43-driver-raspberry-pi.txt \
            licenses/wolfssl-gpl-3.0.txt licenses/wolfssl.txt licenses/wolfssh.txt \
            licenses/sd-card-library.txt licenses/lwext4.txt \
            licenses/lwext4-gpl-2.0.txt licenses/micropython-mit.txt licenses/micropython-re1.5-bsd-3-clause.txt licenses/zlib.txt licenses/lua.txt \
            licenses/pico-sdk-printf-mit.txt licenses/pico-sdk-usb-descriptors-mit.txt \
            licenses/cmsis-apache-2.0.txt licenses/newlib.txt licenses/unicode.txt; do
    grep -qx "sos-$tag-licenses/$want" <<<"$listing" ||
        { echo "package: $lic has no $want" >&2; exit 1; }
done

# The bundles and the example configuration, as committed.
cp man/pages.tar.gz "$out/sos-$tag-man.tar.gz"
cp tz/zones.bundle.gz "$out/sos-$tag-tz.bundle.gz"
cp provision.conf.example "$out/sos-$tag-provision.conf.example"

(cd "$out" && rm -f SHA256SUMS && sha256sum -- sos-"$tag"-* > SHA256SUMS)
tools/release/no-image-check.py --release "$out" ||
    { echo "package: $out holds what a release never publishes" >&2; exit 1; }
echo "package: $out:"
(cd "$out" && ls -l)
