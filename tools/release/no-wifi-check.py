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
#   - it is an image (.uf2, .bin, .elf) whose name isn't sos-<tag>-<preset>[.unsealed].<ext>
#     for a published preset: release, release-dev-INSECURE, minsize and headless have Wi-Fi;
#   - an image (.uf2, .bin, .elf) holds the driver: its symbol and log names ("cyw43");
#   - any file holds the blob: its version line ("43439a0-roml") or its NVRAM ("wl0id=").
#     Every marker matches in any case ("CYW43" log lines and macros as well).
#     A .uf2 is checked on the image it carries (its payloads joined), so a marker split across
#     two blocks is still found; a .tar.gz is checked on its unpacked members. (The tools
#     tarball's sources may name cyw43 in a comment: only images are checked for the name.)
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


def contents(path, data):
    """The byte strings to search in a file: the file itself, plus what it wraps."""
    yield path, data
    if path.endswith(".uf2"):
        payload = uf2_payload(data)
        if payload is None:
            yield path + " (not a UF2 file)", None
        else:
            yield path + " (UF2 payload)", payload
    elif path.endswith(".tar.gz") or path.endswith(".tgz"):
        with tarfile.open(fileobj=io.BytesIO(data), mode="r:gz") as tar:
            for m in tar:
                if m.isfile():
                    f = tar.extractfile(m)
                    yield f"{path}:{m.name}", f.read() if f else b""
    elif path.endswith(".gz"):
        yield path + " (gunzipped)", gzip.decompress(data)


def check(path):
    """The reasons a file can't be released; empty when it can."""
    why = []
    name = os.path.basename(path)
    if name.endswith(IMAGE_EXT):
        stem = re.sub(r"(\.unsealed)?\.(uf2|bin|elf)$", "", name)
        if not any(stem.endswith("-" + p) for p in PUBLISHED_PRESETS):
            why.append(f"not an image of a published preset ({', '.join(PUBLISHED_PRESETS)})")
    with open(path, "rb") as f:
        data = f.read()
    for where, blob in contents(path, data):
        if blob is None:
            why.append(where)
            continue
        low = blob.lower()
        markers = BLOB_MARKERS + ((DRIVER_MARKER,) if path.endswith(IMAGE_EXT) else ())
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
    for f in sorted(files):
        for why in check(f):
            print(f"no-wifi-check: REFUSED {f}: {why}")
            bad += 1
    if bad:
        print(f"no-wifi-check: {bad} problem(s): a release carries no Wi-Fi driver (THIRD_PARTY.md)")
        return 1
    print(f"no-wifi-check: ok: {len(files)} files, none with the Wi-Fi driver")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
