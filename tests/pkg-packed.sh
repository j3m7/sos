#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# pkg-packed.sh <test_pkg_cmd> [<app>...]: the apps' packages made by apps/pack.py, signed with a key made for this run, and
# given to the `pkg` command (tests/test_pkg_cmd.c, the_apps_as_packed). And what pack.py refuses.
set -euo pipefail
test=$1
shift
pack=$(dirname "${BASH_SOURCE[0]}")/../apps/pack.py
if ! command -v ssh-keygen > /dev/null; then
    echo "skipped: no ssh-keygen here"
    exit 77
fi
if ! git -C "$(dirname "$pack")" rev-parse 2> /dev/null; then
    echo "skipped: not a git checkout"
    exit 77
fi
d=$(mktemp -d)
trap 'rm -rf "$d"' EXIT
ssh-keygen -q -t ed25519 -N '' -C 'a test' -f "$d/key"
pack() { "$pack" --uncommitted --out "$d/repo" "$@"; }
pack --key "$d/key" files tui airfoils foil geom vlm mailfilter vpnconf web "$@" > /dev/null     # more: cc, tetris, if built
cp "$d/key.pub" "$d/repo/"
PKG_PACKED=$d/repo "$test" the_apps_as_packed

# `pkg pack` on the board makes the same PKG from the same files. (Their tests, which no package has, stay out.)
mkdir "$d/src"
for app in files tui airfoils foil geom vlm mailfilter vpnconf web; do
    echo "$app" >> "$d/src/apps"
    git -C "$(dirname "$pack")" ls-files -- "$app" | grep -v "^$app/tests/" > "$d/src/$app.files"
    tar cf - -C "$(dirname "$pack")" -T "$d/src/$app.files" | tar xf - -C "$d/src"
    tar xzOf "$d/repo/$app"-[0-9]*.tgz "apps/$app/PKG" > "$d/src/$app.PKG"
done
PKG_SOURCES=$d/src "$test" the_apps_packed_here

# A key and a signature of the board's are OpenSSH's own: ssh-keygen opens the one and holds the
# other to it. And one of its own signs on the board.
mkdir "$d/signed"
ssh-keygen -q -t ed25519 -N 'from a PC' -C "a PC's key" -f "$d/signed/pc"
PKG_SIGNED=$d/signed "$test" signed_for_a_pc
chmod 600 "$d/signed/k"
[[ $(ssh-keygen -y -P 'a passphrase' -f "$d/signed/k") == "$(cat "$d/signed/k.pub")" ]]
if ssh-keygen -y -P 'another one' -f "$d/signed/k" > /dev/null 2>&1; then
    echo "ssh-keygen opened the key with a wrong passphrase"
    exit 1
fi
tar xzf "$d/signed/foil-1.0.tgz" -C "$d/signed"
echo "board $(cat "$d/signed/k.pub")" > "$d/signers"
ssh-keygen -q -Y verify -f "$d/signers" -I board -n sos-package -s "$d/signed/apps/foil/PKG.sig" < "$d/signed/apps/foil/PKG"

# Another key's signature isn't taken for this one's.
ssh-keygen -q -t ed25519 -N '' -C 'another' -f "$d/key2"
if pack --key "$d/key2" tui > /dev/null 2> "$d/err"; then
    echo "a package signed with another key was kept"
    exit 1
fi
grep -q 'another key' "$d/err"

# Made again, nothing changes; the same version with other contents is refused.
before=$(cd "$d/repo" && sha256sum -- *)
pack --key "$d/key" files tui > /dev/null
[[ $before == "$(cd "$d/repo" && sha256sum -- *)" ]] || { echo "a second run changed the repository"; exit 1; }
cp "$d/repo"/tui-*.tgz "$d/other"
cp "$d/other" "$d/repo/files-$(sed -n 's/^version: //p' "$(dirname "$pack")/files/PKG.in").tgz"
if pack files > /dev/null 2> "$d/err"; then
    echo "a published version was replaced"
    exit 1
fi
grep -q 'raise the version' "$d/err"

# Source packages (source, source-with), with two small apps in a repository of their own: what is in them, and that the
# one that leans on the other's is refused without it, or with another one than it was built from.
top=$d/top
mkdir -p "$top"/apps/{lib,game} "$top/sdk" "$top/made"
cp "$pack" "$top/apps/pack.py"
echo 'int lib;' > "$top/sdk/lib.c"
echo 'int game;' > "$top/apps/game/game.c"
echo 'lib' > "$top/apps/lib/README.md"
echo 'game' > "$top/apps/game/README.md"
printf '%s\n' 'name: lib' 'version: 1.2.0' 'bin: lib made/lib' 'source: apps/lib/README.md=README.md sdk made/tree/=sdk/tree' > "$top/apps/lib/PKG.in"
printf '%s\n' 'name: game' 'version: 1.0.0' 'bin: game made/game' 'source: apps/game=.' 'source-with: lib' > "$top/apps/game/PKG.in"
git -C "$top" init -q
git -C "$top" add apps sdk
mkdir "$top/made/tree"
echo 'made' > "$top/made/tree/t.c"
echo 'a program' | tee "$top/made/lib" > "$top/made/game"
small() { "$top/apps/pack.py" --out "$d/small" "$@"; }
refused() {     # <what it says> <app>...
    local says=$1
    shift
    if small "$@" > /dev/null 2> "$d/err" || ! grep -q "$says" "$d/err"; then
        echo "pack.py $*: not refused with '$says'"
        cat "$d/err"
        exit 1
    fi
}
refused 'pack lib first' game
[[ ! -e $d/small/game-1.0.0.tgz ]] || { echo "packed without the rest of its source"; exit 1; }
small > /dev/null
[[ $(tar tzf "$d/small/game-1.0.0-source.tgz" | LC_ALL=C sort | xargs) == \
   'game-1.0.0-source/PKG.in game-1.0.0-source/README.md game-1.0.0-source/game.c' ]]
[[ $(tar tzf "$d/small/lib-1.2.0-source.tgz" | LC_ALL=C sort | xargs) == \
   'lib-1.2.0-source/README.md lib-1.2.0-source/sdk/lib.c lib-1.2.0-source/sdk/tree/t.c' ]]
[[ $(tar xzOf "$d/small/game-1.0.0-source.tgz" game-1.0.0-source/README.md) == \
   *'This is game-1.0.0-source.'*' in lib-1.2.0-source.tgz,'* ]]
echo 'int lib = 1;' > "$top/sdk/lib.c"
touch "$top/made/lib" "$top/made/game"
small game > /dev/null                          # there already: its source is what it was built from
rm "$d"/small/game-*
refused 'raise the version' game
