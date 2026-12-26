#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of cmake/deps.cmake, cmake/deps_pins.cmake and tools/deps.sh: where the build takes the
# submodule libraries from, and that each is at the commit the checkout pins. It runs in a
# scratch repository of its own (copies of the three files inside it, four small libraries as
# submodules, a project that only prints the trees it was given), never in this checkout or
# its dependencies. Exits with the number of failed checks.
#
# Usage: tools/test/deps-test.sh

set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
failed=0

# A git of its own: no global settings, an author, file:// submodules allowed.
export GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1
export GIT_AUTHOR_NAME=t GIT_AUTHOR_EMAIL=t@t GIT_COMMITTER_NAME=t GIT_COMMITTER_EMAIL=t@t
export GIT_CONFIG_COUNT=2 GIT_CONFIG_KEY_0=protocol.file.allow GIT_CONFIG_VALUE_0=always
export GIT_CONFIG_KEY_1=init.defaultBranch GIT_CONFIG_VALUE_1=main
q() { "$@" >/dev/null 2>&1; }
fail() { echo "FAIL: $*"; failed=$((failed + 1)); }

# The libraries' upstreams, two commits each (one, two); a fetch may ask for either by name,
# as GitHub allows. v1[name], v2[name]: the commits.
names=(wolfssl wolfssh lua zlib)
declare -A v1 v2
for n in "${names[@]}"; do
    q git init "$tmp/up/$n"
    q git -C "$tmp/up/$n" config uploadpack.allowAnySHA1InWant true
    echo "$n one" > "$tmp/up/$n/README"
    q git -C "$tmp/up/$n" add README
    q git -C "$tmp/up/$n" commit -m one
    v1[$n]=$(git -C "$tmp/up/$n" rev-parse HEAD)
    echo "$n two" > "$tmp/up/$n/README"
    q git -C "$tmp/up/$n" commit -am two
    v2[$n]=$(git -C "$tmp/up/$n" rev-parse HEAD)
done

# The checkout: the files under test, the submodules pinned at "one" and checked out, and a
# project that prints each tree.
repo=$tmp/repo
q git init "$repo"
mkdir -p "$repo/cmake" "$repo/tools"
cp "$root/cmake/deps.cmake" "$root/cmake/deps_pins.cmake" "$repo/cmake/"
cp "$root/tools/deps.sh" "$repo/tools/"
cat >"$repo/CMakeLists.txt" <<'EOF'
cmake_minimum_required(VERSION 3.13)
project(deps_test NONE)
include(${CMAKE_CURRENT_SOURCE_DIR}/local.cmake OPTIONAL)
include(cmake/deps.cmake)
foreach(v WOLFSSL_ROOT WOLFSSH_ROOT LUA_ROOT ZLIB_ROOT)
    message(STATUS "${v}=${${v}}")
endforeach()
add_custom_target(all_of_it ALL COMMAND ${CMAKE_COMMAND} -E echo built)
if (TARGET sos_deps_pins)
    add_dependencies(all_of_it sos_deps_pins)
endif()
EOF
printf 'local.cmake\nbuild*/\n' > "$repo/.gitignore"
q git -C "$repo" add -A
for n in "${names[@]}"; do
    q git -C "$repo" submodule add "$tmp/up/$n" "lib/$n"
    q git -C "$repo/lib/$n" checkout "${v1[$n]}"
    q git -C "$repo" add "lib/$n"
done
q git -C "$repo" commit -m base
deps=$tmp/deps
real_repo=$(cd "$repo" && pwd -P)

# pin <name> <commit>: stage another pin, as a pull or a checkout of another branch leaves it.
pin() { q git -C "$repo" update-index --cacheinfo "160000,$2,lib/$1"; }

# configure <build dir> [cmake arguments]: CMake's output in $out, its status in $status.
configure() {
    local dir=$1
    shift
    status=0
    out=$(cmake -G Ninja -S "$repo" -B "$tmp/$dir" "$@" 2>&1) || status=$?
}
# tree <variable>: the tree the last configure printed for it.
tree() { sed -n "s/^-- $1=//p" <<<"$out"; }
# expect <status> <text> <description>: the last configure's status and a text in its output
# (CMake breaks a message's lines where it likes: compared with the breaks taken out).
expect() {
    local flat
    flat=$(tr -s ' \n' ' ' <<<"$out")
    if [[ $status -ne $1 || $flat != *"$2"* ]]; then
        fail "$3: status $status (wanted $1), wanted \"$2\" in:"
        sed 's/^/    /' <<<"$out"
    fi
}

