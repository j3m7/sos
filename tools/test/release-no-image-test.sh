#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of tools/release/no-image-check.py (docs/design/build-targets.md §7 phase 2): with
# stand-in files, no firmware build. It must pass what a release publishes and what the workflow
# uploads as logs, and refuse any image, by name or by content, at any depth in the archives,
# the Wi-Fi firmware blob, and local.cmake. Exits with the number of failed checks.
#
# Usage: tools/test/release-no-image-test.sh

set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
check=$root/tools/release/no-image-check.py
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
failed=0
T=v0.1.0-rc.9
S=sos-$T-source
# The blob's markers, built in two halves so that this file doesn't hold them.
ROML="43439a0""-roml"
NVRAM="wl0""id="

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

# source <dir>: tmp/rel/sos-$T-source.tar.gz from the tree <dir> (the top of sos-$T-source/).
source_tar() {
    tar -czf "$tmp/rel/$S.tar.gz" -C "$1/.." "$S"
}

# A release as package.sh makes it, with a source tree holding the test data it really has.
rel=$tmp/rel src=$tmp/src/$S
mkdir -p "$rel" "$src/src" "$src/tests/data/uf2" "$src/tests/fuzz/corpus/bootkey" \
         "$src/lib/wolfssl/certs/test" "$src/tests/data/archives/tar"
echo "int main(void) { return 0; }  /* talks to the cyw43 chip */" > "$src/src/main.c"
head -c 2000 /dev/urandom > "$src/tests/data/uf2/f3-s10-sealed.bin"
printf '\xd3\xde\xff\xff\x42\x01\x01\x10' > "$src/tests/fuzz/corpus/bootkey/seed-signed"
echo "0A1B2C" > "$src/lib/wolfssl/certs/test/client-ecc-cert-ski.hex"
printf 'junk' > "$src/tests/data/archives/junk.gz"
head -c 300 /dev/urandom | gzip | head -c 40 > "$src/tests/data/archives/tar/cut.tgz"
source_tar "$src"
echo "Europe/Madrid CET-1CEST" | gzip > "$rel/sos-$T-tz.bundle.gz"
echo "# example" > "$rel/sos-$T-provision.conf.example"
mkdir -p "$tmp/lic/sos-$T-licenses"; echo "GPL" > "$tmp/lic/sos-$T-licenses/LICENSE"
tar -czf "$rel/sos-$T-licenses.tar.gz" -C "$tmp/lic" "sos-$T-licenses"
(cd "$rel" && sha256sum -- * > SHA256SUMS)
expect 0 "a release passes (a source naming cyw43, test data, the allowed members)" --release "$rel"
expect 0 "the same files pass without --release" "$rel"

logs=$tmp/logs
mkdir -p "$logs"; echo "build: release: SOS-COMMIT=0123456789ab" > "$logs/build-release.log"
echo "| Library | Version |" > "$logs/deps.md"
expect 0 "build logs and the deps table pass as an artifact" "$logs"
expect 1 "but not as release files" --release "$logs"
cp "$rel/sos-$T-licenses.tar.gz" "$rel/sos-$T-man.tar.gz"
expect 1 "an archive of the manual pages isn't a release file any more" --release "$rel"
rm "$rel/sos-$T-man.tar.gz"

# Images by name: at the top whatever the content, any case, also gzipped.
head -c 4000 /dev/zero | tr '\0' 'x' > "$tmp/plain"
for n in sos-$T-release.uf2 sos-$T-release.bin sos-$T-release.elf sos-$T-release.unsealed.elf \
         sos.hex sos.dfu SOS.BIN x.Uf2 sos.bin.gz; do
    mkdir -p "$tmp/one"; cp "$tmp/plain" "$tmp/one/$n"
    expect 1 "a file named $n is refused" "$tmp/one"
    rm -rf "$tmp/one"
done

