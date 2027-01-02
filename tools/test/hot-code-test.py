#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of tools/hot-code.py without an image: the groups read from nm's lines, what changed against
# the recorded sizes, and what a profile says about hot code.
#
#   tools/test/hot-code-test.py        prints "ok", or what went wrong (exit 1)

import argparse
import contextlib
import importlib.util
import io
import os
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
spec = importlib.util.spec_from_file_location("hc", os.path.join(ROOT, "tools", "hot-code.py"))
hc = importlib.util.module_from_spec(spec)
spec.loader.exec_module(hc)
failed = 0


def want(what, got, expected):
    global failed
    if got != expected:
        failed += 1
        print(f"FAIL: {what}: {got!r}, not {expected!r}")


NM = """10000100 T sos_hot_lua_start
10000100 00000040 T run
10000140 00000020 t get
10000160 00000020 t get
10000180 00000010 r table
10000190 T sos_hot_lua_end
10002100 00000040 T far
10004100 00000040 T further
20000100 00000040 T in_ram
"""


def groups_of(text):
    syms = hc.symbols(text)
    return {g: hc.members(syms, span) for g, span in hc.groups(text).items()}


now = groups_of(NM)
want("a group's functions", now, {"lua": [("run", 0x40, 0x10000100), ("get", 0x20, 0x10000140),
                                          ("get#2", 0x20, 0x10000160),
                                          ("table", 0x10, 0x10000180)]})
want("recorded and read again", hc.recorded(hc.record_text(now)), now)
want("nothing changed", hc.sizes_text(now, now).splitlines(),
     ["lua: 4 functions, 144 bytes (recorded: 4, 144); 0 at another place in the cache"])
later = groups_of(NM.replace("10000140 00000020 t get", "10000140 00000028 t get", 1)
                  .replace("10000160 00000020 t get", "10000168 00000018 t got")
                  .replace("10000180 00000010 r", "10000188 00000008 r"))
want("grown, new, smaller, gone", hc.sizes_text(now, later).splitlines(),
     ["lua: 4 functions, 136 bytes (recorded: 4, 144); 1 at another place in the cache, from table on",
      "  grown    get: 32 to 40 bytes", "  new      got: 24 bytes",
      "  smaller  table: 16 to 8 bytes", "  gone     get#2: 32 bytes"])

# run, far and further want the same two places; in_ram and get compete with nobody.
text = "".join(f"A {a:x}\n" * n for a, n in ((0x10000104, 40), (0x10002104, 30), (0x10004100, 20),
                                             (0x10000140, 5))) + "B 20000104\n" * 5
pcs = hc.samples("a line that is no sample\n" + text)
want("samples", len(pcs), 100)
want("several in a line", hc.samples("A 10000101 10000200\r\nB 20000000\nA\n"),
     [0x10000100, 0x10000200, 0x20000000])
outside, crowd, flash = hc.profile(hc.symbols(NM), hc.groups(NM), pcs)
want("hot and in no group", [(p, f[2]) for p, f in outside], [(30.0, "far"), (20.0, "further")])
want("three for two places", crowd, [(20.0, ("far", "further", "run"))])
want("in flash", flash, 95.0)
want("two for two places", hc.profile(hc.symbols(NM), hc.groups(NM),
                                      [p for p in pcs if p != 0x10004100])[1], [])
want("one core's", hc.samples("A 10\nB 20 30\n", "B"), [0x20, 0x30])
hc.FEWEST = 1
out = hc.profile_text(hc.symbols(NM), hc.groups(NM), {"one": pcs, "two": [0x10002104]}, 8)
want("the work a function is hottest in", "100.0 %  far, 64 bytes (two and 1 more)" in out, True)
want("no groups", "has no hot groups" in hc.profile_text(hc.symbols(NM), {}, {"one": pcs}, 8), True)
hc.WAITS = {"far"}
out = hc.profile_text(hc.symbols(NM), hc.groups(NM), {"one": pcs, "two": [0x10002104]}, 8)
want("waiting isn't work", ("one: at work in 70 of 100" in out, "two: at work in 0 of 1 " in out,
                            "far" in out.split("no group")[1].split()), (True, True, False))
ASM = "10000100 00000040 T run\n10000120 t inside\n10000140 T sine\n10000180 T cosine\n100001a0 T end\n"
want("assembly, which has no sizes", hc.with_assembly(hc.symbols(ASM), ASM),
     [(0x10000100, 0x40, "run"), (0x10000140, 0x40, "sine"), (0x10000180, 0x20, "cosine")])

want("nothing looked at, nothing said", "none" in hc.profile_text(
    hc.symbols(NM), hc.groups(NM), {"two": [0x10002104]}, 8), False)
want("a group that is gone", hc.sizes_text({"files": now["lua"], **now}, now).splitlines()[-1],
     "files: the group is gone from the image")

# Two functions of one name, in a group and out of it; and a line that two functions share.
TWICE = NM.replace("T far", "t get").replace("10004100 00000040 T further", "10004100 00000004 T short\n"
                                                                           "10004104 00000040 T further")
hc.WAITS = set()
for last in (0x10000144, 0x10002104):
    outside, crowd, _ = hc.profile(hc.symbols(TWICE), hc.groups(TWICE), [0x10002104] * 9 + [0x10000144, last])
    want("the one outside, by itself", [(round(p), f[0]) for p, f in outside],
         [(82 if last == 0x10000144 else 91, 0x10002100)])
crowd = hc.profile(hc.symbols(TWICE), hc.groups(TWICE),
                   [0x10000100] * 9 + [0x10002100] * 8 + [0x10004104] * 7 + [0x10004100])[1]
want("a line has the name of what was sampled in it", [n for _, n in crowd], [("further", "get", "run")])

GAP = "10000000 T sos_hot_lua_start\n10000000 t asm_one\n10000010 T sos_hot_lua_end\n10000100 00000010 T c\n"
want("a gap behind a group is no function", hc.with_assembly(hc.symbols(GAP), GAP),
     [(0x10000000, 0x10, "asm_one"), (0x10000100, 0x10, "c")])

with tempfile.TemporaryDirectory() as tmp:
    elf, nm = os.path.join(tmp, "elf"), os.path.join(tmp, "nm")
    for path, content in ((elf, NM), (nm, '#!/bin/sh\nexec cat "$2"\n')):
        with open(path, "w") as f:
            f.write(content)
    os.chmod(nm, 0o755)
    files = []
    for d, line in (("a", "A 10002104\n"), ("b", "B 10004104\n")):
        os.makedirs(os.path.join(tmp, d))
        files.append(os.path.join(tmp, d, "lua.txt"))
        with open(files[-1], "w") as f:
            f.write(line * 3)
    ask = argparse.Namespace(nm=nm, elf=elf, samples=files, top=8, record=False)
    with contextlib.redirect_stdout(io.StringIO()) as got:
        hc.cmd_profile(ask)
        hc.cmd_sizes(ask)
    want("two files of one name", [f"{files[i]}, core {i}: at work in 3 of 3" in got.getvalue()
                                   for i in (0, 1)], [True, True])
    want("sizes of an image", "  gone     tlsf_free.part.0:" in got.getvalue(), True)

with open(hc.SIZES) as f:
    want("the recorded sizes are read", sorted(hc.recorded(f.read())), ["files", "lua"])

print("ok" if not failed else f"{failed} failed")
sys.exit(failed != 0)
