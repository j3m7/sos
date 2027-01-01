#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Keeps build directories off a shared folder (docs/building.md, "Build directories"):
#   tools/build-dir.sh build build-tests ...   make them (the just recipes do)
#   tools/build-dir.sh --owned <name>          prints the target if <name> is a symlink this
#                                              script made for this checkout (`just clean-all`)
#   tools/build-dir.sh --prune                 deletes the trees of checkouts that are gone
#                                              (`just prune-builds`)
# Run from the top of a checkout. For each plain name (no /) that doesn't exist yet, makes it a
# symlink to <root>/<checkout>/<name>, so build/sos.bin and every other path still work but the objects,
# the dependency files and Ninja's logs are written to the machine's own disk.
#
# <root> is $SOS_BUILD_ROOT when it's set (empty: build in the checkout). Unset, it is
# ${XDG_CACHE_HOME:-~/.cache}/sos-build when the checkout is on a shared folder (virtiofs, 9p,
# NFS, SMB, a FUSE mount), and nothing otherwise: a checkout on a local disk builds in place.
#
# A symlink whose target isn't there stops this, with what to do: a folder that two computers share has the
# links of the one that made them, and CMake's own error doesn't say so. It isn't replaced, as the other one may
# need it. Only if the target is where this checkout's belongs is it made again (the cache was deleted).
#
# A name that already exists, directory or symlink, is left alone: an existing in-tree build
# directory keeps working until it is deleted (`just clean-all`), then comes back off the share.
# <checkout> is the checkout's path with / turned into %, so every worktree gets its own set.
# Each <root>/<checkout> holds a .sos-build file naming the checkout; --owned and --prune
# delete nothing that lacks it, wherever SOS_BUILD_ROOT points.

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
key=${top#/}
dest=${root:+$root/${key//\//%}}

# Before the next line's exit: a checkout on a local disk can have such a link too.
if [[ ${1:-} != --* ]]; then
    for name in "$@"; do
        [[ $name != */* && -L $name && ! -e $name ]] || continue
        target=$(readlink "$name")
        [[ -z $dest || $target != "$dest/$name" ]] || continue
        echo "$name is a link to $target, which isn't on this computer." >&2
        echo "Another computer that shares this folder may have made it. Remove the link, then try again: rm $name" >&2
        exit 1
    done
fi
[[ -n $root ]] || exit 0

case ${1:-} in
--owned)
    name=${2:?--owned needs a name}
    [[ -L $name && -f $dest/.sos-build ]] || exit 1
    [[ $(readlink "$name") == "$dest/$name" ]] || exit 1
    echo "$dest/$name"
    exit 0 ;;
--prune)
    [[ -d $root ]] || exit 0
    for tree in "$root"/*/; do
        tree=${tree%/}
        [[ -f $tree/.sos-build ]] || continue
        checkout=$(<"$tree/.sos-build")
        [[ -d $checkout ]] && continue
        echo "removing $tree (checkout $checkout is gone)"
        rm -rf "$tree"
    done
    exit 0 ;;
esac

mkdir -p "$dest"
[[ -f $dest/.sos-build ]] || echo "$top" >"$dest/.sos-build"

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
    [[ -e $name ]] && continue
    mkdir -p "$dest/$name"
    [[ -L $name ]] || ln -s "$dest/$name" "$name"
done
