# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""A big directory: tar xf into it, ls, opening its last files, du, tar cf, rm -r.

One directory of --files small files (1000 by default). Before the directory tables (#1008) every
name looked up is a scan of the directory, so creating, opening and removing n files reads
about n * n / 2 entries: the size is one a release without them finishes in minutes, far under
what its watchdog allows (#357). A step that passes its time limit is stopped with Ctrl-C and
recorded as a timeout; nothing is tried again."""

import re

import benchlib

GROUP = "dir"
ORDER = 100
NEEDS_CARD = True
USES_DIR = True
STEP_LIMIT_S = 1500
FIGURES = [
    ("dir.create", "files/s", "higher", "`tar xf`: small files into one directory"),
    ("dir.ls", "ms", "lower", "`ls` of that directory into `wc`"),
    ("dir.lookup", "ms", "lower", "opening one of its last files (`wc`, by script)"),
    ("dir.du", "ms", "lower", "`du -s` of that directory"),
    ("dir.tar", "files/s", "higher", "`tar cf` of that directory"),
    ("dir.rm", "files/s", "higher", "`rm -r` of that directory"),
]


def available(b):
    return None if b.installed("tar") else "the program tar isn't on this board"


def run(b):
    d, top = b.data, benchlib.DIR
    n = d["files"]
    figures = {f[0]: [] for f in FIGURES}

    def cycle():
        secs, out = b.run(f"tar xf {top}/big.tar -C {top}", STEP_LIMIT_S)
        if not re.search(rf"\b{n} files\b", out):
            raise benchlib.Failed("tar xf: not every file extracted", out[-200:])
        figures["dir.create"].append(n / secs)
        secs, out = b.run(f"ls {top}/big | wc", STEP_LIMIT_S)
        got = benchlib.wc_lines(out)
        if got is None or got < n:
            raise benchlib.Failed(f"ls: {got} lines for {n} files")
        figures["dir.ls"].append(secs * 1000)
        secs, out = b.script(f"{top}/lookup.sh", STEP_LIMIT_S)
        if re.search(r"^sh: ", out, re.M):
            raise benchlib.Failed("sh lookup.sh stopped", out[-200:])
        figures["dir.lookup"].append(secs * 1000 / d["lookups"])
        secs, out = b.run(f"du -s {top}/big", STEP_LIMIT_S)
        figures["dir.du"].append(secs * 1000)
        secs, out = b.run(f"tar cf {top}/out.tar -C {top} big", STEP_LIMIT_S)
        if not re.search(rf"\b{n} files\b", out):
            raise benchlib.Failed("tar cf: not every file read", out[-200:])
        figures["dir.tar"].append(n / secs)
        b.out(f"rm {top}/out.tar")
        secs, out = b.run(f"rm -r {top}/big", STEP_LIMIT_S)
        if re.search(r"(^| )big/?$", b.out(f"ls {top}"), re.M):
            raise benchlib.Failed("rm -r left the directory")
        figures["dir.rm"].append(n / secs)
    try:
        for _ in range(b.a.repeat):
            cycle()
    finally:
        # What was measured before something went wrong still counts.
        for bid, samples in figures.items():
            if samples:
                b.add(bid, samples, extra={"files": n} if bid == "dir.create" else None)
