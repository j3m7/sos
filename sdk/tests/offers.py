#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""offers.py <library>...: whether the list of what a shared library offers is what its headers declare as the library's, what its
objects have, and what the finished library shows. After the script that builds it. A function that is missing in the list can't be
called by a program; one that only the list has can't be declared. Exits 1 if they differ."""
import re
import subprocess
import sys
from pathlib import Path

sdk = Path(__file__).resolve().parent.parent
# Each library's list, its objects, its headers, and what is in no header for programs: __sos_start() is called by a program's
# beginning (libc/start.h).
LIBRARIES = {
    "libc": ("libc/offers.txt", "out/so/library.a", ("libc/include", "libc/musl/include"), {"__sos_start"}),
    "libcompress": ("compress/offers.txt", "out/libz.a", ("out/compress/include/zlib.h",), set()),
    "libscreen": ("view/offers.txt", "out/libscreen.a", ("view/libscreen.h",), set()),
}


def defined(path, table):
    """The global names that these objects or this library have."""
    lines = subprocess.run(["readelf", table, "-W", sdk / path], capture_output=True, text=True, check=True).stdout
    return {f[7] for f in map(str.split, lines.splitlines()) if len(f) == 8 and f[4] in ("GLOBAL", "WEAK") and f[6] != "UND"}


def declared(header, inside=False):
    """Every word between the marks in a header, and in those it includes there: names of functions and variables are among them."""
    words, on = set(), inside
    for line in re.sub(r"/\*.*?\*/|//[^\n]*", "", header.read_text(), flags=re.S).splitlines():
        if "#pragma GCC visibility" in line:
            on = "push" in line
        elif on and (more := re.match(r'#\s*include "(.*)"', line)):
            if (header.parent / more[1]).exists():
                words |= declared(header.parent / more[1], True)
        elif on and not line.lstrip().startswith("#"):
            words |= set(re.findall(r"\b[A-Za-z_]\w*\b", line))
    if on and not inside:
        sys.exit(f"{header}: a mark without an end")
    return words


def wrong_with(library):
    listed, objects, places, start = LIBRARIES[library]
    offered = [line.split() for line in (sdk / listed).read_text().splitlines() if line and line[0] != "#"]
    names = [o[0] for o in offered]
    wrong = [f"{' '.join(o)}: a name and a version" for o in offered if len(o) != 2 or not re.fullmatch(r"\d+\.\d+", o[1])]
    if names != sorted(set(names)):
        wrong.append("not in order, or a name twice")
    headers = [h for p in places for h in ((sdk / p).rglob("*.h") if (sdk / p).is_dir() else [sdk / p])]
    ours = defined(objects, "-s") & set().union(*map(declared, headers)) | start
    wrong += [f"{n}: declared as the library's, and not in the list" for n in sorted(ours - set(names))]
    wrong += [f"{n}: in the list, and no header declares it or the library hasn't got it" for n in sorted(set(names) - ours)]
    shown = defined(f"out/{library}.so.1", "--dyn-syms")
    wrong += [f"{n}: in the list or in {library}.so.1, and not in both" for n in sorted(shown ^ set(names))]
    version = re.search(r"^version: (\d+)\.(\d+)\.", (sdk.parent / f"apps/{library}/PKG.in").read_text(), re.M)
    newest = max(tuple(map(int, o[1].split("."))) for o in offered if len(o) == 2)
    if tuple(map(int, version.groups())) < newest:       # it may be newer: a header is new too
        wrong.append(f"the newest name is from {newest[0]}.{newest[1]}, and apps/{library}/PKG.in has version {version[1]}.{version[2]}")
    print("\n".join(f"{listed}: {w}" for w in wrong) or f"{library}.so.1 offers {len(names)} names, all declared")
    return bool(wrong)


if not sys.argv[1:] or set(sys.argv[1:]) - set(LIBRARIES):
    sys.exit(f"usage: offers.py <library>...    {' '.join(LIBRARIES)}")
sys.exit(any([wrong_with(library) for library in sys.argv[1:]]))
