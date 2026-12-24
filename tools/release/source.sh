#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# A release's source archive (docs/design/build-targets.md §7 phase 2): this commit's tree and
# the four libraries SOS takes as submodules (lib/wolfssl, lib/wolfssh, lib/lua, lib/zlib), each
# at the commit this tree pins. The SD card library's driver, lwext4 and MicroPython are copies
# in this tree (lib/sdcard, lib/lwext4, lib/micropython), so they come with it. GitHub's own "Source code" archives leave the
# submodules out. The Pico SDK is not in it: it carries the Wi-Fi driver, whose licenses a
# release doesn't take on (THIRD_PARTY.md); the release notes give its commit and how to clone it.
#
#   tools/release/source.sh TAG OUTDIR
#
# Writes OUTDIR/sos-TAG-source.tar.gz, unpacking to sos-TAG-source/. Only committed files go in
# (git archive): nothing ignored, such as local.cmake with its Wi-Fi password, ever does. A
# library comes from lib/<name> unless WOLFSSL_ROOT, WOLFSSH_ROOT, LUA_ROOT or ZLIB_ROOT name
# another checkout (local.cmake's overrides, given in the environment), as for
# tools/release/deps.sh. Exits 1, writing nothing, when a library tree isn't a checkout of its
# own, isn't at the pinned commit or has changes. The archive is the same bytes for the same
# commit: git archive stamps the commit's time, and gzip -n leaves out its own.

set -euo pipefail
cd "$(dirname "$0")/../.."
root=$PWD

if [[ $# -ne 2 ]]; then
    echo "usage: tools/release/source.sh TAG OUTDIR" >&2
    exit 2
fi
tag=$1 out=$2
name=sos-$tag-source

# The submodules, each with the variable that may name another checkout of it.
declare -A override=([wolfssl]=WOLFSSL_ROOT [wolfssh]=WOLFSSH_ROOT [lua]=LUA_ROOT
                     [zlib]=ZLIB_ROOT)
subs=(wolfssl wolfssh lua zlib)
listed=$(git config -f .gitmodules --get-regexp '^submodule\..*\.path$' | awk '{print $2}' | sort)
want=$(printf 'lib/%s\n' "${subs[@]}" | sort)
if [[ $listed != "$want" ]]; then
    echo "source: .gitmodules lists ${listed//$'\n'/ }, not ${want//$'\n'/ }: update this script" >&2
    exit 1
fi

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
git -c tar.umask=0022 archive --format=tar --prefix="$name/" -o "$work/all.tar" HEAD

for s in "${subs[@]}"; do
    var=${override[$s]}
    dir=${!var:-$root/lib/$s}
    pin=$(git ls-tree HEAD "lib/$s" | awk '$2 == "commit" {print $3}')
    [[ -n $pin ]] || { echo "source: lib/$s is not a submodule at HEAD" >&2; exit 1; }
    top=$(git -C "$dir" rev-parse --show-toplevel 2>/dev/null) ||
        { echo "source: $dir is not a git checkout (git submodule update --init?)" >&2; exit 1; }
    if [[ $(cd "$dir" && pwd -P) != "$(cd "$top" && pwd -P)" ]]; then
        echo "source: $dir is not a checkout of its own (it is inside $top)" >&2
        exit 1
    fi
    have=$(git -C "$dir" rev-parse HEAD)
    if [[ $have != "$pin" ]]; then
        echo "source: $dir is at ${have:0:12}, but this tree pins lib/$s at ${pin:0:12}" >&2
        exit 1
    fi
    git -C "$dir" update-index -q --really-refresh >/dev/null 2>&1 || true
    if [[ -n $(git -C "$dir" status --porcelain --untracked-files=no) ]]; then
        echo "source: $dir has changes from ${pin:0:12}" >&2
        exit 1
    fi
    git -C "$dir" -c tar.umask=0022 archive --format=tar --prefix="$name/lib/$s/" -o "$work/$s.tar" "$pin"
    tar -Af "$work/all.tar" "$work/$s.tar"
done

mkdir -p "$out"
gzip -n -9 -c "$work/all.tar" > "$work/$name.tar.gz"
mv "$work/$name.tar.gz" "$out/$name.tar.gz"
n=$(tar -tzf "$out/$name.tar.gz" | grep -vc '/$')
echo "source: $out/$name.tar.gz: $n files, $(du -h "$out/$name.tar.gz" | cut -f1) (SOS at $(git rev-parse --short=12 HEAD), the submodules at their pins)"