# Images by content, under any name.
mkdir -p "$tmp/c"
{ printf '\x7fELF'; head -c 200 /dev/zero; } > "$tmp/c/build.log"
expect 1 "an ELF named as a log is refused" "$tmp/c"
rm -rf "$tmp/c"; mkdir -p "$tmp/c"; uf2 "$tmp/c/deps.md" "$tmp/plain"
expect 1 "a UF2 named as something else is refused" "$tmp/c"
rm -rf "$tmp/c"; mkdir -p "$tmp/c"
{ head -c 300 /dev/zero; printf '\xd3\xde\xff\xff'; head -c 300 /dev/zero; } > "$tmp/c/data.dat"
expect 1 "a raw image (the picobin marker) under any name is refused" "$tmp/c"
gzip -c "$tmp/c/data.dat" > "$tmp/c/x.gz"; rm "$tmp/c/data.dat"
expect 1 "a raw image inside a .gz is refused" "$tmp/c"
rm -rf "$tmp/c"

# The blob, anywhere.
mkdir -p "$tmp/c"; printf 'junk %s junk' "$ROML" > "$tmp/c/notes.txt"
expect 1 "the blob's version line is refused" "$tmp/c"
printf 'JUNK %s' "${ROML^^}" > "$tmp/c/notes.txt"
expect 1 "the blob's version line in capitals is refused" "$tmp/c"
printf 'x %s0x431b' "$NVRAM" > "$tmp/c/notes.txt"
expect 1 "the blob's NVRAM is refused" "$tmp/c"
rm -rf "$tmp/c"

# Inside the source archive: each rule at depth, and the allowlist only at its exact path.
inside() {                              # inside <want> <description> <path in tree> <file>
    rm -rf "$tmp/src2"; mkdir -p "$tmp/src2/$S/$(dirname "$3")"; cp "$4" "$tmp/src2/$S/$3"
    rm -f "$rel/$S.tar.gz"; source_tar "$tmp/src2/$S"
    (cd "$rel" && sha256sum -- sos-* > SHA256SUMS)
    expect "$1" "$2" --release "$rel"
}
uf2 "$tmp/img.uf2" "$tmp/plain"
inside 1 "a .uf2 in the source archive is refused" build/sos.uf2 "$tmp/plain"
inside 1 "a UF2 named .bin in the source archive is refused" tests/data/x.bin "$tmp/img.uf2"
inside 1 "a UF2 named .txt in the source archive is refused" docs/x.txt "$tmp/img.uf2"
{ printf '\x7fELF'; head -c 100 /dev/zero; } > "$tmp/elf"
inside 1 "an ELF in the source archive is refused" tools/helper "$tmp/elf"
{ head -c 10 /dev/zero; printf '\xd3\xde\xff\xff'; } > "$tmp/raw"
inside 1 "a raw image named .bin in the source archive is refused" tests/data/uf2/x.bin "$tmp/raw"
inside 0 "a .bin test file without a marker passes" tests/data/uf2/y.bin "$tmp/plain"
inside 0 "the bootkey seed passes at its exact path" tests/fuzz/corpus/bootkey/seed-sealed "$tmp/raw"
inside 1 "the same seed elsewhere is refused" tests/fuzz/corpus/bootkey/seed-other "$tmp/raw"
inside 1 "an allowed path with another reason is refused (ELF as a seed)" \
    tests/fuzz/corpus/bootkey/seed-sealed "$tmp/elf"
