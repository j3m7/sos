#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""The compiler makes itself on a board (apps/cc/README.md), and what comes out is compared with the PC's. By hand only, on a Pico Plus 2 W.

    sdk/tests/self-board.py --board <name> --who <who holds its slot>

After sdk/tools/build-self.sh. The user (--user, claude) must be allowed to run native programs. All is in the directory ~/selfcc, which is
made and removed: the PC's cc with its files in `cc`, and `board`, where the board's `make` works. Then the cc made there compiles a program. Each
command is shown with the time when `make` starts it. --stuck: seconds without a sign after which it is stopped (1800).
No flashing, no restart, no settings. Exit status 0: every file was the same."""
import argparse
import hashlib
import os
import subprocess
import sys
import threading
import time

SDK = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
sys.path.insert(0, os.path.join(SDK, "../tools/board"))
import boardio  # noqa: E402
from soaklib import KEYS  # noqa: E402

ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
ap.add_argument("--board")
ap.add_argument("--who", required=True)
ap.add_argument("--user", default="claude")
ap.add_argument("--stuck", type=int, default=1800)
args = ap.parse_args()
board, HOST, why = boardio.pick_target(args.board)
why = why or boardio.slot_holder_check(args.who, board["name"])
if why:
    sys.exit(why)
OPT = ["-o", "BatchMode=yes", "-o", "ConnectTimeout=10", "-o", "ServerAliveInterval=30", "-o", "ServerAliveCountMax=10"]
KEY = [os.path.expanduser(x) for x in KEYS.get(args.user, [])]
TOP, HOME = "selfcc", f"/home/{args.user}"
began = time.monotonic()
bad = 0


def say(text):
    print(f"{time.strftime('%H:%M:%S')} {time.monotonic() - began:6.0f} s  {text}", flush=True)


def check(ok, what, got=""):
    global bad
    bad += not ok
    say(("ok    " if ok else "WRONG ") + what + ("" if ok else f": {got!r}"))
    return ok


def ssh(line, user=None):
    return ["ssh", *OPT, *(() if user else KEY), f"{user or args.user}@{HOST}", line]


def ex(line, user=None, timeout=300):
    try:
        p = subprocess.run(ssh(line, user), stdin=subprocess.DEVNULL, capture_output=True, text=True, errors="replace", timeout=timeout)
    except subprocess.TimeoutExpired:
        return -1, f"no end after {timeout} s"
    return p.returncode, boardio.clean(p.stdout + p.stderr).strip()


def watched(line):
    """Runs it and shows each line when it comes. Its exit status; -1: no sign for --stuck seconds."""
    p = subprocess.Popen(ssh(line), stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace")
    last = [time.monotonic()]

    def read():
        for text in p.stdout:
            last[0] = time.monotonic()
            say("      " + boardio.clean(text).rstrip())
    t = threading.Thread(target=read)
    t.start()
    while p.poll() is None:
        if time.monotonic() - last[0] > args.stuck:
            p.kill()            # the board ends the command with its connection
            t.join()
            return -1
        time.sleep(1)
    t.join()
    return p.returncode


def digest(path):
    with open(path, "rb") as f:
        return hashlib.sha256(f.read()).hexdigest()


def put(pairs):
    """[(a file or directory here, its name in ~/selfcc)]"""
    lines, made = [f"cd {TOP}"], set()

    def directory(d):
        if d and d not in made:
            directory(os.path.dirname(d))
            made.add(d)
            lines.append(f"mkdir {d}")
    for here, there in pairs:
        files = [here] if os.path.isfile(here) else sorted(os.path.join(d, f) for d, _, fs in os.walk(here) for f in fs)
        for f in files:
            name = there if f == here else os.path.join(there, os.path.relpath(f, here))
            directory(os.path.dirname(name))
            lines.append(f"put {f} {name}")
    lines.append("chmod 755 cc/cc")
    r = subprocess.run(["sftp", *OPT, *KEY, "-b", "-", f"{args.user}@{HOST}"], input="\n".join(lines) + "\n", capture_output=True, text=True,
                       timeout=900)
    return check(not r.returncode, f"{sum(x.startswith('put') for x in lines)} files copied", r.stderr[-300:])


def main():
    out = os.path.join(SDK, "out")
    say(ex("version", "root")[1].splitlines()[0])
    before = ex("mem", "root")[1].splitlines()[0]
    say(before)
    if not check(ex(f"ls {TOP}")[0] != 0, f"no ~/{TOP} yet", "it is there: look at it, and remove it"):
        return
    check(ex(f"mkdir {TOP}")[0] == 0, f"~/{TOP} made")
    try:
        var = os.path.join(out, "card/var/cc")
        if not put([(f"{out}/cc", "cc/cc"), (f"{var}/lib", "cc/lib"), (f"{out}/card/include/libc", "cc/include"), (f"{out}/card/board", "board")]):
            return
        start = time.monotonic()
        status = watched(f"cd {TOP}/board; make CC=\"native -m 4M {HOME}/{TOP}/cc/cc\" cc")
        if not check(status == 0, f"make: {time.monotonic() - start:.0f} s", status):
            return
        for name in ("cc.o", "tcc.o", "cc"):
            got = ex(f"sha256sum {TOP}/board/{name}")[1]
            check(got.split()[:1] == [digest(f"{out}/self/{name}")], f"{name}: as on the PC", got)
        # The one made there beside its files, and a program by it.
        status, text = ex(f"cd {TOP}/board; ./cc examples/hello.c -o hello; ./hello")
        check(status == 0 and "hello" in text.lower(), "the new cc makes a program that runs", (status, text))
        want = subprocess.run([f"{out}/card/pc-cc", "examples/hello.c", "-o", f"{out}/self/hello"], cwd=f"{out}/self", check=False)
        got = ex(f"sha256sum {TOP}/board/hello")[1]
        check(want.returncode == 0 and got.split()[:1] == [digest(f"{out}/self/hello")], "that program: as on the PC", got)
    finally:
        check(ex(f"rm -r {TOP}")[0] == 0 and ex(f"ls {TOP}")[0] != 0, f"~/{TOP} removed")
        say(before)
        say(ex("mem", "root")[1].splitlines()[0])
        say(ex("uptime", "root")[1])


main()
say(f"wrong: {bad}")
sys.exit(bad != 0)
