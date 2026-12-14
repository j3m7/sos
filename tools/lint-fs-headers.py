#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# FatFs's and lwext4's headers stay inside src/fs (docs/design/ext4.md §8, phase 2's end, and
# §4.6 rule 1; #1198): outside the file layer, SOS's C sources reach the card through fs.h
# alone. Checked: the C sources and headers (*.c, *.h) of src/ (src/fs apart) and tools/, every
# `#include "..."` or `#include <...>` there (`# include` too), whatever path comes before the
# name. Refused:
#
#   FatFs:   ff.h, ffx.h (SOS's export of ff.c's internals), diskio.h, ffconf.h
#   lwext4:  ext4*.h, except an include spelled fs/<name> that names a file in src/fs (the
#            layer's own ext4_*.h: its test command, the format's parameters)
#
# Not checked: lib/ (the libraries themselves), src/fs (the backends), and tests/: the host
# tests drive the backends from below (FatFs and lwext4 over RAM disks, the checker over images,
# tests/stubs/ff.h), and those go with their backend in phase 4 (§6). The check is of the text:
# an include inside `#if 0` or a comment that starts a line counts, one made from a macro doesn't,
# and a header that includes ff.h is caught as itself, not in each file that includes it. There
# are no exceptions: phase 2 put FatFs's code behind the backend (#1198).
#
#   tools/lint-fs-headers.py [<checkout>]      (`just lint`, ctest lint_fs_headers)
#
# Exits 0 when clean, 1 listing the includes.

import glob
import os
import re
import sys

root = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(__file__), "..")
os.chdir(root)

INCLUDE = re.compile(r'^\s*#\s*include\s*([<"])([^">]+)[">]')
FATFS = {"ff.h", "ffx.h", "diskio.h", "ffconf.h"}
EXT4 = re.compile(r"ext4[^/]*\.h")


def refused(name):
    """The header's name if the include names one of FatFs's or lwext4's headers, else None."""
    base = name.rsplit("/", 1)[-1]
    if base in FATFS:
        return base
    if EXT4.fullmatch(base):
        if name.startswith("fs/") and os.path.isfile(os.path.join("src", name)):
            return None                 # the layer's own src/fs/ext4_*.h
        return base
    return None


def scanned():
    for tree in ("src", "tools"):
        for path in sorted(glob.glob(f"{tree}/**/*.[ch]", recursive=True)):
            if not path.startswith("src/fs/") and os.path.isfile(path):
                yield path


found = {}          # file -> {header: (line, as spelled)}
for path in scanned():
    with open(path, encoding="utf-8", errors="replace") as f:
        for n, line in enumerate(f, 1):
            m = INCLUDE.match(line)
            header = m and refused(m.group(2))
            if header:
                found.setdefault(path, {}).setdefault(header, (n, m.group(2)))

status = 0
for path, headers in sorted(found.items()):
    for header, (n, spelled) in sorted(headers.items(), key=lambda h: h[1][0]):
        print(f'{path}:{n}: includes "{spelled}": FatFs\'s and lwext4\'s headers stay inside'
              f" src/fs; reach the card through fs/fs.h (docs/design/ext4.md §8)")
        status = 1
sys.exit(status)
