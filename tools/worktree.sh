#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Worktrees and dependencies on this machine's own disk, for checkouts that live on a shared
# folder (virtiofs and the like), where reading sources and headers is 3 to 4 times slower
# (docs/development.md, "Worktrees on the local disk").
#
#   tools/worktree.sh new <branch> [<base>]   a worktree for a new branch from <base>
#                                             (origin/main), ready to build
#   tools/worktree.sh drop <branch> [--force] after a merge: its builds, the worktree, the
#                                             local branch. Refused when the branch isn't
#                                             merged into origin/main, or when the worktree
#                                             has modified or untracked files (git status;
#                                             ignored files such as builds don't count);
#                                             --force drops it anyway, losing them
#   tools/worktree.sh deps-sync               copy the Pico SDK to the local disk again, and
#                                             make the libraries' trees for the pins of the
#                                             checkout this is run in
#   tools/worktree.sh where                   the settings in use
#
# The settings are the machine's, in ${XDG_CONFIG_HOME:-~/.config}/sos/worktrees.conf:
#   worktrees=<directory for new worktrees>
#   deps=<directory for the local copies of the dependencies>
#
# The libraries SOS takes as submodules (wolfSSL, wolfSSH, Lua, zlib) are not copied by hand:
# a worktree's local.cmake sets SOS_DEPS_DIR to <deps>, and its build takes each from
# <deps>/<name>-<commit>, the commit its own branch pins, made the first time a build asks for it
# (cmake/deps.cmake, tools/deps.sh). A branch from before a library's update and one from after
# build side by side. deps-sync makes this checkout's ahead of time, and copies the Pico SDK,
# which no commit of SOS pins: from PICO_SDK_PATH in the main checkout's local.cmake or the
# environment, with its git state, to <deps>/<its directory name>. The original stays as it is.
# new copies the main checkout's local.cmake into the worktree and adds, at its end,
# SOS_DEPS_DIR, the SDK's local copy and an unset() of each library tree the main checkout's
# names, so that the pin decides; the git metadata stays in the main checkout. For a branch from
# before cmake/deps.cmake, which doesn't read SOS_DEPS_DIR, it also names the trees of the
# branch's pins (those of now: not followed later) one by one, for as long as the branch lacks
# that file.

set -euo pipefail

usage() { sed -n '9,20p' "$0" | sed 's/^# \{0,1\}//' >&2; exit 2; }
[[ $# -ge 1 ]] || usage
cmd=$1
shift

here=$(cd "$(dirname "$0")" && pwd)
common=$(git -C "$here" rev-parse --path-format=absolute --git-common-dir)
main=$(dirname "$common")                       # the main checkout, whose .git is shared
conf=${SOS_WORKTREES_CONF:-${XDG_CONFIG_HOME:-$HOME/.config}/sos/worktrees.conf}

setting() { [[ -r $conf ]] && sed -n "s/^$1=//p" "$conf" | tail -1; }
wtdir=$(setting worktrees || true)
depsdir=$(setting deps || true)
need_conf() {
    if [[ -z $wtdir || -z $depsdir ]]; then
        echo "worktree: set worktrees= and deps= in $conf, e.g.:" >&2
        echo "  worktrees=$HOME/sos-wt" >&2
        echo "  deps=$HOME/sos-deps" >&2
        exit 2
    fi
}

# The dependency paths the main checkout's local.cmake gives, as NAME=path lines, read by CMake
# itself so that $ENV{HOME} and the like expand as in a build.
dep_paths() {
    local script
    script=$(mktemp --suffix=.cmake)
    cat >"$script" <<'EOF'
if (EXISTS "${F}")
    include("${F}")
endif()
if (NOT PICO_SDK_PATH AND DEFINED ENV{PICO_SDK_PATH})
    set(PICO_SDK_PATH "$ENV{PICO_SDK_PATH}")
endif()
foreach(v PICO_SDK_PATH WOLFSSL_ROOT WOLFSSH_ROOT LUA_ROOT ZLIB_ROOT)
    if (${v})
        message("${v}=${${v}}")
    endif()
endforeach()
EOF
    cmake -DF="$main/local.cmake" -P "$script" 2>&1
    rm -f "$script"
}

case $cmd in
where)
    echo "main checkout: $main"
    echo "settings:      $conf"
    echo "worktrees:     ${wtdir:-(not set)}"
    echo "deps:          ${depsdir:-(not set)}"
    dep_paths | sed 's/^/  from local.cmake: /'
    if [[ -n $depsdir ]]; then
        "$here/deps.sh" pins | while read -r name commit; do
            copy=$depsdir/$name-${commit:0:12}
            [[ -d $copy ]] || copy="$copy (not made yet)"
            echo "  lib/$name at this checkout's pin: $copy"
        done
    fi
    ;;

deps-sync)
    need_conf
    mkdir -p "$depsdir"
    dep_paths | while IFS='=' read -r var src; do
        [[ $var == PICO_SDK_PATH ]] || continue     # the libraries: by commit, below
        [[ -d $src ]] || { echo "  $var: $src isn't a directory; skipped" >&2; continue; }
        dst=$depsdir/$(basename "$src")
        if [[ $(realpath "$src") == "$(realpath -m "$dst")" ]]; then
            echo "  $var: already the local copy ($dst)"
            continue
        fi
        echo "  $var: $src -> $dst"
        rsync -a --delete "$src/" "$dst/"
    done
    "$here/deps.sh" copies "$depsdir" | sed 's/^/  lib: /'
    ;;

