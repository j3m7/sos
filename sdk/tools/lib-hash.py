#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""lib-hash.py <library>...: puts a shared library's SHA-256 into its note (sdk/start/lib_note.c), the last step of making one.

It is the hash of the whole file with zeros in its own place. Against damage only: who can change the file can also run this."""
import hashlib
import struct
import sys

HASH_AT, NOTE = 28, 60


def place(file):
    """Where in the file the hash is."""
    if file[:4] != b"\x7fELF" or len(file) < 52:
        sys.exit("not an ELF file")
    at, size, n = struct.unpack_from("<I", file, 28)[0], *struct.unpack_from("<HH", file, 42)
    for i in range(n):
        kind, where, _, _, length = struct.unpack_from("<5I", file, at + i * size)
        if kind == 4 and length == NOTE and file[where + 12:where + 16] == b"SOS\0":
            return where + HASH_AT
    sys.exit("it has no library's note (sdk/start/lib_note.c)")


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    for name in sys.argv[1:]:
        with open(name, "r+b") as f:
            file = bytearray(f.read())
            at = place(file)
            file[at:at + 32] = bytes(32)
            f.seek(at)
            f.write(hashlib.sha256(file).digest())


main()
