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
#   tools/release/no-image-check.py --tree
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
#     gzip, tar and zip are opened, and so on inside them, to MAX_DEPTH; xz, zstd, bzip2, 7z and
#     the like are refused at any depth, the top included. A tar is read to its end, and refused
#     if anything but zeros follows the last member tarfile reads (a corrupt header GNU tar
#     would skip, with members behind it). A zip is opened only when every byte of it is
#     accounted for (zip_members() below), else refused;
#   - any file holds the Wi-Fi firmware blob: its version line or its NVRAM;
#   - anything is named local.cmake: the git-ignored per-machine settings, with a Wi-Fi password.
# The content rules apply to what isn't an archive: an archive is judged by its members, and a zip
# by its own bytes too (comments and extra fields are no member's).
# ALLOWED below lists, by exact path inside the source archive, the members that are refused by
# the rules above and aren't images, each for one reason and up to a size, and TEST_PROGRAMS the
# small ELF programs that tests read, each with its SHA-256; nothing else is let through.
#
# --tree: this checkout's files as the source archive would hold them, the submodules left out. `just
# lint` runs it, so that a pull request that adds such a file fails, not the next release.
#
# With --release, the files must also be the ones tools/release/package.sh makes (PUBLISHED
# below), all of one tag. Without it (the workflow's logs and the deps job's files), any name
# passes the name check for a release file, and the rest applies.
# package.sh runs it with --release on what it packaged, the publish job of
# .github/workflows/release.yml again on exactly the files it uploads, and every job on what it
# uploads as an artifact, before uploading. Exits 2 on bad usage.

import gzip
import hashlib
import io
import os
import re
import struct
import subprocess
import sys
import tarfile
import zipfile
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
# Programs and shared libraries for SOS's native runner, which the tests and the fuzzers of its loader read: they are
# ELF files, and hold no firmware. Only the very bytes: one that is made anew needs its new sum here
# (sha256sum), and a look at what it is.
TEST_PROGRAMS = {
    "tests/data/native/args.elf":
        "72e7a344637e67d54c13d430b9e1097374413b797af289623cc96d9a9ed3f654",
    "tests/data/native/gcc-two.elf":
        "49ce7ecadc8fe8181e481b95296ac7b8560f03b51daa535d40778ae66119f2e2",
    "tests/data/native/hello.elf":
        "72184475f3848ef988ca6419ad109e55253bb630737542091f3d565222c74f39",
    "tests/data/native/libs/lib_calls":
        "290959c057113e6611d79fa869cf1f939fb67cb94d700b430395214e05a46363",
    "tests/data/native/libs/lib_run_data":
        "3e52105317dff37a27ada23296624cfa258f2bf46785bd49cbf5689dd6c44044",
    "tests/data/native/libs/lib_write_code":
        "62720acf5d1a6ce0f1e01b8317d46f070760ed29fbfd295c2c504db417289e46",
    "tests/data/native/libs/lib_write_constant":
        "25e5c9b4dc9663575b0a38ec6ba157f6ed1e5cfa46ea02617df86b6d7fccc1c0",
    "tests/data/native/libs/libone.so.1":
        "fdc52816988ed9ca154fd4a774e3039dc014982adf72fd1c76225f28fd1717f6",
    "tests/data/native/libs/libtwo.so.1":
        "1dac310d41e22b8a674317d9f2fb1f69f49addbc88d389c46a961d82ea32c872",
    "tests/data/native/libs/use":
        "c30f74cdeb45957dbfb61567f91480595338ae79658e0269a5be2ddf84a3273b",
    "tests/data/native/tables-two.elf":
        "964e34d694d57f1582b1969315f112ea6fd6e0b69dcbed2fd14720213715a38e",
    "tests/data/native/tables.elf":
        "49029d90a5984d493ce2f811727ae11c2e5d7176295b0ffc21980f5cb5dc6609",
    "tests/fuzz/corpus/native_elf/args.elf":
        "72e7a344637e67d54c13d430b9e1097374413b797af289623cc96d9a9ed3f654",
    "tests/fuzz/corpus/native_elf/gcc-two":
        "49ce7ecadc8fe8181e481b95296ac7b8560f03b51daa535d40778ae66119f2e2",
    "tests/fuzz/corpus/native_elf/hello-two":
        "38193751c4b7a9a325c0a0f0f43205759128cec6bcad5373a3ac8a1f71b771d1",
    "tests/fuzz/corpus/native_elf/hello.elf":
        "72184475f3848ef988ca6419ad109e55253bb630737542091f3d565222c74f39",
    "tests/fuzz/corpus/native_elf/tables-two":
        "964e34d694d57f1582b1969315f112ea6fd6e0b69dcbed2fd14720213715a38e",
    "tests/fuzz/corpus/native_elf/tables.elf":
        "49029d90a5984d493ce2f811727ae11c2e5d7176295b0ffc21980f5cb5dc6609",
    "tests/fuzz/corpus/native_elf/two-with-23":
        "fd2f6bcca6be0565d4847ef39a8eca1092297d235276cdb9b6af4410380219d2",
    "tests/fuzz/corpus/native_lib/use":
        "01878db6a303efae0554bf3226a7a1d94506a31424ca903a3a22e91c0300f102",
}
SOURCE_ROOT = re.compile(r"sos-" + TAG + r"-source/")
UNREADABLE = (".xz", ".bz2", ".zst", ".7z", ".lz", ".lzma", ".z", ".lz4", ".rar",
              ".txz", ".tbz", ".tbz2", ".tzst", ".jar", ".cpio")