# --- tools/deps.sh ---
got=$("$repo/tools/deps.sh" pins | sort | tr '\n' ' ')
want=$(for n in lua wolfssh wolfssl zlib; do printf '%s %s ' "$n" "${v1[$n]}"; done)
[[ $got == "$want" ]] || fail "pins: got \"$got\", wanted \"$want\""

# A copy at the pin comes from the checkout's own submodule; at another commit, from the URL.
got=$("$repo/tools/deps.sh" copy "$deps" zlib "${v1[zlib]}" 2>"$tmp/err")
[[ $got == "$deps/zlib-${v1[zlib]:0:12}" && $(cat "$got/README") == "zlib one" ]] ||
    fail "copy at the pin: got \"$got\": $(cat "$tmp/err")"
grep -q "from file://$real_repo/lib/zlib" "$tmp/err" ||
    fail "copy at the pin wasn't taken from the submodule: $(cat "$tmp/err")"
got=$("$repo/tools/deps.sh" copy "$deps" zlib "${v2[zlib]}" 2>"$tmp/err")
[[ $got == "$deps/zlib-${v2[zlib]:0:12}" && $(cat "$got/README") == "zlib two" ]] ||
    fail "copy at another commit: got \"$got\": $(cat "$tmp/err")"
grep -q "from $tmp/up/zlib" "$tmp/err" ||
    fail "copy at another commit wasn't fetched from the URL: $(cat "$tmp/err")"
# Asked again: the same tree, nothing fetched.
got=$("$repo/tools/deps.sh" copy "$deps" zlib "${v2[zlib]}" 2>"$tmp/err")
[[ $got == "$deps/zlib-${v2[zlib]:0:12}" && ! -s $tmp/err ]] ||
    fail "a copy that is there was made again: \"$got\" $(cat "$tmp/err")"
# A commit upstream doesn't have, a directory in a copy's place that isn't one: refused, and
# nothing is left behind.
if "$repo/tools/deps.sh" copy "$deps" zlib 0000000000000000000000000000000000000000 >"$tmp/err" 2>&1; then
    fail "a commit upstream doesn't have was accepted"
fi
[[ -z $(find "$deps" -maxdepth 1 -name '.zlib-*') ]] || fail "a failed copy left its directory behind"
mkdir "$deps/lua-${v2[lua]:0:12}"
if "$repo/tools/deps.sh" copy "$deps" lua "${v2[lua]}" >"$tmp/err" 2>&1; then
    fail "a directory that is no checkout of the commit was accepted as its copy"
fi
rmdir "$deps/lua-${v2[lua]:0:12}"

# Another build makes each copy first (a stand-in mv that puts one there): nothing is left behind.
mkdir "$tmp/bin"
# shellcheck disable=SC2016     # the stand-in's arguments, not this script's
printf '#!/bin/sh\n[ -e "$3" ] || cp -a "$2" "$3"\nexec %s "$@"\n' "$(command -v mv)" > "$tmp/bin/mv"
chmod +x "$tmp/bin/mv"
q env PATH="$tmp/bin:$PATH" "$repo/tools/deps.sh" copies "$tmp/raced" || fail "copies failed when another build was first"
[[ $(find "$tmp/raced" -mindepth 1 -maxdepth 1 | wc -l) -eq 4 ]] ||
    fail "copies left directories behind: $(ls -A "$tmp/raced")"

# --- tools/worktree.sh new, on a branch without cmake/deps.cmake ---
cp "$root/tools/worktree.sh" "$repo/tools/"
printf 'worktrees=%s\ndeps=%s\n' "$tmp/wt" "$tmp/wtdeps" > "$tmp/wt.conf"
q git init --bare "$tmp/origin.git"
q git -C "$repo" remote add origin "$tmp/origin.git"
q git -C "$repo" checkout -b old
q git -C "$repo" rm -q --cached cmake/deps.cmake
q git -C "$repo" commit -m "before deps.cmake"
q git -C "$repo" checkout -f main
SOS_WORKTREES_CONF=$tmp/wt.conf "$repo/tools/worktree.sh" new w-old old >"$tmp/err" 2>&1 ||
    fail "worktree.sh new on an old branch: $(cat "$tmp/err")"
