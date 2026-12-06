#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# A release never carries the Wi-Fi driver (THIRD_PARTY.md, "cyw43-driver: not in releases").
# The CYW43439 driver and its firmware blob are licensed for use only with Raspberry Pi chips,
# or only for non-commercial use, which may conflict with the GPL. So releases publish only the
# images built without them (offline, pico2); people build Wi-Fi images themselves.
#
#   tools/release/no-wifi-check.py FILE|DIR...
#
# Checks every file given, and every file under a directory given (at any depth), and refuses,
# exit 1 naming each file and why, when:
#   - its name isn't one tools/release/package.sh makes (PUBLISHED below, all of one tag):
#     the offline and pico2 images (.uf2, .bin, .elf, .unsealed.elf), the man and time zone
#     bundles, provision.conf.example, the licenses and tools tarballs, and SHA256SUMS. Any
#     other file, a preset with Wi-Fi (release, release-dev-INSECURE, minsize, headless) or a
#     container or format the content check below doesn't open (.zip, .hex, ...), is refused;
#   - an image holds the driver: its symbol and log names ("cyw43"). An image is a file or
#     member named .uf2, .bin or .elf in any case (x.BIN, x.UF2, and x.bin.gz's content), one
#     that is an ELF or UF2 file whatever its name, and the payload a UF2 carries (#893);
#   - any file holds the blob: its version line ("43439a0-roml") or its NVRAM ("wl0id=").
#     Every marker matches in any case ("CYW43" log lines and macros as well).
#     A UF2 file (by name or content) is checked on the image it carries (its payloads joined),
#     at any depth, so a marker split across two blocks is still found; a .tar.gz, .tgz, .tar
#     or .gz is checked on what it holds, and so on inside it (a tarball in a tarball, a .gz
#     member); a member in another compressed
#     format (.zip, .xz, .bz2, .zst) is refused, as it can't be read. (The tools tarball's
#     sources may name cyw43 in a comment: only images are checked for the name.)
# tools/release/package.sh runs it on what it packaged, and the publish job of
# .github/workflows/release.yml again on exactly the files it uploads. Exits 2 on bad usage.

import gzip
import io
import os
import re
import struct
import sys
import tarfile

PUBLISHED_PRESETS = ("offline", "pico2")
BLOB_MARKERS = (b"43439a0-roml", b"wl0id=")
DRIVER_MARKER = b"cyw43"
IMAGE_EXT = (".uf2", ".bin", ".elf")
TAG = r"v[0-9]+\.[0-9]+\.[0-9]+(?:-rc\.[0-9]+)?"
PUBLISHED = re.compile(
    r"SHA256SUMS|sos-(?P<tag>" + TAG + r")-(?:"
    r"(?:" + "|".join(PUBLISHED_PRESETS) + r")\.(?:uf2|bin|elf|unsealed\.elf)"
    r"|man\.tar\.gz|tz\.bundle\.gz|provision\.conf\.example|licenses\.tar\.gz|tools\.tar\.gz)")
UNREADABLE = (".zip", ".xz", ".bz2", ".zst", ".7z", ".lz", ".lzma", ".z")
MAX_DEPTH = 4
UF2_MAGIC = (0x0A324655, 0x9E5D5157)


def uf2_payload(data):
    """The image a UF2 file carries: each 512-byte block's payload, in file order."""
    if not data or len(data) % 512:
        return None
    out = io.BytesIO()
    for off in range(0, len(data), 512):
        m0, m1, _flags, _addr, size = struct.unpack_from("<5I", data, off)
        if (m0, m1) != UF2_MAGIC or size > 476:
            return None
        out.write(data[off + 32:off + 32 + size])
    return out.getvalue()


def is_uf2(data):
    """Whether data starts like a UF2 file (its first block's two magic words)."""
    return len(data) >= 512 and struct.unpack_from("<2I", data) == UF2_MAGIC


def contents(path, data, depth=0, image=False):
    """The byte strings to search in a file, each with whether it is an image (to search for
    the driver's name too): the file itself, plus what it wraps, and what that wraps in turn;
    None for a reason it can't be read. image: what holds it is an image (a .gz of one)."""
    low = path.lower()
    image = image or low.endswith(IMAGE_EXT) or data[:4] == b"\x7fELF" or is_uf2(data)
    yield path, data, image
    if depth > MAX_DEPTH:
        yield path + " (nested too deep to check)", None, image
    elif low.endswith(".uf2") or is_uf2(data):
        payload = uf2_payload(data)
        if payload is None:
            yield path + " (not a UF2 file)", None, image
        else:
            yield path + " (UF2 payload)", payload, True
    elif low.endswith((".tar.gz", ".tgz", ".tar")):
        try:
            with tarfile.open(fileobj=io.BytesIO(data), mode="r:*") as tar:
                for m in tar:
                    if m.isfile():
                        f = tar.extractfile(m)
                        yield from contents(f"{path}:{m.name}", f.read() if f else b"",
                                            depth + 1)
        except (tarfile.TarError, OSError, EOFError) as e:
            yield f"{path} (not a readable tarball: {e})", None, image
    elif low.endswith(".gz"):
        try:
            yield from contents(path[:-3], gzip.decompress(data), depth + 1, image)
        except (OSError, EOFError) as e:
            yield f"{path} (not a readable .gz: {e})", None, image
    elif depth > 0 and low.endswith(UNREADABLE):
        yield path + " (a compressed member this check can't read)", None, image


def check(path, tags):
    """The reasons a file can't be released; empty when it can. Adds the tag in its name to
    tags."""
    why = []
    name = os.path.basename(path)
    m = PUBLISHED.fullmatch(name)
    if not m:
        why.append("not a file a release publishes (sos-<tag>-offline/pico2 images, the bundles, "
                   "provision.conf.example, the licenses and tools tarballs, SHA256SUMS)")
    elif m.group("tag"):
        tags.add(m.group("tag"))
    with open(path, "rb") as f:
        data = f.read()
    for where, blob, image in contents(path, data):
        if blob is None:
            why.append(where)
            continue
        low = blob.lower()
        markers = BLOB_MARKERS + ((DRIVER_MARKER,) if image else ())
        for marker in markers:
            if marker in low:
                inside = "" if where == path else where[len(path):].lstrip(":") + ": "
                why.append(f"{inside}holds {marker.decode()!r}: the Wi-Fi driver or its blob")
    return why


def main(args):
    if not args:
        sys.stderr.write("usage: tools/release/no-wifi-check.py FILE|DIR...\n")
        return 2
    files = []
    for a in args:
        if os.path.isdir(a):
            for d, _, names in os.walk(a):
                files += [os.path.join(d, n) for n in sorted(names)]
        elif os.path.isfile(a):
            files.append(a)
        else:
            sys.stderr.write(f"no-wifi-check: {a}: no such file or directory\n")
            return 2
    if not files:
        sys.stderr.write("no-wifi-check: no files to check\n")
        return 2
    bad = 0
    tags = set()
    for f in sorted(files):
        for why in check(f, tags):
            print(f"no-wifi-check: REFUSED {f}: {why}")
            bad += 1
    if len(tags) > 1:
        print(f"no-wifi-check: REFUSED: files of more than one release: {', '.join(sorted(tags))}")
        bad += 1
    if bad:
        print(f"no-wifi-check: {bad} problem(s): a release carries no Wi-Fi driver (THIRD_PARTY.md)")
        return 1
    print(f"no-wifi-check: ok: {len(files)} files, none with the Wi-Fi driver")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
