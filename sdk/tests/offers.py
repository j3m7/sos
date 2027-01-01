#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""offers.py [compress]: whether the list of what libc.so.1 offers (libc/offers.txt) is what the headers declare as the library's and the library
has. After tools/libc.sh. With `compress`: the same of libcompress.so.1 and zlib.h, after tools/compress.sh. A function that is missing in the list can't be called by a program; one that only the list has can't be
declared. The library itself is looked at too. Exits 1 if they differ."""
import re
import subprocess
import sys
from pathlib import Path

sdk = Path(__file__).resolve().parent.parent
ZLIB = sys.argv[1:] == ["compress"]
if ZLIB:
    PACKAGE, LIST, OBJECTS, START = "libcompress", "compress/offers.txt", "out/libz.a", set()
else:       # START: called by the program's beginning (libc/start.h), in no header for programs
    PACKAGE, LIST, OBJECTS, START = "libc", "libc/offers.txt", "out/so/library.a", {"__sos_start"}


def defined(path, table):
    """The global names that these objects or this library have."""
    lines = subprocess.run(["readelf", table, "-W", sdk / path], capture_output=True, text=True, check=True).stdout
    return {f[7] for f in map(str.split, lines.splitlines()) if len(f) == 8 and f[4] in ("GLOBAL", "WEAK") and f[6] != "UND"}


def declared():
    """Every word between the marks in the headers: names of functions and variables are among them. zlib's header is all between them (compress/zlib.h)."""
    words = set()
    if ZLIB:
        text = re.sub(r"/\*.*?\*/", "", (sdk / "out/compress/zlib/zlib.h").read_text(), flags=re.S)
        return set(re.findall(r"\b[A-Za-z_]\w*\b", text))
    for header in [*(sdk / "libc/include").rglob("*.h"), *(sdk / "libc/musl/include").rglob("*.h")]:
        on = False
        for line in re.sub(r"/\*.*?\*/", "", header.read_text(), flags=re.S).splitlines():
            if "#pragma GCC visibility" in line:
                on = "push" in line
            elif on and not line.startswith("#"):
                words |= set(re.findall(r"\b[A-Za-z_]\w*\b", line))
        if on:
            sys.exit(f"{header}: a mark without an end")
    return words


offered = [line.split() for line in (sdk / LIST).read_text().splitlines() if line and line[0] != "#"]
names = [o[0] for o in offered]
wrong = [f"offers.txt: {' '.join(o)}: a name and a version" for o in offered if len(o) != 2 or not re.fullmatch(r"\d+\.\d+", o[1])]
if names != sorted(set(names)):
    wrong.append("offers.txt: not in order, or a name twice")
ours = defined(OBJECTS, "-s") & declared() | START
wrong += [f"{n}: declared as the library's, and not in offers.txt" for n in sorted(ours - set(names))]
wrong += [f"{n}: in offers.txt, and no header declares it or the library hasn't got it" for n in sorted(set(names) - ours)]
has = defined(f"out/{PACKAGE}.so.1", "--dyn-syms")
wrong += [f"{n}: in offers.txt or in {PACKAGE}.so.1, and not in both" for n in sorted(has ^ set(names))]
version = re.search(r"^version: (\d+)\.(\d+)\.", (sdk.parent / f"apps/{PACKAGE}/PKG.in").read_text(), re.M)
newest = max(tuple(map(int, o[1].split("."))) for o in offered if len(o) == 2)
if tuple(map(int, version.groups())) != newest:
    wrong.append(f"apps/{PACKAGE}/PKG.in: version {version[1]}.{version[2]}, and the newest name in offers.txt is from {newest[0]}.{newest[1]}")
print("\n".join(wrong) or f"{PACKAGE}.so.1 offers {len(names)} names, all declared")
sys.exit(bool(wrong))
