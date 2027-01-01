#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# screen-so.sh <our compiler's directory>: out/libscreen.so.1, the full-screen list, pager and editor as a shared library, for a
# board's /var/lib. After libc.sh, as it uses the shared C library. What it offers is the list view/offers.txt; a program has
# what view/files.sh says among its arguments for cc.sh. out/libscreen.a is the same for a program that has it built in.
set -euo pipefail
export LC_ALL=C
tcc=$(cd "${1:?usage: screen-so.sh <our compiler\'s directory>}" && pwd)
cd "$(dirname "${BASH_SOURCE[0]}")/.."
[[ -f out/libc.a ]] || { echo "screen-so.sh: run libc.sh with this compiler first" >&2; exit 1; }
to=out/screen
rm -rf $to out/libscreen.so.1 out/libscreen.a
mkdir -p $to
cc=("$tcc/thumb-tcc" "-B$tcc" -O2 -nostdinc -Ilibc/include -Ilibc/musl/include "-I$tcc/include" -D__SOS_SHARED__)
mapfile -t args < <(view/files.sh --sources)
options=() files=()
for a in "${args[@]}"; do
    case $a in -*) options+=("$a") ;; *) files+=("$a") ;; esac
done
printf '%s\n' "${files[@]}" | xargs -P "${JOBS:-6}" -I{} sh -c 'f=$1 to=$2; shift 2; exec "$@" -c "$f" -o "$to/$(basename "$f" .c).o"' - {} $to "${cc[@]}" "${options[@]}"
"$tcc/thumb-tcc" -ar rcs out/libscreen.a $to/*.o
[[ -f out/libc.so.1 ]] || exit 0          # programs in one part: no shared libraries
mapfile -t names < <(sed 's/#.*//; s/ .*//; /^$/d' view/offers.txt)
{ echo '{ global:'; printf '%s;\n' "${names[@]}"; echo 'local: *; };'; } > $to/names
"${cc[@]}" -Istart -I../src -c start/lib_note.c -o $to/note.so.o
"$tcc/thumb-tcc" "-B$tcc" -nostdlib -shared -Wl,-soname=libscreen.so.1 -Wl,--version-script=$to/names "${names[@]/#/-Wl,-u,}" $to/note.so.o \
    out/libscreen.a out/libc.so.1 out/libc-local.a "$tcc/thumb-plain-atomics.a" "$tcc/thumb-libtcc1.a" -o out/libscreen.so.1
chmod 644 out/libscreen.so.1
python3 tools/lib-hash.py out/libscreen.so.1