inside 1 "a .hex elsewhere is refused" lib/wolfssl/certs/test/other.hex "$tmp/plain"
# The test programs: ELF files, by their very bytes at their exact paths.
hello=tests/data/native/hello.elf
inside 0 "a test program passes at its exact path" $hello "$root/$hello"
inside 0 "one without an ending passes too" tests/fuzz/corpus/native_lib/use "$root/tests/fuzz/corpus/native_lib/use"
inside 1 "the same program elsewhere is refused" tests/data/native/other.elf "$root/$hello"
inside 1 "another ELF file under a test program's name is refused" $hello "$tmp/elf"
inside 1 "a UF2 image under a test program's name is refused" $hello "$tmp/img.uf2"
inside 1 "a raw image under a test program's name is refused" $hello "$tmp/raw"
{ cat "$root/$hello"; cat "$tmp/raw"; } > "$tmp/longer"
inside 1 "a test program with an image behind it is refused" $hello "$tmp/longer"
# --tree: the files of a checkout, by the same rules.
git init -q "$tmp/tree"
mkdir -p "$tmp/tree/tests/data/native"
cp "$root/$hello" "$tmp/tree/$hello"; echo text > "$tmp/tree/README"
git -C "$tmp/tree" add -A
tree() {                                # tree <want> <description>
    local out got
    out=$(cd "$tmp/tree" && python3 "$check" --tree 2>&1); got=$?
    if [[ $got == "$1" ]]; then echo "ok: $2"
    else echo "FAIL: $2: exit $got, want $1"; echo "$out" | sed 's/^/  /'; failed=$((failed + 1)); fi
}
tree 0 "--tree: a checkout with a test program passes"
cp "$tmp/elf" "$tmp/tree/new-test"
tree 0 "--tree: a file git doesn't track isn't looked at"
git -C "$tmp/tree" add new-test
tree 1 "--tree: an ELF file that is added is refused"
git -C "$tmp/tree" rm -q -f new-test; cp "$tmp/elf" "$tmp/tree/$hello"
tree 1 "--tree: a changed test program is refused"
printf 'nope' > "$tmp/bad.gz"
inside 0 "a broken .gz test input passes at its exact path" tests/data/archives/badcrc.gz "$tmp/bad.gz"
inside 1 "a broken .gz elsewhere is refused" tests/data/other.gz "$tmp/bad.gz"
printf 'x' | xz > "$tmp/x.xz"
inside 1 "an .xz in the source archive is refused (can't be read)" tests/data/x.xz "$tmp/x.xz"
printf 'set(SOS_WIFI_PASSWORD "x")\n' > "$tmp/local"
inside 1 "local.cmake in the source archive is refused" local.cmake "$tmp/local"
printf '%s' "$ROML" > "$tmp/blobtext"
inside 1 "the blob in the source archive is refused" lib/x/fw.h "$tmp/blobtext"
# Nested: an image in a tarball in the source archive; a .bin.gz holding a UF2.
mkdir -p "$tmp/n/d"; cp "$tmp/img.uf2" "$tmp/n/d/fw.dat"; tar -cf "$tmp/n.tar" -C "$tmp/n" d
inside 1 "a UF2 in a tarball in the source archive is refused" tests/data/n.tar "$tmp/n.tar"
gzip -c "$tmp/img.uf2" > "$tmp/img.bin.gz"
inside 1 "a UF2 in a .bin.gz in the source archive is refused" tests/data/img.bin.gz "$tmp/img.bin.gz"
# An allowed path only counts in a source archive: the same member in the licenses archive is not.
rm -rf "$tmp/m"; mkdir -p "$tmp/m/tests/fuzz/corpus/bootkey"; cp "$tmp/raw" "$tmp/m/tests/fuzz/corpus/bootkey/seed-sealed"
tar -czf "$rel/sos-$T-licenses.tar.gz" -C "$tmp/m" tests
inside 1 "an allowed path outside the source archive is refused" docs/ok.txt "$tmp/plain"
tar -czf "$rel/sos-$T-licenses.tar.gz" -C "$tmp/lic" "sos-$T-licenses"

# Archives and compressed files found by their magic numbers, under any name, the top included
# (#1060 review).
raw=$tmp/raw.img
{ head -c 100 /dev/zero; printf '\xd3\xde\xff\xff'; head -c 300 /dev/zero; } > "$raw"
top() {                                 # top <description> <file name> <maker of its bytes...>
    rm -rf "$tmp/c"; mkdir -p "$tmp/c"; "${@:3}" > "$tmp/c/$2"
    expect 1 "$1" "$tmp/c"
}
top "a gzipped raw image named build-release.log is refused" build-release.log gzip -c "$raw"
mkdir -p "$tmp/tt/d"; cp "$tmp/img.uf2" "$tmp/tt/d/fw.dat"; tar -cf "$tmp/tt.tar" -C "$tmp/tt" d
top "a gzipped tar holding a UF2, named build-release.log, is refused" build-release.log \
    gzip -c "$tmp/tt.tar"
