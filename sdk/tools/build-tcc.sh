#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# build-tcc.sh <new directory>: downloads the pinned TinyCC fork there and builds it for this PC, set up
# for the program format SOS loads, with the changes in patches/. It comes from our copy of
# https://github.com/matgla/tinycc, which has the same commits. Nothing is installed. About 75 MB. A directory
# with the compiler this script and these patches make is left as it is; any other is refused.
# In cc's source package (apps/cc/README.md) the compiler's sources are in tinycc/, patched: then nothing is downloaded.
set -euo pipefail
commit=c79fd485c2daab3c70707d5b20f49447d809d3e0
dir=${1:?usage: build-tcc.sh <new directory>}
sdk=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
patches=$sdk/patches
stamp=$(cat "${BASH_SOURCE[0]}" "$patches"/*.patch | sha256sum)
if [[ -e $dir ]]; then
    [[ ! -f $dir/sos-stamp || $(< "$dir/sos-stamp") != "$stamp" ]] || exit 0
    echo "build-tcc.sh: $dir is there already, half built or from another version of this script or the patches: delete it" >&2
    exit 1
fi
git init -q "$dir"
if [[ -d $sdk/tinycc ]]; then
    cp -R "$sdk/tinycc/." "$dir/"
    cd "$dir"
    git add -A -f                       # card.sh asks git for the sources, its Makefile for a commit
    git -c user.name=sos -c user.email=sos@localhost -c commit.gpgsign=false -c core.hooksPath=/dev/null commit -q -m "the sources"
else
    cd "$dir"
    git fetch -q --depth 1 https://github.com/j3m7/tinycc-matgla "$commit"
    git checkout -q --detach FETCH_HEAD
    [[ $(git rev-parse HEAD) == "$commit" ]]
    for p in "$patches"/*.patch; do
        git apply "$p"
    done
fi
# YasOS is the fork's own system: its defaults are the ones the format needs.
./configure --enable-cross --extra-cflags="-Wall -O2 -DTARGETOS_YasOS=1" > configure.log
make -j"$(nproc)" cross-armv8m > make.log 2>&1 || { tail -20 make.log >&2; exit 1; }
make -j"$(nproc)" fp-libs > fp-libs.log 2>&1 || { tail -20 fp-libs.log >&2; exit 1; }
./armv8m-tcc -v
echo "$stamp" > sos-stamp
