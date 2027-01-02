#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# build.sh <compiler's directory> <-O0 or -O2> <directory>: `pkg` there, one file that needs no library on the card: it installs those. After
# sdk/tools/libc.sh and compress.sh. In sdk/out/wolfcrypt: wolfCrypt's sources as they were used, and its licence. They are the firmware's
# (lib/wolfssl's commit), unchanged; SOS_WOLFSSL: a directory with them.
set -euo pipefail
tcc=$(cd "${1:?usage: build.sh <compiler\'s directory> <level> <directory>}" && pwd)
sos=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)
level=$2 to=$(cd "$3" && pwd) w=$sos/sdk/out/wolfcrypt
if [[ -n ${SOS_WOLFSSL:-} ]]; then
    from=$(cd "$SOS_WOLFSSL" && pwd)
elif [[ -d $sos/wolfcrypt ]]; then              # base's source package
    from=$sos/wolfcrypt
elif [[ ! -e $sos/.git ]]; then                 # a release's source archive
    from=$sos/lib/wolfssl
else
    commit=$("$sos/tools/deps.sh" pins | awk '$1 == "wolfssl" { print $2 }')
    from=$("$sos/tools/deps.sh" copy "$sos/sdk/out/deps" wolfssl "$commit")
fi
crypt=({aes,coding,ed25519,fe_operations,ge_operations,hash,sha256,sha512}.c)
rm -rf "$w"
mkdir -p "$w/wolfcrypt/src" "$w/wolfssl/wolfcrypt"
cp "$from/COPYING" "$w/"
cp "$from"/wolfssl/*.h "$w/wolfssl/"
cp "$from"/wolfssl/wolfcrypt/*.h "$w/wolfssl/wolfcrypt/"
for f in "${crypt[@]}" misc.c; do cp "$from/wolfcrypt/src/$f" "$w/wolfcrypt/src/"; done

if [[ -d $sos/sdk/out/card/licences-compress ]]; then       # build-self.sh's, for the package
    l=$sos/sdk/out/card/licences-pkg
    rm -rf "$l"
    cp -R "$sos/sdk/out/card/licences-compress" "$l"
    cp "$from/COPYING" "$l/LICENCE.wolfssl"
fi

mapfile -t own < <(printf "$sos/apps/base/pkg/%s.c\n" b64 bcryptkdf host opensshkey pkgarea pkgcmd pkgfile pkgkeys pkgpack pkgplan pkgrecipe pkgsign sosnames sshsig)
mapfile -t shared < <(printf "$sos/src/%s.c\n" files/gz files/gzw files/path files/tar_parse files/tar_write files/tarread files/unz files/walk \
    native/load native/load_elf net/http net/http_msg script/script_opts shell/byname shell/glob shell/progline shell/termtext time/timeconv time/tzrule time/tzshow)
# The heap: what `pkg` needs is written at the end of tests/pkg.sh.
SOS_SHARED='' "$sos/sdk/tools/cc.sh" "$tcc" --libc "$level" -heap-size=1048576 -DSOS_PROGRAM -DPKG -DZLIB_CONST -DSOS_BOARD_PLUS2=1 -DWALK_OPEN=2 \
    -DWOLFSSL_USER_SETTINGS "-I$sos/apps/base/pkg/wolfcrypt" "-I$sos/apps/base" "-I$sos/apps/tar" "-I$sos/apps/http" "-I$sos" "-I$sos/src" "-I$w" \
    "-I$sos/sdk/out/compress/include" "$sos"/apps/tar/{host,card}.c "$sos/apps/http/conn.c" "$sos/apps/base/man_topic.c" "${own[@]}" "${shared[@]}" \
    "${crypt[@]/#/$w/wolfcrypt/src/}" "$sos/sdk/out/libz.a" -o "$to/pkg"
python3 -I "$sos/sdk/tools/apart.py" "$to/pkg" > /dev/null
