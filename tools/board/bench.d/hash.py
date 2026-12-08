# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""Hashes: sha256sum, sha1sum and sha512sum of the big file."""

import benchlib

GROUP = "hash"
ORDER = 80
NEEDS_CARD = True
USES_DIR = True
FIGURES = [
    ("hash.sha256", "KB/s", "higher", "`sha256sum` of the big file"),
    ("hash.sha1", "KB/s", "higher", "`sha1sum` of the big file"),
    ("hash.sha512", "KB/s", "higher", "`sha512sum` of the big file"),
]


def run(b):
    d = b.data
    for name in ("sha256", "sha1", "sha512"):
        want = d[f"big_{name}"]
        b.add(f"hash.{name}", b.rate(f"{name}sum {benchlib.DIR}/rand.bin", d["big"],
                                     check=lambda o, want=want: None if want in o
                                     else "wrong hash"))