top "data.gz holding a tar holding a UF2 is refused" data.gz gzip -c "$tmp/tt.tar"
top "a tar named build-release.log holding a UF2 is refused" build-release.log cat "$tmp/tt.tar"
# Only opening the tar finds this one: a gzipped raw image, as a member of a plain tar.
mkdir -p "$tmp/tg/d"; gzip -c "$raw" > "$tmp/tg/d/fw.dat"; tar -cf "$tmp/tg.tar" -C "$tmp/tg" d
top "a tar named build-release.log holding a gzipped raw image is refused" build-release.log \
    cat "$tmp/tg.tar"
python3 -c 'import sys, zipfile; z = zipfile.ZipFile(sys.argv[1], "w", zipfile.ZIP_DEFLATED); z.writestr("sos.elf", b"\x7fELF" + bytes(500)); z.close()' "$tmp/images.zip"
top "a deflated zip holding an ELF is refused" images.zip cat "$tmp/images.zip"
top "the same zip named build-release.log is refused" build-release.log cat "$tmp/images.zip"
top "an image in xz named sos.txz is refused" sos.txz xz -c "$raw"
top "an xz file named notes.txt is refused" notes.txt xz -c "$raw"
top "a zstd file is refused (by its magic)" notes.txt printf '\x28\xb5\x2f\xfdxxxx'
top "a bzip2 file is refused (by its magic)" notes.txt printf 'BZh91AY&SY'
top "a 7z file is refused (by its magic)" notes.txt printf '7z\xbc\xaf\x27\x1cxxxx'
mkdir -p "$tmp/tb/d"; cp "$raw" "$tmp/tb/d/x.bin"; tar -czf "$tmp/tb.tgz" -C "$tmp/tb" d
inside 1 "a raw image named .bin in a .tgz in the source archive is refused" tests/data/x.tgz "$tmp/tb.tgz"
cp "$tmp/tb.tgz" "$tmp/tb.dat"
inside 1 "the same .tgz under another name in the source archive is refused" tests/data/x.dat "$tmp/tb.dat"

# Zips are opened (#1505), and only when every byte is accounted for: a file each in tmp/z, whose
# name says whether it must pass.
mkdir -p "$tmp/z"
python3 - "$tmp/z" "$tmp/img.uf2" "$raw" <<'PY'
import gzip, io, os, struct, sys, tarfile, zipfile, zlib
d, uf2, raw = sys.argv[1], open(sys.argv[2], "rb").read(), open(sys.argv[3], "rb").read()
S, D = zipfile.ZIP_STORED, zipfile.ZIP_DEFLATED

def make(*members, comment=b"", extra=b"", stream=False):
    class Pipe(io.RawIOBase):               # what zipfile can't seek in: sizes after the data
        data = b""
        def writable(self): return True
        def write(self, b): self.data += bytes(b); return len(b)
    f = Pipe() if stream else io.BytesIO()
    with zipfile.ZipFile(f, "w") as z:
        for name, data, how in members:
            i = zipfile.ZipInfo(name); i.compress_type = how; i.extra = extra
            z.writestr(i, data)
        z.comment = comment
    return f.data if stream else f.getvalue()

def shift(z, n):
    """The end record's directory offset moved by n, after n bytes were put before it."""
    e = z.rindex(b"PK\5\6")
    return z[:e + 16] + struct.pack("<I", struct.unpack_from("<I", z, e + 16)[0] + n) + z[e + 20:]

ok = make(("a.txt", b"hello" * 50, D), ("d/", b"", S), ("d/b.bin", b"data", S))
hidden = make(("sos.dat", raw, D))
gap = ok.index(b"PK\1\2")
flat = make(("a.txt", b"hello", S))
def edit(z, at, new):
    return z[:at] + new + z[at + len(new):]

