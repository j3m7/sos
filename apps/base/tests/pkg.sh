#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# pkg.sh <compiler's directory>: `pkg` as our compiler makes it, in the emulator ($PYTHON has the `unicorn` package), on a card with no library:
# one copied file has to do. What it says of every kind of package is tested in tests/test_pkg_cmd.c, over the same sources; here is what the
# program has of its own: its calls for files, the lock, the connection, the screen for a passphrase, and its memory.
set -euo pipefail
trap 'echo "pkg.sh: line $LINENO"' ERR
export LC_ALL=C.UTF-8
tcc=$(cd "${1:?usage: pkg.sh <compiler\'s directory>}" && pwd)
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)
server=
work=$(mktemp -d)
trap '[ -z "$server" ] || kill "$server" 2> /dev/null || true; rm -rf "$work"' EXIT
cd "$sos/sdk"
[ -e out/libc.a ] || tools/libc.sh "$tcc" > /dev/null
[ -e out/libz.a ] || tools/compress.sh "$tcc"
mkdir "$work/made" "$work/none"
../apps/base/pkg/build.sh "$tcc" -O2 "$work/made"
pkg=$work/made/pkg
if readelf -d "$pkg" 2> /dev/null | grep NEEDED; then echo "pkg needs a library"; exit 1; fi

