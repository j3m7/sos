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
# and a header that includes ff.h is caught as itself, not in each file that includes it.
#
# While phase 2 moves FatFs's code behind the backend, the files that still include one are
# listed in tools/lint-fs-headers.allow with the headers they include and why. The list only
# shrinks: an entry whose file is gone, or no longer includes a header it lists, is reported as
# stale, so a moved file can't stay allowed; #1198 ends with the list empty.
#
#   tools/lint-fs-headers.py [<checkout>]      (`just lint`, ctest lint_fs_headers)
#
# Exits 0 when clean, 1 listing the includes and stale entries, 2 on a bad allow-list.

import glob
import os
import re
import sys

root = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(__file__), "..")
os.chdir(root)

ALLOW = "tools/lint-fs-headers.allow"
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
checked = list(scanned())
for path in checked:
    with open(path, encoding="utf-8", errors="replace") as f:
        for n, line in enumerate(f, 1):
            m = INCLUDE.match(line)
            header = m and refused(m.group(2))
            if header:
                found.setdefault(path, {}).setdefault(header, (n, m.group(2)))

# The allow-list: "<file> | <headers, by name, space-separated> | <why>" per line; # comments.
allow, bad = {}, 0
with open(ALLOW, encoding="utf-8") as f:
    for n, raw in enumerate(f, 1):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        parts = [p.strip() for p in line.split(" | ", 2)]
        if len(parts) != 3 or not all(parts):
            print(f"{ALLOW}:{n}: want '<file> | <headers> | <why>'", file=sys.stderr)
            bad += 1
            continue
        path, headers = parts[0], parts[1].split()
        unknown = [h for h in headers if h not in FATFS and not EXT4.fullmatch(h)]
        if unknown:
            print(f"{ALLOW}:{n}: {' '.join(unknown)}: not a header this lint refuses",
                  file=sys.stderr)
            bad += 1
            continue
        if path in allow:
            print(f"{ALLOW}:{n}: {path} listed twice (first on line {allow[path][0]})",
                  file=sys.stderr)
            bad += 1
            continue
        allow[path] = (n, set(headers))
if bad:
    sys.exit(2)

status = 0
for path, headers in sorted(found.items()):
    allowed = allow.get(path, (0, set()))[1]
    for header, (n, spelled) in sorted(headers.items(), key=lambda h: h[1][0]):
        if header not in allowed:
            print(f'{path}:{n}: includes "{spelled}": FatFs\'s and lwext4\'s headers stay inside'
                  f" src/fs; reach the card through fs/fs.h (docs/design/ext4.md §8)")
            status = 1
for path, (n, headers) in sorted(allow.items(), key=lambda a: a[1][0]):
    if not os.path.isfile(path):
        print(f"{ALLOW}:{n}: stale entry: {path} no longer exists; remove it")
        status = 1
        continue
    if path not in checked:
        print(f"{ALLOW}:{n}: stale entry: {path} isn't checked (src/ and tools/, src/fs apart);"
              f" remove it")
        status = 1
        continue
    gone = sorted(headers - set(found.get(path, {})))
    if gone == sorted(headers):
        print(f"{ALLOW}:{n}: stale entry: {path} no longer includes {' '.join(gone)}; remove it")
        status = 1
    elif gone:
        print(f"{ALLOW}:{n}: stale entry: {path} no longer includes {' '.join(gone)};"
              f" take {'it' if len(gone) == 1 else 'them'} off the entry")
        status = 1
sys.exit(status)
