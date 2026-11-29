#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Keeps build directories off a shared folder (docs/building.md, "Build directories"):
#   tools/build-dir.sh build build-tests ...
# Run from the top of a checkout. For each plain name (no /) that doesn't exist yet, makes it a symlink to
# <root>/<checkout>/<name>, so build/sos.bin and every other path still work but the objects,
# the dependency files and Ninja's logs are written to the machine's own disk.
#
# <root> is $SOS_BUILD_ROOT when it's set (empty: build in the checkout). Unset, it is
# ${XDG_CACHE_HOME:-~/.cache}/sos-build when the checkout is on a shared folder (virtiofs, 9p,
# NFS, SMB, a FUSE mount), and nothing otherwise: a checkout on a local disk builds in place.
#
# A name that already exists, directory or symlink, is left alone: an existing in-tree build
# directory keeps working until it is deleted (`just clean-all`), then comes back off the share.
# <checkout> is the checkout's path with / turned into %, so every worktree gets its own set.

set -euo pipefail

top=$(pwd -P)

if [[ -n ${SOS_BUILD_ROOT+set} ]]; then
    root=$SOS_BUILD_ROOT
else
    root=
    fstype=$(findmnt -n -o FSTYPE -T "$top" 2>/dev/null || true)
    case $fstype in
        virtiofs | 9p | nfs* | cifs | smb* | vboxsf | prl_fs | fuse.*)
            root=${XDG_CACHE_HOME:-$HOME/.cache}/sos-build ;;
    esac
fi
[[ -n $root ]] || exit 0

key=${top#/}
dest=$root/${key//\//%}
mkdir -p "$dest"

# Beside the build directories, a symlink back to every other top-level entry of the checkout,
# so ../src seen from <dest>/build is the checkout's src/ either way the path is resolved. ccache
# hashes ../src/... (cmake/ccache.cmake) and only accepts it when it reaches the same file from
# the real directory; without these, each worktree hashes its own long path and shares nothing.
for entry in "$top"/* "$top"/.[!.]*; do
    base=${entry##*/}
    case $base in build | build-* | .git | '.[!.]*' | '*') continue ;; esac
    [[ -e $dest/$base || -L $dest/$base ]] || ln -s "$entry" "$dest/$base"
done

for name in "$@"; do
    # Only names at the top of the checkout; a path elsewhere is built where it says.
    [[ $name != */* && $name != . && $name != .. && $name != -* ]] || continue
    [[ -e $name || -L $name ]] && continue
    mkdir -p "$dest/$name"
    ln -s "$dest/$name" "$name"
done