cat >"$tmp/show.cmake" <<'EOF'
include("${F}")
message("LUA_ROOT=${LUA_ROOT};")
EOF
got=$(cmake -DF="$tmp/wt/w-old/local.cmake" -P "$tmp/show.cmake" 2>&1)
[[ $got == "LUA_ROOT=$tmp/wtdeps/lua-${v1[lua]:0:12};" && -f ${got:9:-1}/README ]] ||
    fail "an old branch's worktree doesn't name its trees: $got"
cp "$root/cmake/deps.cmake" "$tmp/wt/w-old/cmake/"
got=$(cmake -DF="$tmp/wt/w-old/local.cmake" -P "$tmp/show.cmake" 2>&1)
[[ $got == "LUA_ROOT=;" ]] || fail "the trees are still named once deps.cmake is there: $got"

# --- cmake/deps.cmake ---
# Nothing set: the submodules.
configure b-sub
expect 0 "WOLFSSL_ROOT=$repo/lib/wolfssl" "the submodules by default"
[[ $(tree ZLIB_ROOT) == "$repo/lib/zlib" && $out != *Warning* ]] ||
    fail "the submodules by default: zlib at \"$(tree ZLIB_ROOT)\", or a warning"

# A submodule left at another commit than the pin: a warning that names both.
q git -C "$repo/lib/lua" checkout "${v2[lua]}"
configure b-sub
expect 0 "lib/lua is checked out at ${v2[lua]:0:12}, but this tree pins" "a submodule off its pin"
q git -C "$repo/lib/lua" checkout "${v1[lua]}"

# SOS_DEPS_DIR: each library's tree at its pin, made when missing.
echo "set(SOS_DEPS_DIR \"$deps\")" > "$repo/local.cmake"
configure b-deps
expect 0 "WOLFSSL_ROOT=$deps/wolfssl-${v1[wolfssl]:0:12}" "SOS_DEPS_DIR"
for n in "${names[@]}"; do
    [[ $(cat "$deps/$n-${v1[$n]:0:12}/README" 2>/dev/null) == "$n one" ]] ||
        fail "SOS_DEPS_DIR: no tree of $n at its pin"
done

# With GIT_DIR set, as in a command `git rebase -x` runs in a worktree: the trees are still found
# at their pins, a missing one is made, and the checkout itself stays where it was.
q cmake --build "$tmp/b-deps" || fail "the build after configuring failed"
q git -C "$repo" worktree add --detach "$tmp/linked"
gitdir=$(git -C "$tmp/linked" rev-parse --absolute-git-dir)
before=$(git -C "$tmp/linked" rev-parse HEAD)
got=$(GIT_DIR=$gitdir cmake --build "$tmp/b-deps" 2>&1) || fail "a build with GIT_DIR set: $got"
GIT_DIR=$gitdir q "$tmp/linked/tools/deps.sh" copies "$tmp/gdeps" || fail "copies with GIT_DIR set failed"
[[ $(git -C "$tmp/gdeps/lua-${v1[lua]:0:12}" rev-parse HEAD) == "${v1[lua]}" ]] ||
    fail "copies with GIT_DIR set made no checkout of lua"
[[ $(git -C "$tmp/linked" rev-parse HEAD) == "$before" && -z $(git -C "$tmp/linked" status --porcelain) ]] ||
    fail "copies with GIT_DIR set changed the checkout"

# The pin moves and no CMake file changes: the build stops once, the next one runs CMake and
# takes the tree of the new pin.
q cmake --build "$tmp/b-deps" || fail "the build after configuring failed"
pin wolfssl "${v2[wolfssl]}"
if got=$(cmake --build "$tmp/b-deps" 2>&1); then
    fail "a build after the pin moved went on with the tree of the pin before"
elif [[ $(tr -s ' \n' ' ' <<<"$got") != *"changed since CMake last ran"* ]]; then
    fail "the build after the pin moved failed otherwise: $got"
fi
got=$(cmake --build "$tmp/b-deps" 2>&1) || fail "the second build after the pin moved failed: $got"
[[ $got == *"WOLFSSL_ROOT=$deps/wolfssl-${v2[wolfssl]:0:12}"* ]] ||
    fail "the second build after the pin moved didn't take the new pin's tree: $got"
[[ $(cat "$deps/wolfssl-${v1[wolfssl]:0:12}/README") == "wolfssl one" ]] ||
    fail "the tree of the pin before was changed"