gz = gzip.compress(b"x")
entry = hidden[:hidden.index(b"PK\1\2")]     # a whole local entry holding an image
cd = flat.index(b"PK\1\2")
deep = raw
for n in range(5):
    deep = make((f"{n}.dat", deep, D))
# One stored entry whose directory size covers a second entry, unknown to its own header.
inner = b"abcd" + entry
two = edit(make(("a.txt", inner, S)), 14, struct.pack("<3I", zlib.crc32(b"abcd"), 4, 4))
tarred = io.BytesIO()
with tarfile.open(fileobj=tarred, mode="w") as t:
    t.addfile(tarfile.TarInfo("local.cmake"))
bad = {                                     # and what the refusal must say
    "deflated-uf2": (make(("fw.dat", uf2, D)), "fw.dat: holds a UF2"),
    "stream-raw": (make(("x.bin", raw, D), stream=True), "x.bin: holds an RP2350"),
    "name": (make(("sos.uf2", b"x", D)), "named as an image"),
    "local.cmake": (make(("local.cmake", b"x", D)), "per-machine settings"),
    "local.cmake-backslash": (make(("d\\local.cmake", b"x", D)), "per-machine settings"),
    "local.cmake-in-a-zip": (make(("in.zip", make(("local.cmake", b"x", D)), D)),
                             "per-machine settings"),
    "local.cmake-in-a-tar": (make(("in.tar", tarred.getvalue(), D)), "per-machine settings"),
    "nested": (make(("in.zip", hidden, D)), "sos.dat: holds an RP2350"),
    "too-deep": (deep, "nested too deep"),
    "gap-before-directory": (shift(ok[:gap] + entry + ok[gap:], len(entry)),
                             "bytes between its entries and its directory"),
    "front": (hidden + ok, "bytes between its entries, or"),
    "script-in-front": (b"#!/bin/sh\n" + hidden, "bytes between its entries, or"),
    "behind": (ok + b"more", "data past its end"),
    "comment": (make(("a", b"x", S), comment=b"c" * 300), "comment is too long"),
    "marker-in-comment": (make(("a", b"x", S), comment=struct.pack("<I", 0xFFFFDED3)),
                          "holds an RP2350"),
    "extra": (make(("a", b"x", S), extra=struct.pack("<2H", 0x7777, 400) + bytes(400)),
              "are too long"),
    "crc": (flat.replace(b"hello", b"jello", 1), "data is bad"),
    "cut": (ok[:-30], "can account for"),
    "two-names": (ok.replace(b"a.txt", b"b.txt", 1), "two names"),
    "two-sizes": (two, "two headers disagree"),
    "encrypted": (edit(edit(flat, 6, b"\1"), cd + 8, b"\1"), "encrypted"),
    "two-methods": (edit(flat, 8, b"\10"), "two compression methods"),
    "bzip2": (make(("a", b"x" * 99, zipfile.ZIP_BZIP2)), "compression method 12"),
    "end-record-wrong": (b"xxxxPK\5\6" + struct.pack("<4H2IH", 0, 0, 1, 1, 255, 0, 0),
                         "can account for"),
    "directory-with-data": (make(("d/", b"data", S)), "a directory that holds data"),
}
files = {
    "ok-plain": ok, "ok-zeros": ok + bytes(500), "ok-empty": make(),
    "ok-stream": make(("a.txt", b"hello" * 50, D), ("b", b"x", S), stream=True),
    "ok-comment": make(("a", b"x", S), comment=b"a comment"),
    "ok-gz-inside": make(("a.gz", gz, S)),
}
for name, data in files.items():
    open(os.path.join(d, name), "wb").write(data)
for name, (data, why) in bad.items():
    open(os.path.join(d, "bad-" + name), "wb").write(data)
    open(os.path.join(d, "bad-" + name + ".why"), "w").write(why)
