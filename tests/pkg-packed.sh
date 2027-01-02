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
# Every app's PKG.in is one that pack.py takes, built or not: only `just packages` reads those of the programs in C.
python3 - "$(dirname "$pack")" << 'EOF'
import os, sys
sys.path.insert(0, sys.argv[1])
sys.dont_write_bytecode = True
import pack
for app in sorted(os.listdir(sys.argv[1])):
    if os.path.exists(os.path.join(sys.argv[1], app, "PKG.in")):
        pack.recipe(app)
EOF
d=$(mktemp -d)
trap 'rm -rf "$d"' EXIT
ssh-keygen -q -t ed25519 -N '' -C 'a test' -f "$d/key"
pack() { "$pack" --uncommitted --out "$d/repo" "$@"; }
pack --key "$d/key" files tui airfoils foil geom vlm vpnconf web man-pages "$@" > /dev/null     # more: cc, tetris, if built
cp "$d/key.pub" "$d/repo/"
PKG_PACKED=$d/repo "$test" the_apps_as_packed

# The package man-pages has the pages of man/, every one and as they are, and nothing else.
root=$(cd "$(dirname "$pack")/.." && pwd)
mkdir "$d/manual"
tar xzf "$d/repo"/man-pages-[0-9]*.tgz -C "$d/manual"
git -C "$root" ls-files -- 'man/*.txt' | sed -n 's,^man/,,p' | grep -vx index.txt | LC_ALL=C sort > "$d/pages"
(cd "$d/manual" && find . -type f ! -path ./apps/man-pages/PKG ! -path ./apps/man-pages/PKG.sig) | sed 's,^\./sys/man/,,' | LC_ALL=C sort | diff "$d/pages" -
while read -r page; do cmp "$root/man/$page" "$d/manual/sys/man/$page"; done < "$d/pages"
[[ $(wc -l < "$d/pages") -gt 100 ]]

# `pkg pack` on the board makes the same PKG from the same files. (Their tests, which no package has, stay out.)
mkdir "$d/src"
for app in files tui airfoils foil geom vlm vpnconf web; do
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
mkdir -p "$top"/apps/{base,game} "$top/sdk" "$top/made"
cp "$pack" "$top/apps/pack.py"
echo 'int base;' > "$top/sdk/base.c"
echo 'int game;' > "$top/apps/game/game.c"
echo 'base' > "$top/apps/base/README.md"
echo 'game' > "$top/apps/game/README.md"
printf '%s\n' 'name: base' 'version: 1.2.0' 'bin: base made/base' 'source: apps/base/README.md=README.md sdk made/tree/=sdk/tree' > "$top/apps/base/PKG.in"
printf '%s\n' 'name: game' 'version: 1.0.0' 'bin: game made/game' 'source: apps/game=.' 'source-with: base' > "$top/apps/game/PKG.in"
git -C "$top" init -q
git -C "$top" add apps sdk
mkdir "$top/made/tree"
echo 'made' > "$top/made/tree/t.c"
echo 'a program' | tee "$top/made/base" > "$top/made/game"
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
refused 'pack base first' game
[[ ! -e $d/small/game-1.0.0.tgz ]] || { echo "packed without the rest of its source"; exit 1; }
small > /dev/null
[[ $(tar tzf "$d/small/game-1.0.0-source.tgz" | LC_ALL=C sort | xargs) == \
   'game-1.0.0-source/PKG.in game-1.0.0-source/README.md game-1.0.0-source/game.c' ]]
[[ $(tar tzf "$d/small/base-1.2.0-source.tgz" | LC_ALL=C sort | xargs) == \
   'base-1.2.0-source/README.md base-1.2.0-source/sdk/base.c base-1.2.0-source/sdk/tree/t.c' ]]
[[ $(tar xzOf "$d/small/game-1.0.0-source.tgz" game-1.0.0-source/README.md) == \
   *'This is game-1.0.0-source.'*' in base-1.2.0-source.tgz,'* ]]
echo 'int base = 1;' > "$top/sdk/base.c"
touch "$top/made/base" "$top/made/game"
small game > /dev/null                          # there already: its source is what it was built from
rm "$d"/small/game-*
refused 'raise the version' game

# A shared library: in lib/, in a package whose name begins with "lib", and in no other.
# two programs, each with its file
cp "$top/apps/base/PKG.in" "$d/base.in"
echo 'another' > "$top/made/base.static"
rm -rf "$d/small"
sed -i 's,^bin: .*,bin: base made/base base.static made/base.static,' "$top/apps/base/PKG.in"
small base > /dev/null
[[ $(tar tzf "$d/small/base-1.2.0.tgz" | xargs) == 'apps/base/PKG bin/base bin/base.static' && \
   $(tar xzOf "$d/small/base-1.2.0.tgz" bin/base.static) == another ]]
for bad in 'base made/base base.static' 'base made/base base made/base' 'a made/base b made/base a made/base' 'a made/base b made/base c made/base d made/base e made/base f made/base'; do
    sed -i "s,^bin: .*,bin: $bad," "$top/apps/base/PKG.in"
    refused 'bad bin' base
done
cp "$d/base.in" "$top/apps/base/PKG.in"

