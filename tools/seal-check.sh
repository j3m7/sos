#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Check a signed build's signature, and seal it again when it doesn't verify (#325). The build
# runs this after the SDK's own post-link steps (CMakeLists.txt, "Signed builds").
#
# picotool 2.3.1's `seal --sign` writes an invalid signature now and then (1 of 50 seals of
# the same image in a test). A board with secure boot refuses such an image and stays in the
# USB bootloader. So after the build: if the ELF, BIN or UF2 doesn't verify (`picotool info -b`),
# the ELF is sealed again with the same key, the BIN, HEX and UF2 are made from it again as the
# SDK makes them, and the check is repeated, up to 3 times. If it still fails, the outputs are
# deleted, so that nothing unsigned-looking is left to flash and the next build links again, and
# the build fails.
#
#   tools/seal-check.sh <picotool> <objcopy> <key.pem> <dir> <name> [<uf2 convert args>...]
#
# <dir>/<name>.elf, .bin, .hex and .uf2 are the outputs; the last arguments are what the SDK
# passes to `picotool uf2 convert` after the two file names.

set -euo pipefail
[[ $# -ge 5 ]] || { echo "usage: $0 <picotool> <objcopy> <key.pem> <dir> <name> [uf2 args...]" >&2; exit 2; }
picotool=$1 objcopy=$2 key=$3 dir=$4 name=$5
shift 5
uf2_args=("$@")
elf=$dir/$name.elf bin=$dir/$name.bin hex=$dir/$name.hex uf2=$dir/$name.uf2

# Both lines must say "verified": the hash (the image is what was sealed) and the signature.
verified() {
    local out
    out=$("$picotool" info "$1" -b 2>&1) || return 1
    grep -Eq '^ *hash: *verified' <<<"$out" && grep -Eq '^ *signature: *verified' <<<"$out"
}

all_verified() {
    verified "$elf" && verified "$bin" && { [[ ! -e $uf2 ]] || verified "$uf2"; }
}

for try in 1 2 3; do
    all_verified && exit 0
    echo "seal-check: $name's signature doesn't verify (picotool seal, #325); sealing again ($try of 3)" >&2
    "$picotool" seal --quiet "$elf" "$elf" "$key" --sign --hash
    "$objcopy" -Oihex "$elf" "$hex"
    "$objcopy" -Obinary "$elf" "$bin"
    if [[ -e $uf2 ]]; then
        "$picotool" uf2 convert --quiet "$elf" "$uf2" "${uf2_args[@]}"
    fi
done
all_verified && exit 0
rm -f "$elf" "$bin" "$hex" "$uf2"
echo "seal-check: $name's signature still doesn't verify after 3 seals: outputs deleted" >&2
exit 1