# Magic numbers of the compressed and archive formats the check doesn't open.
UNREADABLE_MAGIC = ((b"\xfd7zXZ\x00", "xz"),
                    (b"\x28\xb5\x2f\xfd", "zstd"), (b"BZh", "bzip2"),
                    (b"7z\xbc\xaf\x27\x1c", "7z"), (b"\x04\x22\x4d\x18", "lz4"),
                    (b"\x5d\x00\x00", "lzma"), (b"Rar!", "rar"), (b"070707", "cpio"),
                    (b"070701", "cpio"), (b"\x1f\x9d", "compress"))
GZIP_MAGIC = b"\x1f\x8b"
ZIP_MAGIC = (b"PK\x03\x04", b"PK\x05\x06")      # an entry first, or an empty archive
ZIP_UNPACKED_MAX = 256 << 20    # bytes a zip may hold unpacked
ZIP_ASIDE_MAX = 256             # bytes of comment, or of one entry's extra fields and comment
ELF_MAGIC = b"\x7fELF"
HEX_RECORD = re.compile(rb"^:[0-9A-Fa-f]{10,}\r?$")
MAX_DEPTH = 4


def allowed(member, why, data):
    """Whether an archive member is in ALLOWED for this reason and size, or one of TEST_PROGRAMS,
    which may be ELF files. member: its path in the archive (sos-<tag>-source/...)."""
    m = SOURCE_ROOT.match(member or "")
    path = member[m.end():] if m else None
    if path in TEST_PROGRAMS:
        return why in ("image name", "elf") and hashlib.sha256(data).hexdigest() == TEST_PROGRAMS[path]
    if path not in ALLOWED:
        return False
    reason, most = ALLOWED[path]
    return reason == why and len(data) <= most


def is_tar(data, low):
    """Whether to open data as a tar: the ustar magic, or a tar's name."""
    return data[257:262] == b"ustar" or low.endswith(".tar")


def is_zip(data, low):
    """Whether to open data as a zip: how one starts, its name, or an end record where an unzip
    looks for one (a zip behind other bytes, which zip_members() then refuses)."""
    if data[:4] in ZIP_MAGIC or low.endswith(".zip"):
        return True
    try:
        return not is_tar(data, low) and zipfile.is_zipfile(io.BytesIO(data))
    except ValueError:                      # an end record that points before the file
        return True


def zip_members(data):
    """The files of a zip as [(name, bytes)]. Raises zipfile.BadZipFile unless the entries fill it
    from its first byte to its directory, the directory ends at the end record, and only zeros
    follow that: bytes no entry holds could be an image an unzip still finds."""
    def need(ok, what):
        if not ok:
            raise zipfile.BadZipFile(what)

    with zipfile.ZipFile(io.BytesIO(data)) as z:
        infos, start = z.infolist(), z.start_dir
    at, names = start, []
    for i in infos:                         # the directory, by its own lengths
        need(data[at:at + 4] == b"PK\x01\x02", "its directory has something else in it")
        n, extra, comment = struct.unpack_from("<3H", data, at + 28)
        need(extra + comment <= ZIP_ASIDE_MAX, "an entry's extra fields or comment are too long")
        names.append(data[at + 46:at + 46 + n])
        at += 46 + n + extra + comment
    need(data[at:at + 4] == b"PK\x05\x06" and len(data) >= at + 22,
         "no end record after its directory")
    comment = struct.unpack_from("<H", data, at + 20)[0]
    need(comment <= ZIP_ASIDE_MAX, "its comment is too long")
    need(not data[at + 22 + comment:].strip(b"\0"), "data past its end")

    need(sum(i.file_size for i in infos) <= ZIP_UNPACKED_MAX, "too large unpacked to check")
    members, at = [], 0
    for i, raw in sorted(zip(infos, names), key=lambda e: e[0].header_offset):
        need(i.header_offset == at, "bytes between its entries, or entries that overlap")
        need(data[at:at + 4] == b"PK\x03\x04" and at + 30 <= start, "an entry without its header")
        flags, method = struct.unpack_from("<2H", data, at + 6)
        n, extra = struct.unpack_from("<2H", data, at + 26)
        need(data[at + 30:at + 30 + n] == raw, "an entry with two names")
        need(extra <= ZIP_ASIDE_MAX, "an entry's extra fields are too long")
        need(not (flags | i.flag_bits) & 1, "an encrypted entry")
        need(method == i.compress_type, "an entry with two compression methods")
        # A reader of a stream goes by this header alone. Zeros: the figures follow the data.
        figures = struct.unpack_from("<3I", data, at + 14)
        need(figures == (i.CRC, i.compress_size, i.file_size) or (flags & 8 and not any(figures)),
             "an entry whose two headers disagree")
        at += 30 + n + extra
        body = data[at:at + i.compress_size]
        at += i.compress_size
        need(at <= start, "an entry that runs into its directory")
        if method == zipfile.ZIP_DEFLATED:
            d = zlib.decompressobj(-15)
            out = d.decompress(body, i.file_size + 1)
            need(d.eof and not d.unused_data, "an entry whose data and size disagree")
        else:
            need(method == zipfile.ZIP_STORED, f"compression method {method}")
            out = body
        need(len(out) == i.file_size and zlib.crc32(out) == i.CRC, "an entry whose data is bad")
        if flags & 8:                       # the sizes again, after the data
            sizes = struct.pack("<3I", i.CRC, i.compress_size, i.file_size)
            for tail in (b"PK\x07\x08" + sizes, sizes):
                if data[at:at + len(tail)] == tail:
                    at += len(tail)
                    break
            else:
                need(False, "an entry without the sizes after its data")
        need(not i.is_dir() or not out, "a directory that holds data")
        if not i.is_dir():
            members.append((i.filename, out))
    need(at == start, "bytes between its entries and its directory")
    return members


