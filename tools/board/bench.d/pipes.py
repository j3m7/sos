# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""Pipes: cat and grep of the text file into wc."""

import benchlib

GROUP = "pipes"
ORDER = 90
NEEDS_CARD = True
USES_DIR = True
FIGURES = [
    ("pipes.cat", "KB/s", "higher", "`cat` of the text file into `wc`"),
    ("pipes.grep", "KB/s", "higher", "`grep` of the text file into `wc`"),
]


def lines(want):
    def check(out):
        got = benchlib.wc_lines(out)
        return None if got == want else f"{got} lines, not {want}"
    return check


def run(b):
    d, text = b.data, f"{benchlib.DIR}/text.txt"
    b.add("pipes.cat", b.rate(f"cat {text} | wc", d["text"], check=lines(d["text_lines"])))
    b.add("pipes.grep", b.rate(f"grep needle {text} | wc", d["text"],
                               check=lines(d["text_hits"])))