# What Tab offers after a program's name, for a program that the package has.
mkdir "$top/apps/base/tab"
echo ': get' > "$top/apps/base/tab/base"
sed -i 's/^version: .*/version: 1.2.1/' "$top/apps/base/PKG.in"
git -C "$top" add apps
small base > /dev/null
[[ $(tar tzf "$d/small/base-1.2.1.tgz" | xargs) == 'apps/base/PKG bin/base tab/base' ]]
mv "$top/apps/base/tab/base" "$top/apps/base/tab/bass"
git -C "$top" add apps
refused 'no program of that name' base
rm -r "$top/apps/base/tab"
git -C "$top" add apps
cp "$d/base.in" "$top/apps/base/PKG.in"

# The system's manual: what git has in the directory, without the list for docs/commands.md.
mkdir "$top/man" "$top/apps/pages"
echo 'NAME' | tee "$top/man/ls.txt" "$top/man/index.txt" "$top/man/README.md" > "$top/man/notes.txt"
printf '%s\n' 'name: pages' 'version: 1.0.0' 'sys-man: man' > "$top/apps/pages/PKG.in"
git -C "$top" add apps man/ls.txt man/index.txt man/README.md
small pages > /dev/null
[[ $(tar tzf "$d/small/pages-1.0.0.tgz" | xargs) == 'apps/pages/PKG sys/man/ls.txt' ]]
mv "$top/man/ls.txt" "$top/man/Ls.txt"
git -C "$top" add man/Ls.txt
refused "not a manual page's name" pages
rm -r "$top/man" "$top/apps/pages"
git -C "$top" add -A apps man

mkdir "$top"/apps/{libbase,libnone}
echo 'code' > "$top/made/libbase.so.1"
printf '%s\n' 'name: libbase' 'version: 1.0.0' 'lib: libbase.so.1 made/libbase.so.1' > "$top/apps/libbase/PKG.in"
printf '%s\n' 'name: libnone' 'version: 1.0.0' 'bin: none made/base' > "$top/apps/libnone/PKG.in"
git -C "$top" add apps
small libbase > /dev/null
[[ $(tar tzf "$d/small/libbase-1.0.0.tgz" | xargs) == 'apps/libbase/PKG lib/libbase.so.1' ]]
refused "begins with 'lib' exactly when" libnone
# What -lbase reads, beside it, and its headers: a directory that a build made, and the app's own include/, which git has.
mkdir -p "$top/made/headers/base" "$top/apps/libbase/include"
echo 'GROUP ( /var/lib/libbase.so.1 )' > "$top/made/libbase.so"
echo 'int base;' | tee "$top/made/headers/base/more.h" "$top/apps/libbase/include/own.h" > "$top/made/headers/base.h"
printf '%s\n' 'name: libbase' 'version: 1.1.0' 'lib: libbase.so.1 made/libbase.so.1 libbase.so made/libbase.so' 'include: made/headers' \
    'build-needs: cc >= 1.4' > "$top/apps/libbase/PKG.in"
git -C "$top" add apps
small libbase > /dev/null
[[ $(tar tzf "$d/small/libbase-1.1.0.tgz" | xargs) == \
   'apps/libbase/PKG include/base.h include/base/more.h include/own.h lib/libbase.so lib/libbase.so.1' ]]
if grep -q build-needs < <(tar xzOf "$d/small/libbase-1.1.0.tgz" apps/libbase/PKG); then echo "PKG says what only a build needs"; exit 1; fi
echo x > "$top/made/headers/a b.h"
refused "not a header's name" libbase
rm "$top/made/headers/a b.h"
sed -i 's/^build-needs: .*/build-needs: libbase/' "$top/apps/libbase/PKG.in"
refused 'bad build-needs' libbase
sed -i 's/^build-needs: .*/build-needs: cc/; s/^lib: libbase.so.1/lib: Libbase.so/' "$top/apps/libbase/PKG.in"
refused "not a shared library's name" libbase

# A program that uses libscreen: its package needs that, as new as the newest name in it, and the program shares the C library too.
mkdir -p "$top"/sdk/{libc,view} "$top/apps/lister"
echo 'malloc 1.0' > "$top/sdk/libc/offers.txt"
printf '%s\n' 'ui_open 1.0' 'ui_later 1.2' > "$top/sdk/view/offers.txt"
lister() {      # <needs> <words in the program>...
    printf '%s\n' 'name: lister' 'version: 1.0.0' "needs: $1" 'bin: lister made/lister' > "$top/apps/lister/PKG.in"
    shift
    printf '\0%s' "$@" '' > "$top/made/lister"
    git -C "$top" add apps sdk
}
lister 'libc >= 1.0' libc.so.1 libscreen.so.1 ui_open
refused 'the package needs libscreen' lister
lister 'libc >= 1.0, libscreen >= 1.0' libc.so.1 libscreen.so.1 ui_open ui_later
refused 'the package needs libscreen >= that' lister
lister 'libc >= 1.0, libscreen >= 1.2' libscreen.so.1 ui_open
refused 'two heaps' lister
lister 'libc >= 1.0, libscreen >= 1.2' libc.so.1 libscreen.so.1 ui_open ui_later
small lister > /dev/null