def is_intel_hex(data):
    """Whether data is Intel HEX: every line that isn't empty a ":" record."""
    if data[:1] != b":":
        return False
    lines = [line for line in data.split(b"\n") if line.strip()]
    return all(HEX_RECORD.match(line) for line in lines)


def problems(name, member, data, depth=0, own=None):
    """The reasons a file (depth 0) or an archive member can't go out. name: what to call it;
    member: its path inside the archive it came from, or None at depth 0; own: its name in the
    innermost archive, which the name rules go by (`member` joins them with a ":")."""
    why = []
    low = re.split(r"[/\\]", own if own is not None else name)[-1].lower()
    base = low[:-3] if low.endswith(".gz") else low

    def refuse(reason, kind):
        if member is None or not allowed(member, kind, data):
            why.append(reason)

    if low in SECRETS:
        refuse("the per-machine settings (git-ignored, with the Wi-Fi password)", "secret")
    if base.endswith(IMAGE_EXT) and not (member is not None and base.endswith(MEMBER_BY_CONTENT)):
        refuse("named as an image", "image name")

    unreadable = next((what for magic, what in UNREADABLE_MAGIC if data.startswith(magic)), None)
    if unreadable is None and low.endswith(UNREADABLE):
        unreadable = "a compressed or archive format by its name"
    if depth >= MAX_DEPTH and (data[:2] == GZIP_MAGIC or is_tar(data, low) or is_zip(data, low)):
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
                              inner, depth + 1, inner_low):
                if w != "named as an image":
                    why.append(f"(unpacked) {w}")
        return why
    elif is_zip(data, low):
        try:
            for inner_name, sub in zip_members(data):
                path = inner_name if member is None else f"{member}:{inner_name}"
                why += [f"{inner_name}: {w}"
                        for w in problems(name, path, sub, depth + 1, inner_name)]
        except (zipfile.BadZipFile, ValueError, struct.error, zlib.error, EOFError,
                NotImplementedError) as e:
            refuse(f"not a zip this check can account for: {e}", "unreadable")
        # On to the content rules: they see what is in no member.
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
                    why += [f"{m.name}: {w}"
                            for w in problems(name, path, sub, depth + 1, m.name)]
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


def check_tree():
    """This checkout's tracked files, by the rules for members of the source archive."""
    top = subprocess.run(["git", "rev-parse", "--show-toplevel"], check=True, capture_output=True,
                         text=True).stdout.rstrip("\n")
    names = subprocess.run(["git", "-C", top, "ls-files", "-z"], check=True,
                           capture_output=True).stdout.split(b"\0")
    files = bad = 0
    for name in (os.fsdecode(n) for n in names if n):
        path = os.path.join(top, name)
        if os.path.islink(path) or not os.path.isfile(path):    # a submodule, or deleted here
            continue
        files += 1
        with open(path, "rb") as f:
            data = f.read()
        for w in problems(name, f"sos-v0.0.0-source/{name}", data, 1, name):
            print(f"no-image-check: REFUSED {name}: {w}")
            bad += 1
    if bad:
        print(f"no-image-check: {bad} problem(s): a release would be refused over these. Test data that isn't "
              "firmware: tools/release/no-image-check.py, ALLOWED and TEST_PROGRAMS")
        return 1
    if not files:
        print("no-image-check: no tracked files")
        return 1
    print(f"no-image-check: ok: {files} files of this checkout, no image")
    return 0


def main(args):
    if args == ["--tree"]:
        return check_tree()
    release = False
    if args and args[0] == "--release":
        release, args = True, args[1:]
    if not args:
        sys.stderr.write("usage: tools/release/no-image-check.py [--release] FILE|DIR... | --tree\n")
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
