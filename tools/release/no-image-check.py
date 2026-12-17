#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# No firmware image leaves the release workflow (docs/design/build-targets.md §6 and §7 phase 2,
# THIRD_PARTY.md): every SOS image links the Wi-Fi driver, whose licenses a release doesn't take
# on until the Pico SDK carries cyw43-driver v2.0.0. Not in a release, and not in a workflow
# artifact either: on this public repository any signed-in user can download those.
#
#   tools/release/no-image-check.py [--release] FILE|DIR...
#
# Checks every file given, and every file under a directory given (at any depth), and refuses,
# exit 1 naming each file and why, when:
#   - it is an image by name: .uf2, .bin, .elf, .hex or .dfu, in any case (x.BIN, x.unsealed.elf,
#     x.bin.gz). A member of an archive named .bin is judged by content only: the source archive
#     holds test data named .bin;
#   - it is an image by content, whatever its name: it holds an ELF's or a UF2 block's magic
#     number anywhere, or an RP2350 image's block marker (the bootrom starts only an image with
#     one, so it finds a raw .bin), or it is Intel HEX (every line a ":" record);
#   - it is an archive or compressed file that can't be opened, by its magic number or its name:
#     gzip and tar are opened, and so on inside them, to MAX_DEPTH; zip, xz, zstd, bzip2, 7z and
#     the like are refused at any depth, the top included. A tar is read to its end, and refused
#     if anything but zeros follows the last member tarfile reads (a corrupt header GNU tar
#     would skip, with members behind it);
#   - any file holds the Wi-Fi firmware blob: its version line or its NVRAM;
#   - anything is named local.cmake: the git-ignored per-machine settings, with a Wi-Fi password.
# The content rules apply to what isn't an archive: an archive is judged by its members.
# ALLOWED below lists, by exact path inside the source archive, the members that are refused by
# the rules above and aren't images, each for one reason and up to a size; nothing else is let
# through.
#
# With --release, the files must also be the ones tools/release/package.sh makes (PUBLISHED
# below), all of one tag. Without it (the workflow's logs and the deps job's files), any name
# passes the name check for a release file, and the rest applies.
# package.sh runs it with --release on what it packaged, the publish job of
# .github/workflows/release.yml again on exactly the files it uploads, and every job on what it
# uploads as an artifact, before uploading. Exits 2 on bad usage.

import gzip
import io
import os
import re
import struct
import sys
import tarfile
import zlib

# Built from two halves, so that this file and its test don't hold the markers themselves.
BLOB_MARKERS = (b"43439a0" + b"-roml", b"wl0" + b"id=")
IMAGE_EXT = (".uf2", ".bin", ".elf", ".hex", ".dfu")
MEMBER_BY_CONTENT = (".bin",)
UF2_MAGIC = struct.pack("<2I", 0x0A324655, 0x9E5D5157)          # a UF2 block's first 8 bytes
PICOBIN_MARKER = struct.pack("<I", 0xFFFFDED3)      # PICOBIN_BLOCK_MARKER_START
SECRETS = ("local.cmake",)
TAG = r"v[0-9]+\.[0-9]+\.[0-9]+(?:-rc\.[0-9]+)?"
PUBLISHED = re.compile(
    r"SHA256SUMS|sos-(?P<tag>" + TAG + r")-(?:"
    r"source\.tar\.gz|licenses\.tar\.gz|man\.tar\.gz|tz\.bundle\.gz|provision\.conf\.example)")