PY
for f in "$tmp"/z/*; do
    [[ $f == *.why ]] && continue
    n=${f##*/}; want=1; [[ $n == ok-* ]] && want=0
    for as in x.zip notes.txt; do
        rm -rf "$tmp/c"; mkdir -p "$tmp/c"; cp "$f" "$tmp/c/$as"
        expect "$want" "zip: $n, named $as" "$tmp/c"
        [[ $want == 1 ]] || continue
        said=$(python3 "$check" "$tmp/c" 2>&1)
        if [[ $said != *"$(cat "$f.why")"* ]]; then
            echo "FAIL: zip: $n, named $as: not refused for: $(cat "$f.why")"; echo "  $said"
            failed=$((failed + 1))
        fi
    done
done
inside 0 "a zip of plain files in the source archive passes" tests/data/x.zip "$tmp/z/ok-plain"
inside 1 "a zip holding a UF2 in the source archive is refused" tests/data/x.zip "$tmp/z/bad-deflated-uf2"
inside 1 "a zip holding local.cmake in the source archive is refused" tests/data/x.zip "$tmp/z/bad-local.cmake"
tar -cf "$tmp/lc.tar" -C "$tmp" --transform 's/^local$/local.cmake/' local
inside 1 "a tar holding local.cmake in the source archive is refused" tests/data/x.tar "$tmp/lc.tar"
# The repository's own: what a release's source archive really holds.
expect 0 "the zip test data passes" "$root/tests/data/archives/zip" "$root/tests/fuzz/corpus/unzip"

# A tar is read to its end: a corrupt header that tarfile stops at, and GNU tar skips, with an
# image behind it (#1060 review).
mkdir -p "$tmp/ff"; echo "hello" > "$tmp/ff/a.txt"; cp "$tmp/img.uf2" "$tmp/ff/sos.uf2"
tar -cf "$tmp/ff1.tar" -C "$tmp/ff" a.txt; tar -cf "$tmp/ff2.tar" -C "$tmp/ff" sos.uf2
python3 - "$tmp/ff1.tar" "$tmp/ff2.tar" "$tmp/ff.tar" <<'PY'
import sys
a, b = open(sys.argv[1], "rb").read(), open(sys.argv[2], "rb").read()
first = a[:1024]                                    # a.txt's header and its one data block
open(sys.argv[3], "wb").write(first + b"\xff" * 512 + b)
PY
if ! grep -q 'sos\.uf2' <<<"$(tar -tvf "$tmp/ff.tar" 2>/dev/null || true)"; then
    echo "FAIL: the test's corrupt tar doesn't hide sos.uf2 from tarfile the way it should"
    failed=$((failed + 1))
fi
top "a tar.gz with a 0xFF block before sos.uf2 is refused" build.tar.gz gzip -c "$tmp/ff.tar"
inside 1 "the same tar in the source archive is refused" tests/data/x.tar "$tmp/ff.tar"
head -c 1024 "$tmp/ff1.tar" > "$tmp/junkend.tar"; printf 'junk' >> "$tmp/junkend.tar"
top "a tar with anything but zeros past its last member is refused" x.tar cat "$tmp/junkend.tar"

# Intel HEX by content, and ELF and UF2 magic anywhere in a file (#1060 review).
printf ':020000041000EA\n:10000000D3DEFFFF4201011000000000000000000A\n:00000001FF\n' > "$tmp/fw.hex"
top "Intel HEX named .txt is refused" fw.txt cat "$tmp/fw.hex"
mkdir -p "$tmp/th"; cp "$tmp/fw.hex" "$tmp/th/fw.dat"; tar -cf "$tmp/th.tar" -C "$tmp/th" fw.dat
inside 1 "Intel HEX in a tar under any name is refused" tests/data/th.tar "$tmp/th.tar"
printf ':notes for later\nnothing else\n' > "$tmp/colon.txt"
rm -rf "$tmp/c"; mkdir -p "$tmp/c"; cp "$tmp/colon.txt" "$tmp/c/notes.txt"
expect 0 "a text file starting with a colon passes" "$tmp/c"
top "an ELF's magic past the start of a log is refused" build-release.log \
    sh -c "head -c 100 /dev/zero | tr '\0' x; printf '\177ELF'; head -c 100 /dev/zero"
