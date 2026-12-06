# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# smoke.py module: patterns given to the commands that change the card (#987, globbing.md §4.7):
# mkdir, cp and mv with several paths, the destination that must be one name, a directory moved
# into itself, rm of several paths and of a matched tree, and dot names left by `*`. Over SSH,
# in /smoke-glob. What it doesn't do: Ctrl-C between paths and the 256-word limit (host tests).

import re

SECTION = "8"
DIR = "/smoke-glob"
FILES = ["a.txt", "b.txt", ".keep"]     # what a failed run may leave at the top


def _all(out, patterns):
    missing = [p for p in patterns if not re.search(p, out, re.M)]
    return (not missing), "" if not missing else f"no match for {missing[0]!r}: {out[-300:]!r}"


def steps_then(cmds, check_cmd, patterns, absent=()):
    """Runs `cmds`, then `check_cmd`, whose output must match every pattern and none of `absent`."""
    def check(ssh):
        out = ""
        for c in cmds:
            out += ssh.run(c, timeout=60) + "\n"
        seen = ssh.run(check_cmd, timeout=60)
        ok, why = _all(out + seen, patterns)
        if not ok:
            return ok, why
        there = [p for p in absent if re.search(p, seen, re.M)]
        return (not there), "" if not there else f"still there: {there[0]!r}: {seen[-300:]!r}"
    return check


STEPS = [
    ("mkdir several", steps_then(["mkdir /smoke-glob/d1 /smoke-glob/d2"], "ls /smoke-glob/",
                                 [r"\bd1/", r"\bd2/"])),
    ("cp into a directory", steps_then(
        ["help > /smoke-glob/a.txt", "help > /smoke-glob/b.txt",
         "cp /smoke-glob/*.txt /smoke-glob/d1"],
        "ls /smoke-glob/d1", [r"a\.txt: copied \d+ bytes", r"b\.txt: copied \d+ bytes",
                              r"\ba\.txt$", r"\bb\.txt$"])),
    ("cp ambiguous destination", ("cp /smoke-glob/a.txt /smoke-glob/d*",
                                  [r"ambiguous destination: /smoke-glob/d\*"])),
    ("cp not a directory", ("cp /smoke-glob/a.txt /smoke-glob/b.txt /smoke-glob/a.txt",
                            [r"not a directory \(several sources go into one\)"])),
    ("mv into a directory", steps_then(["mv /smoke-glob/*.txt /smoke-glob/d2"], "ls /smoke-glob/d2",
                                       [r"\ba\.txt$", r"\bb\.txt$"])),
    ("mv a directory into itself", steps_then(
        ["mv /smoke-glob/d* /smoke-glob/d2"], "ls /smoke-glob/d2",
        [r"d2: can't move a directory into itself", r"\bd1/"])),
    ("rm several", steps_then(["rm /smoke-glob/d2/*.txt"], "ls /smoke-glob/d2",
                              [r"\bd1/"], absent=[r"\.txt$"])),
    ("rm -r keeps dot names", steps_then(
        ["help > /smoke-glob/.keep", "rm -r /smoke-glob/*"], "ls /smoke-glob/",
        [r"rm: /smoke-glob/d2: 2 directories, 2 files deleted", r"\.keep$"],
        absent=[r"\bd2/"])),
    ("rm dot names", steps_then(["rm /smoke-glob/.*"], "ls /smoke-glob/", [r"^0 files"],
                                absent=[r"\.keep$"])),
]
