#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# pkg-packed.sh <test_pkg_cmd>: the apps' packages made by apps/pack.py, signed with a key made for this run, and
# given to the `pkg` command (tests/test_pkg_cmd.c, the_apps_as_packed). And what pack.py refuses.
set -euo pipefail
test=$1
pack=$(dirname "${BASH_SOURCE[0]}")/../apps/pack.py
if ! command -v ssh-keygen > /dev/null; then
    echo "skipped: no ssh-keygen here"
    exit 77
fi
d=$(mktemp -d)
trap 'rm -rf "$d"' EXIT
ssh-keygen -q -t ed25519 -N '' -C 'a test' -f "$d/key"
"$pack" --key "$d/key" --out "$d/repo" files tui airfoils foil geom vlm mailfilter web > /dev/null
cp "$d/key.pub" "$d/repo/"
PKG_PACKED=$d/repo "$test" the_apps_as_packed

# Made again, nothing changes; the same version with other contents is refused.
before=$(cd "$d/repo" && sha256sum -- *)
"$pack" --key "$d/key" --out "$d/repo" files tui > /dev/null
[[ $before == "$(cd "$d/repo" && sha256sum -- *)" ]] || { echo "a second run changed the repository"; exit 1; }
cp "$d/repo"/tui-*.tgz "$d/other"
cp "$d/other" "$d/repo/files-$(sed -n 's/^version: //p' "$(dirname "$pack")/files/PKG.in").tgz"
if "$pack" --out "$d/repo" files > /dev/null 2> "$d/err"; then
    echo "a published version was replaced"
    exit 1
fi
grep -q 'raise the version' "$d/err"