top "a UF2 after a log's text is refused" build-release.log \
    sh -c "echo 'build: ok'; cat '$tmp/img.uf2'"

# An allowed path only up to its size: an image put there later still fails (#1060 review).
{ printf '\xd3\xde\xff\xff'; head -c 5000 /dev/zero; } > "$tmp/bigseed"
inside 1 "the bootkey seed's path holding 5 KB is refused" tests/fuzz/corpus/bootkey/seed-sealed "$tmp/bigseed"

# The build job's step that keeps only the log (release.yml, id logs), run as the workflow runs
# it: the images deleted, the log checked, nothing to check when the build wrote nothing.
step=$tmp/logs-step.sh
# Plain text, not a YAML library (CI's container has none): the block scalar after the step's
# "run: |", to the first line indented less than its own lines.
python3 - "$root/.github/workflows/release.yml" "$step" <<'PY'
import re, sys
lines = open(sys.argv[1]).read().split("\n")
start = next(i for i, l in enumerate(lines) if re.fullmatch(r" *- id: logs", l))
run = next(i for i in range(start, len(lines)) if re.fullmatch(r" *run: \|", lines[i]))
body, indent = [], None
for l in lines[run + 1:]:
    if l.strip() and indent is None:
        indent = len(l) - len(l.lstrip())
    if l.strip() and len(l) - len(l.lstrip()) < indent:
        break
    body.append(l[indent:] if l.strip() else "")
open(sys.argv[2], "w").write("\n".join(body).rstrip() + "\n")
if "no-image-check.py" not in body[-1] and not any("no-image-check.py" in b for b in body):
    sys.exit("the logs step runs no no-image-check.py")
PY
logstep() {                             # logstep <want> <description>: in $tmp/job, its dist/
    local got
    ln -sfn "$root/tools" "$tmp/job/tools"
    (cd "$tmp/job" && bash -eo pipefail "$step") >"$tmp/out" 2>&1
    got=$?
    if [[ $got == "$1" ]]; then echo "ok: $2"
    else echo "FAIL: $2: exit $got, want $1"; sed 's/^/  /' "$tmp/out"; failed=$((failed + 1)); fi
}
rm -rf "$tmp/job"; mkdir -p "$tmp/job/dist"
cp "$tmp/img.uf2" "$tmp/job/dist/sos-$T-release.uf2"; cp "$raw" "$tmp/job/dist/sos-$T-release.bin"
echo "build: ok" > "$tmp/job/dist/build-release.log"
logstep 0 "the build step keeps only the log"
left=$(find "$tmp/job/dist" -type f -printf '%f ')
if [[ $left != "build-release.log " ]]; then
    echo "FAIL: the build step left $left"
    failed=$((failed + 1))
fi
rm -rf "$tmp/job"; mkdir -p "$tmp/job"
logstep 0 "the build step with no dist/ at all has nothing to check"
rm -rf "$tmp/job"; mkdir -p "$tmp/job/dist"; gzip -c "$raw" > "$tmp/job/dist/build-release.log"
logstep 1 "the build step refuses a log that is a gzipped image"

# Release names (--release): package.sh's, one tag.
rm -f "$rel/$S.tar.gz"; source_tar "$src"; (cd "$rel" && sha256sum -- sos-* > SHA256SUMS)
for n in sos-$T-tools.tar.gz sos-$T-images.zip notes.md sos-$T-minsize.txt sos-v0.1-source.tar.gz; do
    cp "$tmp/plain" "$rel/$n"
    expect 1 "a release file named $n is refused" --release "$rel"
    rm "$rel/$n"
done
cp "$rel/sos-$T-provision.conf.example" "$rel/sos-v0.1.0-rc.8-provision.conf.example"
expect 1 "files of two releases are refused" --release "$rel"
rm "$rel/sos-v0.1.0-rc.8-provision.conf.example"
expect 0 "the release passes again" --release "$rel"

expect 2 "no arguments is a usage error"
expect 2 "--release alone is a usage error" --release
expect 2 "a missing path is a usage error" "$tmp/nothing-here"

exit "$failed"