# -DUPDATE=ON (`just build`): the record is brought up to date, and the one build runs CMake.
pin wolfssl "${v1[wolfssl]}"
q cmake -DTOP="$repo" -DRECORD="$tmp/b-deps/sos-deps.pins" -DUPDATE=ON -P "$repo/cmake/deps_pins.cmake" ||
    fail "deps_pins.cmake -DUPDATE=ON failed"
got=$(cmake --build "$tmp/b-deps" 2>&1) || fail "the build after -DUPDATE=ON failed: $got"
[[ $got == *"WOLFSSL_ROOT=$deps/wolfssl-${v1[wolfssl]:0:12}"* ]] ||
    fail "the build after -DUPDATE=ON didn't run CMake: $got"

# A tree named in local.cmake: taken at the pin, refused at another commit unless
# SOS_DEPS_UNPINNED, and SOS_DEPS_DIR still gives the others.
q git clone "$tmp/up/wolfssh" "$tmp/own"
q git -C "$tmp/own" checkout "${v1[wolfssh]}"
echo "set(WOLFSSH_ROOT \"$tmp/own\")" >> "$repo/local.cmake"
configure b-own
expect 0 "WOLFSSH_ROOT=$tmp/own" "a named tree at the pin"
[[ $(tree LUA_ROOT) == "$deps/lua-${v1[lua]:0:12}" ]] || fail "a named tree: lua at \"$(tree LUA_ROOT)\""
q git -C "$tmp/own" checkout "${v2[wolfssh]}"
configure b-own
expect 1 "is at ${v2[wolfssh]:0:12}, but this tree pins lib/wolfssh at ${v1[wolfssh]:0:12}" \
    "a named tree at another commit"
configure b-own -DSOS_DEPS_UNPINNED=ON
expect 0 "WOLFSSH_ROOT=$tmp/own" "a named tree at another commit, SOS_DEPS_UNPINNED"
# The named tree moves after CMake ran and the pin doesn't: the build stops, and goes on refusing
# until the tree is back at the pin.
q git -C "$tmp/own" checkout "${v1[wolfssh]}"
configure b-moved
q cmake --build "$tmp/b-moved" || fail "the build with a named tree at the pin failed"
q git -C "$tmp/own" checkout "${v2[wolfssh]}"
if got=$(cmake --build "$tmp/b-moved" 2>&1); then
    fail "a build after the named tree moved went on"
elif [[ $(tr -s ' \n' ' ' <<<"$got") != *"changed since CMake last ran"* ]]; then
    fail "the build after the named tree moved failed otherwise: $got"
fi
for i in 2 3; do
    got=$(cmake --build "$tmp/b-moved" 2>&1) && fail "build $i after the named tree moved went on"
    [[ $(tr -s ' \n' ' ' <<<"$got") == *"but this tree pins"* ]] || fail "build $i after the named tree moved: $got"
done
q git -C "$tmp/own" checkout "${v1[wolfssh]}"
q cmake --build "$tmp/b-moved" || q cmake --build "$tmp/b-moved" ||
    fail "the build with the named tree back at the pin failed"
q cmake --build "$tmp/b-moved" || fail "the pin check didn't settle"
# A named tree that is no git checkout can't be checked: a warning.
mkdir "$tmp/plain"
echo "set(WOLFSSH_ROOT \"$tmp/plain\")" >> "$repo/local.cmake"
configure b-plain
expect 0 "is not a git checkout of its own" "a named tree that is no checkout"

# No git checkout (a release's source archive): the submodule directories as they are, even
# with a tree named and SOS_DEPS_DIR set.
mkdir -p "$tmp/archive"
cp -R "$repo/cmake" "$repo/tools" "$repo/CMakeLists.txt" "$repo/local.cmake" "$tmp/archive/"
status=0
out=$(GIT_CEILING_DIRECTORIES=$tmp cmake -G Ninja -S "$tmp/archive" -B "$tmp/b-archive" 2>&1) || status=$?
expect 0 "LUA_ROOT=$tmp/archive/lib/lua" "a tree that is no git checkout"
[[ $(tree WOLFSSH_ROOT) == "$tmp/plain" ]] || fail "no git checkout: the named tree wasn't kept"

[[ $failed -eq 0 ]] && echo "deps-test: all passed"
exit "$failed"
