#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""offers.py: whether the lists of what libc.so.1 and libscreen.so.1 offer (libc/offers.txt, view/offers.txt) are what the headers
declare as the library's and the library has. After tools/libc.sh and tools/screen-so.sh. A function that is missing in the list can't be called by a program; one that only the list has can't be
declared. Exits 1 if they differ."""
import re
import subprocess
import sys
from pathlib import Path

sdk = Path(__file__).resolve().parent.parent


def defined(archive):
    """The global names of the library's objects."""
    lines = subprocess.run(["readelf", "-sW", sdk / archive], capture_output=True, text=True, check=True).stdout
    return {f[7] for f in map(str.split, lines.splitlines()) if len(f) == 8 and f[4] in ("GLOBAL", "WEAK") and f[6] != "UND"}


def declared(headers):
    """Every word between the marks in the headers: names of functions and variables are among them."""
    words = set()
    for header in headers:
        on = False
        for line in re.sub(r"/\*.*?\*/|//[^\n]*", "", header.read_text(), flags=re.S).splitlines():
            if "#pragma GCC visibility" in line:
                on = "push" in line
            elif on and not line.startswith("#"):
                words |= set(re.findall(r"\b[A-Za-z_]\w*\b", line))
        if on:
            sys.exit(f"{header}: a mark without an end")
    return words


def compare(library, listed, archive, headers, start=frozenset(), prefix=None):
    """What is wrong. start: names called by a program's beginning, in no header for programs. prefix: every function that the
    headers declare begins so, and the library has to have it."""
    offered = [line.split() for line in (sdk / listed).read_text().splitlines() if line and line[0] != "#"]
    names = [o[0] for o in offered]
    wrong = [f"{listed}: {' '.join(o)}: a name and a version" for o in offered if len(o) != 2 or not re.fullmatch(r"\d+\.\d+", o[1])]
    if names != sorted(set(names)):
        wrong.append(f"{listed}: not in order, or a name twice")
    words, has = declared(headers), defined(archive)
    ours = has & words | start
    wrong += [f"{n}: declared as the library's, and not in {listed}" for n in sorted(ours - set(names))]
    wrong += [f"{n}: in {listed}, and no header declares it or the library hasn't got it" for n in sorted(set(names) - ours)]
    if prefix:
        text = "".join(re.sub(r"//[^\n]*", "", h.read_text()) for h in headers)
        wrong += [f"{n}: declared, and the library hasn't got it" for n in sorted(set(re.findall(rf"\b{prefix}\w+(?=\()", text)) - has)]
        wrong += [f"{n}: a name without {prefix}" for n in names if not n.startswith(prefix)]
    shown = subprocess.run(["readelf", "-W", "--dyn-syms", sdk / f"out/{library}.so.1"], capture_output=True, text=True, check=True).stdout
    shown = {f[7] for f in map(str.split, shown.splitlines()) if len(f) == 8 and f[4] in ("GLOBAL", "WEAK") and f[6] != "UND"}
    wrong += [f"{n}: {library}.so.1 and {listed} differ in it" for n in sorted(shown ^ set(names))]
    package = f"apps/{library}/PKG.in"
    version = re.search(r"^version: (\d+)\.(\d+)\.", (sdk.parent / package).read_text(), re.M)
    newest = max(tuple(map(int, o[1].split("."))) for o in offered if len(o) == 2)
    if tuple(map(int, version.groups())) != newest:
        wrong.append(f"{package}: version {version[1]}.{version[2]}, and the newest name in {listed} is from {newest[0]}.{newest[1]}")
    print("\n".join(wrong) or f"{library}.so.1 offers {len(names)} names, all declared")
    return bool(wrong)


libc = compare("libc", "libc/offers.txt", "out/so/library.a", [*(sdk / "libc/include").rglob("*.h"), *(sdk / "libc/musl/include").rglob("*.h")],
               start={"__sos_start"})
screen = compare("libscreen", "view/offers.txt", "out/screen/library.a", [sdk / "view/libscreen.h"], prefix="ui_")
sys.exit(libc or screen)
