#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# The card's code that a card job runs on core 1 logs through sd_log() alone (docs/design/
# card-jobs.md §5.4): log_msg() isn't safe from core 1 (main.c), and sd_log() sends core 1's
# lines to the job's sink instead. Checked, in the files below (comments, strings and character
# literals aside):
#
#   - any mention of the log's own functions (log_msg, log_vmsg, log_vmsg_prefixed, ...), called
#     or not, so a macro or a function pointer that names one counts too;
#   - any call of stdio's output (printf, fprintf, puts, putc, fwrite, stdio_*, ...), as unsafe
#     there.
#
# The one exception is the log_vmsg() call inside sd_log()'s body in sdcard.c, its core 0 branch.
# A file in the list that is missing fails the check, so a rename can't empty it unseen. It is a
# check of the text: a checked file that calls another module which logs isn't followed there.
#
#   tools/lint-sd-log.py [<checkout>]      (`just lint`, ctest lint_sd_log)
#
# Exits 0 when clean, 1 listing what it found.

import os
import re
import sys

root = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(__file__), "..")
os.chdir(root)

# What core 1 runs of the card: the driver's hooks and block paths, the hold, the encryption
# layer, the read-ahead, the bus counters, `sd fault`, and the jobs of `sd scan` and `sd probe`. (card_job.c's core 1
# part, the rings, logs nothing; its core 0 part calls log_msg() and isn't listed.)
FILES = ["src/files/sdcard.c", "src/files/sdcrypt.c", "src/files/readahead.c",
         "src/files/sdstat.c", "src/files/sdfail.c", "src/files/sdfault.c", "src/files/scan.c",
         "src/files/sd_scan.c", "src/files/probe.c", "src/files/sd_probe.c"]
HELPER_FILE, HELPER, ALLOWED = "src/files/sdcard.c", "sd_log", "log_vmsg"
LOG = re.compile(r"\blog_(?:msg|vmsg\w*)\b")
STDIO = re.compile(r"\b(?:f?v?printf|f?puts|f?putc|putchar|fwrite|stdio_\w+)\s*\(")
# A comment, a string, or a character literal (not a C23 digit separator such as 1'000).
LITERAL = re.compile(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\\n])*"'
                     r"|(?<![0-9A-Za-z_])'(?:\\.|[^'\\\n])*'", re.S)


def blank(src):
    """src with comments and literals turned to spaces, newlines kept (line numbers hold)."""
    return LITERAL.sub(lambda m: re.sub(r"[^\n]", " ", m.group(0)), src)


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
        bad.append(f"{f}: missing: update FILES in tools/lint-sd-log.py")
        continue
    src = blank(open(f, encoding="utf-8", errors="replace").read())
    body = helper_body(src) if f == HELPER_FILE else None
    for m in list(LOG.finditer(src)) + list(STDIO.finditer(src)):
        name = re.sub(r"\s*\($", "", m.group(0))
        if body and body[0] <= m.start() < body[1] and name == ALLOWED:
            continue
        line = src.count("\n", 0, m.start()) + 1
        bad.append((f, line, f"{f}:{line}: {name}: use {HELPER}() (card-jobs.md §5.4)"))

for b in sorted(x for x in bad if isinstance(x, tuple)):
    print(b[2])
for b in (x for x in bad if isinstance(x, str)):
    print(b)
sys.exit(1 if bad else 0)