# Inside sos-<tag>-source/: members the rules refuse that aren't images, each for one reason and
# up to a size (about twice today's), so an image put at one of these paths later still fails.
# Exact paths only.
ALLOWED = {
    # The bootkey fuzzer's seeds: an image's first blocks, as the fuzzer parses them (#547).
    "tests/fuzz/corpus/bootkey/seed-unsigned": ("picobin block marker", 1024),
    "tests/fuzz/corpus/bootkey/seed-signed": ("picobin block marker", 1024),
    "tests/fuzz/corpus/bootkey/seed-sealed": ("picobin block marker", 1024),
    # A certificate's subject key identifier written out in hex digits.
    "lib/wolfssl/certs/test/client-ecc-cert-ski.hex": ("image name", 1024),
    # The archive tests' deliberately broken inputs, refused as unreadable: the content rules
    # still ran on their bytes as they are.
    **{f"tests/data/archives/{n}": ("unreadable", 32768) for n in (
        "badcrc.gz", "baddata.gz", "badlen.gz", "badmember.gz", "junk.gz", "notgz.gz",
        "truncated-half.gz", "truncated.gz", "zerosjunk.gz", "tar/cut.tar", "tar/cut.tgz",
        "tar/badsum.tar",
        # An entry whose date field isn't a number (#1330): SOS's tar reads it, tarfile doesn't.
        "tar/nodate.tar")},
}
SOURCE_ROOT = re.compile(r"sos-" + TAG + r"-source/")
UNREADABLE = (".zip", ".xz", ".bz2", ".zst", ".7z", ".lz", ".lzma", ".z", ".lz4", ".rar",
              ".txz", ".tbz", ".tbz2", ".tzst", ".jar", ".cpio")
# Magic numbers of the compressed and archive formats the check doesn't open.
UNREADABLE_MAGIC = ((b"PK\x03\x04", "zip"), (b"PK\x05\x06", "zip"), (b"\xfd7zXZ\x00", "xz"),
                    (b"\x28\xb5\x2f\xfd", "zstd"), (b"BZh", "bzip2"),
                    (b"7z\xbc\xaf\x27\x1c", "7z"), (b"\x04\x22\x4d\x18", "lz4"),
                    (b"\x5d\x00\x00", "lzma"), (b"Rar!", "rar"), (b"070707", "cpio"),
                    (b"070701", "cpio"), (b"\x1f\x9d", "compress"))
GZIP_MAGIC = b"\x1f\x8b"
ELF_MAGIC = b"\x7fELF"
HEX_RECORD = re.compile(rb"^:[0-9A-Fa-f]{10,}\r?$")
MAX_DEPTH = 4


def allowed(member, why, size):
    """Whether an archive member is in ALLOWED for this reason and size. member: its path in the
    archive (sos-<tag>-source/...)."""
    m = SOURCE_ROOT.match(member or "")
    if not m or member[m.end():] not in ALLOWED:
        return False
    reason, most = ALLOWED[member[m.end():]]
    return reason == why and size <= most


def is_tar(data, low):
    """Whether to open data as a tar: the ustar magic, or a tar's name."""
    return data[257:262] == b"ustar" or low.endswith(".tar")


def is_intel_hex(data):
    """Whether data is Intel HEX: every line that isn't empty a ":" record."""
    if data[:1] != b":":
        return False
    lines = [line for line in data.split(b"\n") if line.strip()]
    return all(HEX_RECORD.match(line) for line in lines)


