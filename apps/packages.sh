#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# packages.sh [<key> <directory>]: builds the programs in C (Tetris, mail, irc, cc, tar, gzip, http, lua, make, less, edit, man, watch, pkg) and the shared libraries and makes every app's package (pack.py), then
# says where the new ones are. `just packages`.
#   without arguments: not signed, in apps/out, in place of the ones there: to try on a board
#   <key> <directory>: signed, beside the ones there: to publish, a checkout of the branch `packages` (README.md)
# SOS_CC_DIR: the compiler's directory (build-cc at the repository's top), made if it isn't there.
set -euo pipefail
usage() { echo "usage: packages.sh [<key> <directory>]    (just packages)" >&2; exit 2; }
(($# == 0 || $# == 2)) || usage
top=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
key=${1-}
out=${2-$top/apps/out}
if (($#)); then                     # said now, not after the build
    [[ -n $key && -n $out ]] || usage
    [[ -f $key ]] || { echo "packages.sh: no key at $key" >&2; exit 1; }
    [[ -f ${key%.pub}.pub ]] || { echo "packages.sh: ${key%.pub}.pub has to be there too" >&2; exit 1; }
    [[ -d $out ]] || { echo "packages.sh: no directory $out (apps/README.md, \"Packages\")" >&2; exit 1; }
    key=$(realpath -s "$key")
fi
mkdir -p "$out"
out=$(cd "$out" && pwd)
if (($# == 2)) && [[ $out == "$top/apps/out" ]]; then
    echo "packages.sh: apps/out is for packages that aren't signed: they are thrown away there" >&2
    exit 1
fi
tcc=${SOS_CC_DIR-$top/build-cc}

cd "$top"
echo "building Tetris, mail, irc, cc, tar, gzip, http, lua, make, less, edit, man, watch and pkg"
sdk/tools/build-cc.sh "$tcc"
sdk/tools/libc.sh "$tcc"
sdk/tools/screen-so.sh "$tcc"
sdk/tools/cc.sh "$tcc" --libc -O2 -heap-size=16384 apps/tetris/rules.c apps/tetris/tetris.c -o sdk/out/tetris
python3 -I sdk/tools/apart.py sdk/out/tetris
apps/mail/build.sh "$tcc" -O2 sdk/out/mail
apps/irc/build.sh "$tcc" -O2 sdk/out/irc
sdk/tools/build-self.sh "$tcc"
mkdir -p sdk/out/base
apps/base/build.sh "$tcc" -O2 sdk/out/base       # pkg: with the library and the licences that build-self.sh makes
apps/tar/build.sh "$tcc" -O2 sdk/out       # with the library that build-self.sh makes
apps/gzip/build.sh "$tcc" -O2 sdk/out
apps/http/build.sh "$tcc" -O2 sdk/out
apps/lua/build.sh "$tcc" -O2 sdk/out
apps/make/build.sh "$tcc" -O2 sdk/out
# Code and data at a bad place in the cache: said, no reason to stop.
if "${PYTHON:-python3}" -c 'import unicorn' 2> /dev/null; then
    echo "where mail, irc and cc lie in the cache, one to two minutes:"
    places=0
    sdk/tools/places.py "$tcc" || places=$?
    case $places in
    0) ;;
    3) echo "packages.sh: a program is slow by its place in the cache: see above. The packages are made all the same" >&2 ;;
    *) echo "packages.sh: no answer about the cache; the packages don't need it" >&2 ;;
    esac
else
    echo "no look at the cache (sdk/tools/places.py): \$PYTHON has no package \`unicorn\`"
fi

if ((!$#)); then                    # an app that changed has the same version: pack.py would refuse it
    for recipe in apps/*/PKG.in; do
        app=$(basename "$(dirname "$recipe")")
        rm -f "$out/$app"-[0-9]*.tgz
    done
fi
start=$(mktemp)
trap 'rm -f "$start"' EXIT
status=0
apps/pack.py ${key:+--key "$key"} --out "$out" || status=$?
echo
fresh=$(find "$out" -maxdepth 1 -name '*.tgz' -newer "$start" | sort)
if [[ -n $fresh ]]; then
    echo "new packages, in $out:"
    sed 's|.*/|  |' <<< "$fresh"
else
    echo "no new packages; what there is, is in $out"
fi
((!status)) || echo "packages.sh: not all of them were made: see above" >&2
exit "$status"