new)
    need_conf
    branch=${1:?usage: $0 new <branch> [<base>]}
    base=${2:-origin/main}
    dir=$wtdir/$branch
    [[ ! -e $dir ]] || { echo "worktree: $dir already exists" >&2; exit 1; }
    git -C "$main" fetch -q origin
    mkdir -p "$wtdir"
    git -C "$main" worktree add -q -b "$branch" "$dir" "$base"
    # local.cmake: the main checkout's, then the local disk's trees in place of what it names.
    if [[ -r $main/local.cmake ]]; then
        cp "$main/local.cmake" "$dir/local.cmake"
    else
        : >"$dir/local.cmake"
    fi
    {
        echo ""
        echo "# On the local disk (tools/worktree.sh, $conf): the Pico SDK's copy, and each"
        echo "# submodule library at the commit this branch pins (cmake/deps.cmake)."
        dep_paths | while IFS='=' read -r var src; do
            if [[ $var != PICO_SDK_PATH ]]; then
                echo "unset($var)"
                continue
            fi
            copy=$depsdir/$(basename "$src")
            if [[ -d $copy ]]; then
                echo "set($var \"$copy\")"
            else
                echo "# $var: no copy in $depsdir yet (tools/worktree.sh deps-sync); $src is used" >&2
            fi
        done
        echo "set(SOS_DEPS_DIR \"$depsdir\")"
        # A branch from before cmake/deps.cmake doesn't read SOS_DEPS_DIR: name its trees, until
        # a merge brings that file.
        if [[ ! -f $dir/cmake/deps.cmake ]]; then
            # shellcheck disable=SC2016     # CMake's variable, not the shell's
            echo 'if (NOT EXISTS "${CMAKE_CURRENT_LIST_DIR}/cmake/deps.cmake")'
            git -C "$dir" ls-files --stage -- lib/wolfssl lib/wolfssh lib/lua lib/zlib |
                while read -r mode commit _ path; do
                    [[ $mode == 160000 ]] || continue
                    name=${path#lib/}
                    if copy=$("$here/deps.sh" copy "$depsdir" "$name" "$commit"); then
                        echo "    set(${name^^}_ROOT \"$copy\")"
                    else
                        echo "# $name: no tree of ${commit:0:12}; run 'git submodule update --init lib/$name' in $dir" >&2
                    fi
                done
            echo "endif()"
        fi
    } >>"$dir/local.cmake"
    echo "worktree: $dir (branch $branch from $base)"
    echo "  cd $dir"
    ;;

drop)
    branch=${1:?usage: $0 drop <branch> [--force]}
    force=${2:-}
    git -C "$main" fetch -q origin || true
    if [[ $force != --force ]] && ! git -C "$main" merge-base --is-ancestor "$branch" origin/main; then
        echo "worktree: $branch isn't merged into origin/main; drop $branch --force to lose it" >&2
        exit 1
    fi
    dir=$(git -C "$main" worktree list --porcelain |
        awk -v b="refs/heads/$branch" '/^worktree /{w=substr($0,10)} $0=="branch " b {print w}')
    [[ -n $dir ]] || { echo "worktree: no worktree has branch $branch" >&2; exit 1; }
    [[ $dir != "$main" ]] || { echo "worktree: $branch is the main checkout's branch" >&2; exit 1; }
    # Work that was never committed (a follow-up started after the merge, notes, a board log):
    # the removal below is forced, for a submodule checked out in it, so git's own refusal
    # doesn't apply. Checked before clean-all, which deletes too.
    if [[ $force != --force && -d $dir ]]; then
        if ! dirty=$(git -C "$dir" status --porcelain --ignore-submodules=none); then
            echo "worktree: git status failed in $dir; drop $branch --force to remove it anyway" >&2
            exit 1
        fi
        if [[ -n $dirty ]]; then
            echo "worktree: $dir has modified or untracked files:" >&2
            head -20 <<<"$dirty" | sed 's/^/  /' >&2
            echo "  commit or move them, or drop $branch --force to lose them" >&2
            exit 1
        fi
    fi
    if [[ -d $dir ]]; then
        (cd "$dir" && just --yes clean-all >/dev/null 2>&1) || true
    fi
    git -C "$main" worktree remove --force "$dir"
    git -C "$main" branch -D "$branch"
    echo "worktree: dropped $dir and branch $branch"
    ;;

*) usage ;;
esac