def problems(name, member, data, depth=0):
    """The reasons a file (depth 0) or an archive member can't go out. name: what to call it;
    member: its path inside the archive it came from, or None at depth 0."""
    why = []
    low = os.path.basename(member if member is not None else name).lower()
    base = low[:-3] if low.endswith(".gz") else low

    def refuse(reason, kind):
        if member is None or not allowed(member, kind, len(data)):
            why.append(reason)

    if low in SECRETS:
        refuse("the per-machine settings (git-ignored, with the Wi-Fi password)", "secret")
    if base.endswith(IMAGE_EXT) and not (member is not None and base.endswith(MEMBER_BY_CONTENT)):
        refuse("named as an image", "image name")

    unreadable = next((what for magic, what in UNREADABLE_MAGIC if data.startswith(magic)), None)
    if unreadable is None and low.endswith(UNREADABLE):
        unreadable = "a compressed or archive format by its name"
    if depth >= MAX_DEPTH and (data[:2] == GZIP_MAGIC or is_tar(data, low)):
        why.append("nested too deep to check")
        return why
    if unreadable:
        refuse(f"a {unreadable} file: a format this check can't open", "unreadable")
    elif data[:2] == GZIP_MAGIC or low.endswith((".gz", ".tgz")):
        try:
            inner = gzip.decompress(data)
        except (OSError, EOFError, zlib.error) as e:
            refuse(f"not a readable .gz: {e}", "unreadable")
        else:
            if low.endswith(".tgz"):
                inner_low = low[:-4] + ".tar"
            elif low.endswith(".gz"):
                inner_low = low[:-3]
            else:
                inner_low = low + " (gunzipped)"
            inner_member = None if member is None else member[:-len(low)] + inner_low
            # The name rule already ran on x.bin.gz; this checks what it holds.
            for w in problems(os.path.join(os.path.dirname(name), inner_low), inner_member,
                              inner, depth + 1):
                if w != "named as an image":
                    why.append(f"(unpacked) {w}")
        return why
    elif is_tar(data, low):
        try:
            with tarfile.open(fileobj=io.BytesIO(data), mode="r:") as tar:
                for m in tar:
                    # Only a regular file holds data: a link, a device or a FIFO has none.
                    if not m.isfile():
                        continue
                    path = m.name if member is None else f"{member}:{m.name}"
                    f = tar.extractfile(m)
                    sub = f.read() if f else b""
                    why += [f"{m.name}: {w}" for w in problems(name, path, sub, depth + 1)]
                end = tar.offset
        except (tarfile.TarError, OSError, EOFError, zlib.error) as e:
            refuse(f"not a readable tarball: {e}", "unreadable")
        else:
            # tarfile stops at a header it can't read; GNU tar skips it and goes on. Past the
            # last member read there may be only the end's zero blocks.
            if data[end:].strip(b"\0"):
                refuse("data past the end tarfile reads (a corrupt header, members behind it)",
                       "unreadable")
            return why

    if ELF_MAGIC in data:
        refuse("holds an ELF file's magic number", "elf")
    if UF2_MAGIC in data:
        refuse("holds a UF2 block's magic number", "uf2")
    if PICOBIN_MARKER in data:
        refuse("holds an RP2350 image's block marker", "picobin block marker")
    if is_intel_hex(data):
        refuse("Intel HEX", "intel hex")
    lowdata = data.lower()
    for marker in BLOB_MARKERS:
        if marker in lowdata:
            refuse(f"holds {marker.decode()!r}: the Wi-Fi firmware blob", "blob")
    return why


def main(args):
    release = False
    if args and args[0] == "--release":
        release, args = True, args[1:]
    if not args:
        sys.stderr.write("usage: tools/release/no-image-check.py [--release] FILE|DIR...\n")
        return 2
    files = []
    for a in args:
        if os.path.isdir(a):
            for d, _, names in os.walk(a):
                files += [os.path.join(d, n) for n in sorted(names)]
        elif os.path.isfile(a):
            files.append(a)
        else:
            sys.stderr.write(f"no-image-check: {a}: no such file or directory\n")
            return 2
    if not files:
        sys.stderr.write("no-image-check: no files to check\n")
        return 2
    bad = 0
    tags = set()
    for path in sorted(files):
        why = []
        if release:
            m = PUBLISHED.fullmatch(os.path.basename(path))
            if not m:
                why.append("not a file a release publishes (sos-<tag>-source.tar.gz, the licenses, "
                           "man and tz archives, provision.conf.example, SHA256SUMS)")
            elif m.group("tag"):
                tags.add(m.group("tag"))
        with open(path, "rb") as f:
            why += problems(path, None, f.read())
        for w in why:
            print(f"no-image-check: REFUSED {path}: {w}")
            bad += 1
    if len(tags) > 1:
        print(f"no-image-check: REFUSED: files of more than one release: {', '.join(sorted(tags))}")
        bad += 1
    if bad:
        print(f"no-image-check: {bad} problem(s): no firmware image leaves the release workflow "
              "(THIRD_PARTY.md)")
        return 1
    print(f"no-image-check: ok: {len(files)} files, no image")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