# The package's source has every file it is made from.
source=" $(sed -n 's/^source: //p' ../apps/base/PKG.in) "
(cd "$sos" && gcc -MM -DSOS_PROGRAM -DPKG -DZLIB_CONST -DSOS_BOARD_PLUS2=1 -DWALK_OPEN=2 -DWOLFSSL_USER_SETTINGS -Iapps/base/pkg/wolfcrypt -Iapps/base \
    -Iapps/tar -Iapps/http -I. -Isrc -Isdk/out/wolfcrypt -Isdk/out/compress/include apps/tar/{host,card}.c apps/http/conn.c apps/base/pkg/*.c \
    src/files/{gz,gzw,path,tar_parse,tar_write,tarread,unz,walk}.c src/native/{load,load_elf}.c src/net/{http,http_msg}.c src/script/script_opts.c \
    src/shell/{byname,glob,progline,termtext}.c src/time/{timeconv,tzrule,tzshow}.c) |
    grep -o '\(src\|apps/tar\|apps/http\)/[^ ]*' | sort -u | while read -r file; do
    [[ $source == *" $file "* ]] || { echo "base: PKG.in's source has no $file"; exit 1; }
done

# --- packages, as apps/pack.py makes and signs them: small ones, in a repository of their own ---
t=$work/repo
mkdir -p "$t"/apps/{base,foil,needy,one}/{bin,man} "$t/apps/out" "$work/served"
cp "$sos/apps/pack.py" "$t/apps/"
export GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_SYSTEM=/dev/null
ssh-keygen -q -t ed25519 -N '' -C tester -f "$work/key"
ssh-keygen -q -t ed25519 -N '' -C stranger -f "$work/key2"
git -C "$t" init -q
# app <name> <version> [<line of PKG.in>...]
app() {
    { echo "name: $1"; echo "version: $2"; (($# < 3)) || printf '%s\n' "${@:3}"; } > "$t/apps/$1/PKG.in"
    printf 'echo %s %s\n' "$1" "$2" > "$t/apps/$1/bin/$1"
    printf '%s - version %s\n' "$1" "$2" > "$t/apps/$1/man/$1.txt"
    git -C "$t" add -A
}
made() { "$t/apps/pack.py" --uncommitted --key "$work/${key:-key}" --out "$work/${to:-served}" "$@" > /dev/null; }
app foil 1.0; app needy 1.0 "needs: foil >= 1.0"; app one 1.0
mkdir "$work/stranger"
key=key2 to=stranger made one
made foil needy one
rm "$t/apps/base/man/"* 2> /dev/null || true
mkdir "$t/prog"; cp "$pkg" "$t/prog/pkg"
printf '%s\n' "name: base" "version: 1.0" "bin: pkg prog/pkg" > "$t/apps/base/PKG.in"
git -C "$t" add -A
made base
printf '%s\n' "name: base" "version: 1.1" "bin: pkg prog/pkg" > "$t/apps/base/PKG.in"
printf 'more' >> "$t/prog/pkg"
made base
app foil 2.0
made foil

# A fresh card: only the one file, where building.md puts it.
fresh() {
    r=$work/$1
    mkdir -p "$r"/{var/bin,var/conf/pkg,var/man,root,home/ann,p}
    cp "$pkg" "$r/var/bin/pkg"
    chmod 755 "$r/var/bin/pkg"
    cp "$work/served"/*.tgz "$work/key.pub" "$r/p/"
    cp "$work/stranger"/*.tgz "$r/p/strange.tgz"
    [ "${2-}" = bare ] || cp "$work/key.pub" "$r/var/conf/pkg/keys"
}
# The heap build.sh gives it, and what the emulator counts besides.
run() {
    local at=/home/ann
    [ "${as:-root}" = ann ] || at=/root
    PYTHONUNBUFFERED=1 RUN_USER=${as:-root} RUN_HOME=$at IN=${in:-/} LIBS=$work/none MEM=${MEM:-$((1600 << 10))} MEM_SHOW=1 timeout 60 \
        "${PYTHON:-python3}" tools/run.py "$sos" "$r" "${file:-$pkg}" "$@"
}
says() {
    local wanted=$1 status=0
    run "${@:2}" > "$r.out" 2>&1 < "${input:-/dev/null}" || status=$?
    [ "$status" = "$wanted" ] || { echo "pkg ${*:2}: ended with $status, not $wanted"; cat "$r.out"; exit 1; }
}
has() { grep -qF -- "$1" "$r.out" || { echo "no '$1' in:"; cat "$r.out"; exit 1; }; }
hasnt() { ! grep -q -- "$1" "$r.out" || { echo "there is '$1' in:"; cat "$r.out"; exit 1; }; }
is() { [ "$(cat "$r/$1" 2> /dev/null)" = "$2" ] || { echo "$1 isn't '$2'"; exit 1; }; }
gone() { [ ! -e "$r/$1" ] || { echo "$1 is there"; exit 1; }; }
mode() { [ "$(stat -c %a "$r/$1")" = "$2" ] || { echo "$1: $(stat -c %a "$r/$1"), not $2"; exit 1; }; }
settled() { for f in .new .ready .old .get; do gone "var/apps/$f"; done; }

# --- installed, updated, removed; itself too ---
installs() {
    fresh installs bare
    says 1 install /p/foil-1.0.tgz; gone var/bin/foil                     # nobody is trusted yet
    echo no > "$work/no"; echo yes > "$work/yes"
    input=$work/no says 1 key add /p/key.pub; gone var/conf/pkg/keys
    input=$work/yes says 0 key add /p/key.pub; has "packages signed by tester can be installed"
    cmp "$r/var/conf/pkg/keys" "$work/key.pub"; mode var/conf/pkg/keys 644; gone var/conf/pkg/keys.part
    says 0 key; has "$(ssh-keygen -lf "$work/key.pub" | cut -d' ' -f2)  tester"
    says 1 install /p/strange.tgz; gone var/bin/one; gone var/apps/one
    says 0 install /p/foil-1.0.tgz
    is var/bin/foil "echo foil 1.0"; mode var/bin/foil 755; mode var/apps/.lock 600; is var/man/foil.txt "foil - version 1.0"; settled
    # What is closed to others stays closed over an update.
    chmod 700 "$r/var/bin/foil"
    says 0 install /p/foil-2.0.tgz; is var/bin/foil "echo foil 2.0"; mode var/bin/foil 700
    says 0 list; has "foil             2.0"
    says 0 install /p/needy-1.0.tgz
    says 1 remove foil; has "needy needs foil"
    says 0 remove foil needy; gone var/bin/foil; gone var/man/foil.txt; gone var/apps/foil; gone var/bin/needy; settled
    # The copied file becomes the package's, and that one updates itself while it runs.
    says 1 install /p/base-1.0.tgz; has "base: /var/bin/pkg is there and no package's (-f replaces it)"
    file=$r/var/bin/pkg says 0 install -f /p/base-1.0.tgz; cmp "$r/var/bin/pkg" "$pkg"
    file=$r/var/bin/pkg says 0 install /p/base-1.1.tgz; cmp "$r/var/bin/pkg" "$t/prog/pkg"; mode var/bin/pkg 755
    file=$r/var/bin/pkg says 0 list; has "base             1.1"
    says 0 key remove tester; says 0 list; has "[signed by a key that isn't trusted]"
}

# --- as somebody else: at home ---
at_home() {
    fresh at_home
    as=ann in=/home/ann says 0 install /p/foil-1.0.tgz; is home/ann/bin/foil "echo foil 1.0"; gone var/bin/foil
    as=ann says 1 key add /p/key.pub; has "needs root"
    as=ann says 0 remove foil; gone home/ann/bin/foil
    FAIL="28:1:38" as=ann says 1 key new k
}

# --- from the repository ---
downloads() {
    fresh downloads
    port=$(cat "$work/port")
    echo "https://a.example/" > "$r/var/conf/pkg/source"
    NET=$port says 0 available; has "needy"
    NET=$port says 0 install needy; is var/bin/needy "echo needy 1.0"; is var/bin/foil "echo foil 2.0"; settled
    NET=$port says 0 update
    NET=$port says 1 install nosuch; has "nosuch"
    says 1 install one; gone var/bin/one; settled                         # no network
}

# --- one at a time; and a run that was cut short, at every change, is finished or undone by the next ---
locked() {
    fresh locked
    says 0 install /p/foil-1.0.tgz
    FAIL="1w:1:16" says 1 install /p/foil-2.0.tgz; has "another pkg is changing what is installed there"
    FAIL="1w:1:16" says 1 remove foil; has "another pkg"; is var/bin/foil "echo foil 1.0"
    says 0 remove foil
}
cut_short() {
    local part=$1 of=$2 n status
    for ((n = part; n < 200; n += of)); do
        fresh "cut$part"
        says 0 install /p/foil-1.0.tgz
        status=0
        CUT=$n run install /p/foil-2.0.tgz > "$r.cut" 2>&1 || status=$?
        if [ "$status" = 0 ]; then rm -rf "$r"; return; fi
        [ "$status" = 99 ] || { echo "cut before change $n: ended with $status"; cat "$r.cut"; exit 1; }
        says 0 install /p/one-1.0.tgz                                      # another package: what is left over is seen to first
        settled
        v=$(sed 's/echo foil //' "$r/var/bin/foil")
        is var/man/foil.txt "foil - version $v"; grep -q "^version: $v" "$r/var/apps/foil/PKG"
        echo "$v" >> "$work/left.$part"
        says 0 install -f /p/foil-2.0.tgz; is var/bin/foil "echo foil 2.0"
        rm -rf "$r"
    done
    echo "an update has over 200 changes"; exit 1
}

# --- made and signed here ---
makes() {
    fresh makes
    mkdir -p "$r/home/ann/hello" "$r/home/ann/note"
    printf '%s\n' "name: hello" "version: 1.0" "bin: hello hello" > "$r/home/ann/hello/PKG.in"
    printf '%s\n' "name: note" "version: 1.0" "files: *.txt" > "$r/home/ann/note/PKG.in"
    echo text > "$r/home/ann/note/a.txt"
    as=ann in=/home/ann says 1 build hello
    grep -v '^memory:\|^it ' "$r.out" | head -5 | diff - <(printf '%s\n' "pkg: build can't start 'make' yet. Run these instead:" "  cd /home/ann/hello" "  make hello" \
        "  cd /home/ann" "  pkg pack hello")
    as=ann in=/home/ann/hello says 1 build; has "  pkg pack"; hasnt "  cd "
    gone home/ann/hello-1.0.tgz
    as=ann in=/home/ann says 0 build note; [[ $(tar tzf "$r/home/ann/note-1.0.tgz") == *apps/note/a.txt* ]]
    as=ann in=/home/ann says 1 key new k; has "typed on a terminal"; gone home/ann/k
    FAIL="52:1:5" KEYS="x" as=ann in=/home/ann says 1 key new k; has "a check of this board failed"; gone home/ann/k
    FAIL="52:1:38" as=ann in=/home/ann says 1 key new k; has "too old"
    KEYS="s e c ctrl-c" as=ann in=/home/ann says 1 key new k; gone home/ann/k
}
# A passphrase takes the board about 20 seconds and the emulator longer: a run of each side by side.
signs() {
    fresh signs
    mkdir -p "$r/home/ann/note"
    printf '%s\n' "name: note" "version: 1.0" "files: *.txt" > "$r/home/ann/note/PKG.in"
    echo text > "$r/home/ann/note/a.txt"
    ssh-keygen -q -t ed25519 -a 1 -N 'pass word' -C pc -f "$r/home/ann/pc"
    KEYS="p a s s space w o r d enter" as=ann in=/home/ann says 0 pack -s pc note; has "signed by pc"
    hasnt "pass w\|word"                                # what was typed is on no screen
    tar xzf "$r/home/ann/note-1.0.tgz" -C "$r/p"
    echo "pc $(cat "$r/home/ann/pc.pub")" > "$work/signers"
    ssh-keygen -q -Y verify -f "$work/signers" -I pc -n sos-package -s "$r/p/apps/note/PKG.sig" < "$r/p/apps/note/PKG"
    KEYS="w r o n g enter" as=ann in=/home/ann says 1 pack -f -s pc note; has "wrong passphrase"
}

python3 -I "$sos/apps/base/tests/served.py" "$work/served" "$work/port" & server=$!
for _ in $(seq 100); do [ -e "$work/port" ] && break; sleep 0.05; done
names=() pids=()
start() { names+=("$*"); ("$@") > "$work/said.${#pids[@]}" 2>&1 & pids+=($!); }
start installs; start at_home; start downloads; start locked; start makes; start signs
for i in 1 2 3 4 5 6; do start cut_short "$i" 6; done
bad=0
for i in "${!pids[@]}"; do
    wait "${pids[i]}" || { echo "pkg: ${names[i]}:"; cat "$work/said.$i"; bad=1; }
done
((!bad)) || exit 1
[ "$(sort -u "$work"/left.* | xargs)" = "1.0 2.0" ] || { echo "a cut update was never undone, or never finished"; exit 1; }
echo "pkg: installed, updated itself, removed, downloaded, cut short anywhere, made and signed, from one file: $(stat -c %s "$pkg") bytes"
grep -h "^memory:\|^it says" "$work"/*.out | sort -t, -k2 | tail -2
