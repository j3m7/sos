#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Seal a release image with your own key (issue #658; docs/releasing.md, "Seal a release for your
# board"): a board with secure boot runs only images signed with a key whose hash is in its OTP,
# and the release workflow holds no key. The steps are the build's own for a signed image:
#
#   1. picotool seal --sign --hash, from the ELF as linked (the release's
#      sos-<tag>-<preset>.unsealed.elf). Never from a sealed ELF: every image is sealed with its
#      hash already, and sealing it again appends a second block instead of replacing it (#333).
#   2. The .bin with objcopy, and the .uf2 with picotool uf2 convert and the arguments the SDK
#      gives it for the RP2350 (every SOS board): --family rp2350-arm-s --platform rp2350
#      --abs-block.
#   3. tools/seal-check.sh: the .elf, .bin and .uf2 must show "hash: verified" and "signature:
#      verified"; picotool 2.3.1's seal writes a bad signature now and then (#325), and then the
#      image is sealed again from the unsealed ELF, up to 3 times.
#
#   tools/release/seal.sh <unsealed.elf> <key.pem> <outdir>
#
# Writes <outdir>/<name>.elf, .bin and .uf2, where <name> is the input's name without
# ".unsealed.elf" (sos-v0.1.0-release.unsealed.elf: sos-v0.1.0-release.*), and a copy of the
# input beside them. Needs picotool 2.3.1 and arm-none-eabi-objcopy ($PICOTOOL and $OBJCOPY name
# others: the host's own objcopy can't read an ARM image). Exits 0 when all three verify, 1
# otherwise (the outputs are then deleted), 2 on bad usage.

set -euo pipefail
usage='tools/release/seal.sh <unsealed.elf> <key.pem> <outdir>'
here=$(cd "$(dirname "$0")" && pwd)

if [[ $# -ne 3 ]]; then
    echo "usage: $usage" >&2
    exit 2
fi
in=$1 key=$2 out=$3
picotool=${PICOTOOL:-picotool}
objcopy=${OBJCOPY:-arm-none-eabi-objcopy}
uf2_args=(--family rp2350-arm-s --platform rp2350 --abs-block)

for tool in "$picotool" "$objcopy"; do
    command -v "$tool" >/dev/null || { echo "seal: $tool isn't installed (or set \$PICOTOOL / \$OBJCOPY)" >&2; exit 1; }
done
[[ -r $in ]] || { echo "seal: can't read $in" >&2; exit 1; }
[[ -r $key ]] || { echo "seal: can't read the key $key" >&2; exit 1; }
name=$(basename "$in")
if [[ $name != *.unsealed.elf ]]; then
    echo "seal: $in isn't an unsealed ELF (sos-<tag>-<preset>.unsealed.elf): seal from the ELF" >&2
    echo "  as linked, not from a sealed one (#333)" >&2
    exit 1
fi
name=${name%.unsealed.elf}
# The ELF as linked has no hash yet; a sealed one does. picotool says which.
if grep -Eq '^ *(hash|signature):' < <("$picotool" info -b "$in" 2>/dev/null); then
    echo "seal: $in is already sealed: use the release's .unsealed.elf (#333)" >&2
    exit 1
fi

mkdir -p "$out"
if [[ $(cd "$(dirname "$in")" && pwd)/$(basename "$in") != $(cd "$out" && pwd)/$name.unsealed.elf ]]; then
    cp "$in" "$out/$name.unsealed.elf"
fi
"$picotool" seal --quiet "$out/$name.unsealed.elf" "$out/$name.elf" "$key" --sign --hash
"$objcopy" -Obinary "$out/$name.elf" "$out/$name.bin"
"$picotool" uf2 convert --quiet "$out/$name.elf" "$out/$name.uf2" "${uf2_args[@]}"
# Verify, and seal again if picotool's seal went wrong (the build's own path, #325).
seal_check=$here/../seal-check.sh
bash "$seal_check" "$picotool" "$objcopy" "$key" "$out" "$name" "${uf2_args[@]}" ||
    { echo "seal: $out/$name doesn't verify: nothing left to flash" >&2; exit 1; }
rm -f "$out/$name.hex"          # seal-check.sh makes one when it seals again; nothing uses it
echo "seal: $out/$name.{elf,bin,uf2}: hash verified, signature verified"
