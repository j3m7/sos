#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# The card's code that a card job runs on core 1 logs through sd_log() alone (docs/design/
# card-jobs.md §5.4): log_msg() isn't safe from core 1 (main.c), and sd_log() sends core 1's
# lines to the job's sink instead. Checked: the files below, for any call of the log's own
# functions (log_msg(), log_vmsg(), ... : `log_<name>(`) outside sd_log()'s body, comments and
# strings aside.
#
#   tools/lint-sd-log.py [<checkout>]      (`just lint`, ctest lint_sd_log)
#
# Exits 0 when clean, 1 listing the calls.

import os
import re
import sys

root = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(__file__), "..")
os.chdir(root)

# What core 1 runs of the card: the driver's hooks and block paths, the hold, the encryption
# layer, the read-ahead, the bus counters and `sd fault`.
FILES = ["src/files/sdcard.c", "src/files/sdcrypt.c", "src/files/readahead.c",
         "src/files/sdstat.c", "src/files/sdfault.c"]
HELPER = "sd_log"
CALL = re.compile(r"\blog_\w+\s*\(")


def blank(src):
    """src with comments and string and character literals turned to spaces (newlines kept)."""
    out = re.sub(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'',
                 lambda m: re.sub(r"[^\n]", " ", m.group(0)), src, flags=re.S)
    return out


def helper_body(src):
    """(start, end) of sd_log()'s body in src, or None."""
    m = re.search(r"^static\s+void\s+" + HELPER + r"\s*\([^;{]*\)\s*\{", src, re.M)
    if not m:
        return None
    i, depth = m.end(), 1
    while depth and i < len(src):
        depth += {"{": 1, "}": -1}.get(src[i], 0)
        i += 1
    return m.end(), i


bad = []
for f in FILES:
    if not os.path.exists(f):
        continue
    src = blank(open(f, encoding="utf-8", errors="replace").read())
    body = helper_body(src)
    for m in CALL.finditer(src):
        if body and body[0] <= m.start() < body[1]:
            continue
        line = src.count("\n", 0, m.start()) + 1
        bad.append(f"{f}:{line}: {m.group(0).rstrip('( ')}(): use {HELPER}() (card-jobs.md §5.4)")

for b in bad:
    print(b)
sys.exit(1 if bad else 0)
