#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""How long a program's calls hold core 0's loop, and what someone typing notices of it: about 2 minutes. By hand only.

    sdk/tests/calls-board.py --board <name> --who <who holds its slot>

The board needs an image with the test commands, a compiler (`cc`), and the user (--user, claude) must be allowed to run native
programs. Build first: sdk/tools/cc.sh <tcc> -O2 sdk/tests/calls.c -o sdk/out/calls-O2.

Each load runs in one session while another one types and waits for each character. Printed for each: that wait, and the tables
of `load polls`. Files go to ~/calls and are removed at the end.
"""
import argparse
import os
import re
import subprocess
import sys
import threading
import time

ROOT = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "../.."))
sys.path.insert(0, os.path.join(ROOT, "tools/board"))
import boardio  # noqa: E402
from soaklib import KEYS  # noqa: E402

ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
ap.add_argument("--board")
ap.add_argument("--who", required=True)
ap.add_argument("--user", default="claude")
args = ap.parse_args()
board, HOST, why = boardio.pick_target(args.board)
why = why or boardio.slot_holder_check(args.who, board["name"])
if why:
    sys.exit(why)
KEY = [os.path.expanduser(x) for x in KEYS.get(args.user, [])]


def shell(user, *more):
    s = boardio.Ssh(HOST, user, [*(KEY if user == args.user else ()), *more])
    s.login()
    return s


def sftp(*lines):
    p = subprocess.run(["sftp", *KEY, "-o", "BatchMode=yes", "-b", "-", f"{args.user}@{HOST}"],
                       input="\n".join(lines) + "\n", capture_output=True, text=True, timeout=120)
    if p.returncode:
        sys.exit("sftp: " + p.stderr.strip()[-300:])


def types(until):
    """One character at a time, each waited for: how long each echo took, in ms. A stall is one figure however long it is,
    so the middle and the slowest tenth look better than typing on without waiting would; the most is right."""
    took = []
    while not until.is_set():
        for back in ("x", "\x7f"):      # typed, then taken back
            typist.drain(quiet=0.02, limit=0.2)
            began = time.monotonic()
            typist.write(back)
            while not typist.buf and time.monotonic() - began < 5:
                typist._read(0.5)
            took.append((time.monotonic() - began) * 1000)
            time.sleep(0.08)
    return sorted(took)


def load(name, line, seconds=0):
    r.run("load polls reset")
    over, waits = threading.Event(), []
    t = threading.Thread(target=lambda: waits.extend(types(over)))
    t.start()
    out = ""
    if line:
        out = p.run(line, 120)
    else:
        time.sleep(seconds)
    over.set()
    t.join()
    table = r.run("load polls")
    n = len(waits)
    print(f"\n== {name}: typing waited {waits[n // 2]:.0f} ms in the middle, {waits[n * 9 // 10]:.0f} ms for the slowest tenth, "
          f"{waits[-1]:.0f} ms at most ({n} characters)")
    if re.search("failed|native: |error", out):
        print("   IT FAILED:", out[-300:])
    rows = table.splitlines()
    print("  ", rows[0])
    keep = [x for x in rows if re.match(r"(card:|section|native|sshd|console |call )", x)]
    at = next((i for i, x in enumerate(rows) if x.startswith("call ")), len(rows))
    print("\n".join("   " + x for x in keep if not x.startswith("call ")))
    print("\n".join("   " + x for x in rows[at:]))


if not os.path.exists(f"{ROOT}/sdk/out/calls-O2"):
    sys.exit("not built: sdk/out/calls-O2 (this says how: --help)")
p, r, typist = shell(args.user), shell("root"), shell(args.user, "-tt")
if "no such" not in p.run("ls calls"):
    sys.exit("~/calls is there already: from a run that was stopped? Remove it first")
p.run("mkdir calls")
p.run("mkdir calls/dir")
try:
    sftp(f"put {ROOT}/sdk/out/calls-O2 calls/calls", "chmod 755 calls/calls", f"put {ROOT}/sdk/examples/hello.c calls/hello.c")
    p.run("cd calls")
    print(r.run("version").strip().splitlines()[0])
    load("nothing runs", None, 10)
    load("the calls about files", "native calls dir")
    load("the same again", "native calls dir")
    load("the compiler", "cc hello.c -o made")
    if "hello" not in p.run("native made"):
        print("   IT MADE NOTHING")
finally:
    p.close()
    p = shell(args.user)
    p.run("rm -r calls")
    for s in (p, r, typist):
        s.close()
