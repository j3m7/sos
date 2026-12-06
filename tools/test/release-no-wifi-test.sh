#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of tools/release/no-wifi-check.py (THIRD_PARTY.md, "cyw43-driver license: not in
# releases"): with stand-in files, no firmware build. It must pass what a release publishes and
# refuse, by name or by content, anything with the Wi-Fi driver or its blob, including a marker
# split across two UF2 blocks and a blob inside a tarball. Exits with the number of failed checks.
#
# Usage: tools/test/release-no-wifi-test.sh

set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
check=$root/tools/release/no-wifi-check.py
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
failed=0
T=v0.1.0-rc.9

# expect <exit status> <description> <args...>
expect() {
    local want=$1 what=$2; shift 2
    local out got
    out=$(python3 "$check" "$@" 2>&1); got=$?
    if [[ $got == "$want" ]]; then
        echo "ok: $what"
    else
        echo "FAIL: $what: exit $got, want $want"; echo "$out" | sed 's/^/  /'
        failed=$((failed + 1))
    fi
}

# uf2 <out> <payload file>: a UF2 file of 256-byte blocks carrying the payload.
uf2() {
    python3 - "$1" "$2" <<'PY'
import struct, sys
data = open(sys.argv[2], "rb").read()
blocks = [data[i:i + 256] for i in range(0, len(data), 256)]
with open(sys.argv[1], "wb") as f:
    for n, b in enumerate(blocks):
        f.write(struct.pack("<8I", 0x0A324655, 0x9E5D5157, 0x2000, 0x10000000 + 256 * n,
                            len(b), n, len(blocks), 0xE48BFF59) + b.ljust(476, b"\0")
                + struct.pack("<I", 0x0AB16F30))
PY
}

clean=$tmp/clean
mkdir -p "$clean"
head -c 4000 /dev/zero | tr '\0' 'x' > "$tmp/plain.img"
for p in offline pico2; do
    for ext in bin elf unsealed.elf; do cp "$tmp/plain.img" "$clean/sos-$T-$p.$ext"; done
    uf2 "$clean/sos-$T-$p.uf2" "$tmp/plain.img"
done
mkdir -p "$tmp/man"; echo "NAME" > "$tmp/man/ls.txt"
tar -czf "$clean/sos-$T-man.tar.gz" -C "$tmp/man" ls.txt
mkdir -p "$tmp/tools/src"; echo "/* talks to the cyw43 chip */" > "$tmp/tools/src/pins.c"
tar -czf "$clean/sos-$T-tools.tar.gz" -C "$tmp" tools
(cd "$clean" && sha256sum -- * > SHA256SUMS)
expect 0 "a release of offline and pico2 passes (a source naming cyw43 in the tarball is fine)" "$clean"

for p in release release-dev-INSECURE minsize headless; do
    cp "$tmp/plain.img" "$tmp/sos-$T-$p.bin"
    expect 1 "$p images are refused by name" "$tmp/sos-$T-$p.bin"
done
cp "$tmp/plain.img" "$tmp/sos-$T-release-dev-INSECURE.unsealed.elf"
expect 1 "an unsealed release-dev ELF is refused by name" "$tmp/sos-$T-release-dev-INSECURE.unsealed.elf"

{ head -c 1000 /dev/zero; printf 'cyw43_arch_init'; head -c 1000 /dev/zero; } > "$tmp/sos-$T-offline.elf"
expect 1 "an image holding the driver's symbols is refused" "$tmp/sos-$T-offline.elf"
{ head -c 1000 /dev/zero; printf 'CYW43 wifi up'; } > "$tmp/sos-$T-pico2.elf"
expect 1 "an image holding \"CYW43\" in capitals is refused (any case)" "$tmp/sos-$T-pico2.elf"
{ head -c 1000 /dev/zero; printf '43439A0-ROML'; } > "$tmp/sos-$T-offline.bin"
expect 1 "the blob's version line in capitals is refused (any case)" "$tmp/sos-$T-offline.bin"
{ head -c 1000 /dev/zero; printf '43439a0-roml/sdio Version: 7.95.49'; } > "$tmp/sos-$T-pico2.bin"
expect 1 "an image holding the blob's version line is refused" "$tmp/sos-$T-pico2.bin"

# "wl0id=" split across the first two 256-byte blocks: only the joined payload shows it.
{ head -c 253 /dev/zero | tr '\0' 'x'; printf 'wl0id=0x431b'; head -c 600 /dev/zero | tr '\0' 'x'; } > "$tmp/split.img"
uf2 "$tmp/sos-$T-offline.uf2" "$tmp/split.img"
expect 1 "a UF2 with the blob's NVRAM split across two blocks is refused" "$tmp/sos-$T-offline.uf2"

mkdir -p "$tmp/t2/x"; printf 'junk 43439a0-roml junk' > "$tmp/t2/x/blob.bin"
tar -czf "$tmp/sos-$T-tools.tar.gz" -C "$tmp/t2" x
expect 1 "a tarball holding the blob is refused" "$tmp/sos-$T-tools.tar.gz"

printf 'not a uf2' > "$tmp/sos-$T-pico2.uf2"
expect 1 "a .uf2 that isn't one is refused" "$tmp/sos-$T-pico2.uf2"

