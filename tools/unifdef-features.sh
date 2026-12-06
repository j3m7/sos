#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Folds build features into the code for good (docs/design/build-targets.md §7, phases 3 and 4):
# every #if, #elif, #ifdef and #ifndef on SOS_HAVE_<NAME> for the names given is resolved with
# that feature on, by unifdef (Arch package `unifdef`), in every tracked C source and header
# under src, config and tests that names one. unifdef leaves alone a line that mixes in a name it
# doesn't know, so first, on #if and #elif lines without `||`, a term `SOS_HAVE_<NAME> &&` or
# `&& SOS_HAVE_<NAME>` (not negated) is dropped: `#if SOS_HAVE_HTTP && SOS_HAVE_ARCHIVE` becomes
# `#if SOS_HAVE_ARCHIVE`, the other term kept for its own phase.
#
#   tools/unifdef-features.sh NAME...      e.g. NET TLS HTTP NTS SSH
#
# Then a name left in a C expression (`[HEAP_ZLIB] = SOS_HAVE_ARCHIVE`, `if (SOS_HAVE_ARCHIVE)`)
# becomes `1`, its value in every build from now on; the simplification after it removes what
# that leaves (`if (1)`). Last, a gate: any SOS_HAVE_<NAME> still in a C source or header under
# src, config or tests is an error (exit 1). CMake and the docs aren't touched: the names left
# there are listed, for hand edits.
#
# Run from a clean tree, so the diff is the script's alone; again after a conflict, on the other
# side's version. Exit 1 when unifdef fails or the gate finds a name.

set -euo pipefail
cd "$(dirname "$0")/.."

if (($# == 0)); then
    echo "usage: $0 NAME..." >&2
    exit 2
fi
command -v unifdef >/dev/null || { echo "unifdef-features: no unifdef (pacman -S unifdef)" >&2; exit 1; }
defs=() names=()
for n in "$@"; do
    [[ $n =~ ^[A-Z0-9_]+$ ]] || { echo "unifdef-features: $n isn't a feature name" >&2; exit 2; }
    defs+=("-DSOS_HAVE_$n=1")
    names+=("$n")
done
rx="SOS_HAVE_($(IFS='|'; echo "${names[*]}"))\\b"
mapfile -t files < <(git grep -lE "$rx" -- 'src/*.[ch]' 'config/*.[ch]' 'tests/*.[ch]')
alt=$(IFS='|'; echo "${names[*]}")
if ((${#files[@]})); then
    sed -E -i "/^[[:space:]]*#[[:space:]]*(el)?if\\b/{/\\|\\|/b;s/(^|[^!_[:alnum:]])SOS_HAVE_($alt)[[:space:]]*&&[[:space:]]*/\\1/g;s/[[:space:]]*&&[[:space:]]*SOS_HAVE_($alt)\\b//g}" "${files[@]}"
    # -B: no run of blank lines left where a block went. -x 2: exit 0 whether or not it changed.
    unifdef -m -B -x 2 "${defs[@]}" "${files[@]}"
    sed -E -i "s/\\bSOS_HAVE_($alt)\\b/1/g" "${files[@]}"
fi
left=$(git grep -nE "$rx" -- 'src/*.[ch]' 'config/*.[ch]' 'tests/*.[ch]' || true)
if [[ -n $left ]]; then
    echo "unifdef-features: still named in C sources:" >&2
    echo "$left" >&2
    exit 1
fi
echo "unifdef-features: ${#files[@]} files processed; none left in C sources; left for hand edits:"
git grep -nE "$rx" -- . ':!docs' ':!*.md' || echo "  (none)"
