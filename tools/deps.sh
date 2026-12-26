#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Trees of the libraries SOS takes as submodules (lib/wolfssl, lib/wolfssh, lib/lua, lib/zlib),
# kept outside the checkout and named by commit, so that every checkout and worktree builds the
# version its own branch pins (cmake/deps.cmake, which calls this when SOS_DEPS_DIR is set;
# docs/development.md, "Dependencies outside the repository").
#
#   tools/deps.sh pins                         the commits this checkout pins: <name> <commit>
#                                              lines, from git's index
#   tools/deps.sh copy <dir> <name> <commit>   prints <dir>/<name>-<first 12 digits of commit>,
#                                              the tree of lib/<name> at <commit>, made first
#                                              when it isn't there
#   tools/deps.sh copies <dir>                 copy, for every library at this checkout's pin
#
# A copy is a shallow git checkout of that one commit. It is fetched from a checkout already on
# this machine when one is at the commit (this checkout's submodule, the main checkout's, an
# unversioned <dir>/<name> of before), else from the submodule's URL in .gitmodules. It is made
# beside its place and renamed into it, so two builds that want the same one don't collide.
# Nothing here changes or deletes a copy: a commit's tree stays what it was.

set -euo pipefail
cd "$(dirname "$0")/.."
top=$PWD
# Git gives a hook or a `git rebase -x` command its own repository in these, and they win over
# -C and the current directory: the git commands below would work on this checkout instead of
# the library's tree, and check the library's commit out here.
unset GIT_DIR GIT_WORK_TREE GIT_COMMON_DIR GIT_INDEX_FILE GIT_PREFIX \
    GIT_OBJECT_DIRECTORY GIT_ALTERNATE_OBJECT_DIRECTORIES

usage() { sed -n '10,15p' "$0" | sed 's/^# \{0,1\}//' >&2; exit 2; }

pins() {
    git ls-files --stage -- lib/wolfssl lib/wolfssh lib/lua lib/zlib |
        awk '$1 == "160000" && $3 == "0" { sub(/^lib\//, "", $4); print $4, $2 }'
}

# own_commit <dir>: the commit <dir> is checked out at, if it is a git checkout of its own
# (not a plain directory inside another one, as an empty submodule directory is).
own_commit() {
    local t
    [[ -d $1 ]] || return 1
    t=$(git -C "$1" rev-parse --show-toplevel 2>/dev/null) || return 1
    [[ $(cd "$1" && pwd -P) == "$(cd "$t" && pwd -P)" ]] || return 1
    git -C "$1" rev-parse HEAD 2>/dev/null
}

copy() {
    local dir=$1 name=$2 commit=$3 dst from ref tmp main src url
    if [[ ! $commit =~ ^[0-9a-f]{40,64}$ || ! $name =~ ^[a-z0-9]+$ ]]; then
        echo "deps: copy needs a library's name and a full commit, not '$name' '$commit'" >&2
        return 2
    fi
    [[ $dir == /* ]] || { echo "deps: '$dir' is not an absolute path" >&2; return 2; }
    dst=$dir/$name-${commit:0:12}
    if [[ -e $dst ]]; then
        if [[ $(own_commit "$dst" || true) != "$commit" ]]; then
            echo "deps: $dst is not a checkout of ${commit:0:12}: move it away, it is made again" >&2
            return 1
        fi
        echo "$dst"
        return 0
    fi

    # From a checkout here that is at the commit, else from upstream.
    main=$(dirname "$(git rev-parse --path-format=absolute --git-common-dir)")
    from='' ref=HEAD
    for src in "$top/lib/$name" "$main/lib/$name" "$dir/$name"; do
        if [[ $(own_commit "$src" || true) == "$commit" ]]; then
            from=file://$(cd "$src" && pwd -P)
            break
        fi
    done
    if [[ -z $from ]]; then
        url=$(git config -f .gitmodules "submodule.lib/$name.url" || true)
        [[ -n $url ]] || { echo "deps: .gitmodules has no URL for lib/$name" >&2; return 1; }
        from=$url ref=$commit
    fi

    mkdir -p "$dir"
    tmp=$(mktemp -d "$dir/.$name-${commit:0:12}.XXXXXX")
    chmod "$(printf '%o' $((0777 & ~$(umask))))" "$tmp"      # mktemp's is 700
    # shellcheck disable=SC2064     # $tmp as it is now
    trap "rm -rf '$tmp'" EXIT
    echo "deps: making $dst from $from" >&2
    if ! { git init -q "$tmp" &&
           git -C "$tmp" fetch -q --depth 1 "$from" "$ref" &&
           git -C "$tmp" -c advice.detachedHead=false checkout -q --detach FETCH_HEAD; } >&2; then
        echo "deps: can't fetch lib/$name at ${commit:0:12} from $from" >&2
        return 1
    fi
    if [[ $(git -C "$tmp" rev-parse HEAD) != "$commit" ]]; then
        echo "deps: $from gave another commit than ${commit:0:12} for lib/$name" >&2
        return 1
    fi
    # rename(2) refuses a directory that is there with files in it: another build made it first.
    if ! mv -T "$tmp" "$dst" 2>/dev/null; then
        [[ $(own_commit "$dst" || true) == "$commit" ]] ||
            { echo "deps: can't put the tree at $dst" >&2; return 1; }
        rm -rf "$tmp"           # here: `copies` sets the trap again for its next library
    fi
    echo "$dst"
}

case ${1:-} in
pins)
    [[ $# -eq 1 ]] || usage
    pins ;;
copy)
    [[ $# -eq 4 ]] || usage
    copy "$2" "$3" "$4" ;;
copies)
    [[ $# -eq 2 ]] || usage
    pins | while read -r name commit; do
        copy "$2" "$name" "$commit"
    done ;;
*) usage ;;
esac