# Only the names package.sh makes, all of one tag (#778).
for n in sos-$T-images.zip sos-$T-images.tar.xz sos-$T-offline.hex sos-$T-offline.img \
         sos-$T-release-offline.img notes.md sos-$T-offline.unsealed.bin sos-v0.1-offline.bin; do
    cp "$tmp/plain.img" "$tmp/$n"
    expect 1 "a file named $n is refused" "$tmp/$n"
    rm "$tmp/$n"
done
cp -r "$clean" "$tmp/mixed"; cp "$tmp/plain.img" "$tmp/mixed/sos-v0.1.0-rc.8-pico2.bin"
expect 1 "files of two releases are refused" "$tmp/mixed"
mkdir -p "$tmp/one"
cp "$tmp/plain.img" "$tmp/one/sos-$T-provision.conf.example"
gzip -c "$tmp/plain.img" > "$tmp/one/sos-$T-tz.bundle.gz"
tar -czf "$tmp/one/sos-$T-licenses.tar.gz" -C "$tmp" plain.img
expect 0 "every other published name passes" "$tmp/one"

# Inside the tools tarball: a tarball or .gz member is opened in turn; a member in a format
# the check can't read is refused.
mkdir -p "$tmp/t3/inner" "$tmp/t3/outer"; printf 'junk 43439a0-roml junk' > "$tmp/t3/inner/blob.bin"
tar -czf "$tmp/t3/outer/inner.tar.gz" -C "$tmp/t3" inner
tar -czf "$tmp/sos-$T-tools.tar.gz" -C "$tmp/t3" outer
expect 1 "the blob in a tarball inside the tools tarball is refused" "$tmp/sos-$T-tools.tar.gz"
rm -rf "$tmp/t3"; mkdir -p "$tmp/t3/d"; printf 'junk wl0id=1 junk' | gzip > "$tmp/t3/d/nvram.gz"
tar -czf "$tmp/sos-$T-tools.tar.gz" -C "$tmp/t3" d
expect 1 "the blob in a .gz inside the tools tarball is refused" "$tmp/sos-$T-tools.tar.gz"
rm -rf "$tmp/t3"; mkdir -p "$tmp/t3/d"; printf 'anything' | xz > "$tmp/t3/d/thing.xz"
tar -czf "$tmp/sos-$T-tools.tar.gz" -C "$tmp/t3" d
expect 1 "an .xz inside the tools tarball is refused (can't be read)" "$tmp/sos-$T-tools.tar.gz"
rm -rf "$tmp/t3"; mkdir -p "$tmp/t3/d"; printf ':10000000CYW43...\n' > "$tmp/t3/d/fw.elf"
tar -czf "$tmp/sos-$T-tools.tar.gz" -C "$tmp/t3" d
expect 1 "an image inside the tools tarball holding the driver's name is refused" "$tmp/sos-$T-tools.tar.gz"

# Images inside the tools tarball by any name (#893): the driver's name is searched in a member
# named .UF2/.BIN in capitals, in a .BIN.gz's content, in a UF2's joined payload (split across
# two blocks), and in an ELF named as something else.
{ head -c 254 /dev/zero | tr '\0' 'x'; printf 'cyw43_arch_init'; head -c 600 /dev/zero | tr '\0' 'x'; } > "$tmp/split-drv.img"
nested() {                              # nested <description> <member name> <file>
    rm -rf "$tmp/t3"; mkdir -p "$tmp/t3/tools/board"; cp "$3" "$tmp/t3/tools/board/$2"
    tar -czf "$tmp/sos-$T-tools.tar.gz" -C "$tmp/t3" tools
    expect 1 "$1" "$tmp/sos-$T-tools.tar.gz"
}
uf2 "$tmp/split-drv.uf2" "$tmp/split-drv.img"
nested "a UF2 in the tools tarball with the driver's name split across two blocks is refused" \
    x.uf2 "$tmp/split-drv.uf2"
nested "a member named x.UF2 holding the driver is refused" x.UF2 "$tmp/split-drv.uf2"
nested "a UF2 under a name that isn't an image's is refused" fw.dat "$tmp/split-drv.uf2"
{ head -c 100 /dev/zero; printf 'cyw43_arch_init'; } > "$tmp/drv.raw"
nested "a member named X.BIN holding the driver is refused" X.BIN "$tmp/drv.raw"
gzip -c "$tmp/drv.raw" > "$tmp/drv.raw.gz"
nested "a member named x.BIN.gz holding the driver is refused" x.BIN.gz "$tmp/drv.raw.gz"
{ printf '\x7fELF'; head -c 100 /dev/zero; printf 'cyw43_arch_init'; } > "$tmp/drv.elfdata"
nested "an ELF named as something else holding the driver is refused" helper "$tmp/drv.elfdata"
rm -rf "$tmp/t3"; mkdir -p "$tmp/t3/tools/board"; cp "$tmp/drv.raw" "$tmp/t3/tools/board/notes.txt"
tar -czf "$tmp/sos-$T-tools.tar.gz" -C "$tmp/t3" tools
expect 0 "a text member naming cyw43 still passes (only images are checked for the name)" \
    "$tmp/sos-$T-tools.tar.gz"

expect 2 "no arguments is a usage error"
expect 2 "a missing path is a usage error" "$tmp/nothing-here"

exit "$failed"
