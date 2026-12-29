#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""Two programs at once on a board (docs/design/two-programs.md section 8), about 4 minutes. By hand only.

    sdk/tests/two-board.py --board <name> --who <who holds its slot> [--runs 1000] [<step>...]

The user (--user, claude) must be allowed to run native programs, and `cc` be on the board. Build the programs first:
`just test-sdk`, or sdk/tests/programs.sh. Steps, all if none is named: hostile, many, waits, questions, compile.
Files go to ~/two and are removed at the end. No flashing, no restart.
Exit status 0: every line was as it must be, and the board never restarted.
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
ap.add_argument("--runs", type=int, default=1000)
ap.add_argument("steps", nargs="*")
args = ap.parse_args()
STEPS = args.steps or ["hostile", "many", "waits", "questions", "compile"]
board, HOST, why = boardio.pick_target(args.board)
why = why or boardio.slot_holder_check(args.who, board["name"])
if why:
    sys.exit(why)
KEY = [os.path.expanduser(x) for x in KEYS.get(args.user, [])]
OUT = os.path.join(ROOT, "sdk/out")
PROGRAMS = ["hello", "read_sram", "run_data", "write_code", "write_flash", "deep_stack", "loop", "flood", "sleeps", "bad_calls",
            "bad_spans", "forged_return", "dirty", "doubles", "ask", "keeps"]
FAULT = r"native: .*stopped: .*(at 0x|stack|memory)"
STOPPED = r"^native: .*stopped"
bad = 0


def say(ok, text):
    global bad
    bad += not ok
    print(time.strftime("%H:%M:%S"), "ok  " if ok else "BAD ", text, flush=True)


def shell(user):
    s = boardio.Ssh(HOST, user, KEY if user == args.user else ())
    s.login()
    return s


def sftp(lines):
    p = subprocess.run(["sftp", *KEY, "-o", "BatchMode=yes", "-b", "-", f"{args.user}@{HOST}"],
                       input="\n".join(lines) + "\n", capture_output=True, text=True, timeout=120)
    if p.returncode:
        sys.exit("sftp: " + p.stderr.strip()[-300:])


def lines(s, what, timeout=120):
    """Many lines, as many at a time as the board keeps while a job runs. Everything they said."""
    said, what = "", list(what)
    while what:
        part = [what.pop(0)]
        while what and sum(len(w) + 1 for w in [*part, what[0]]) < 220:
            part.append(what.pop(0))
        s.drain(quiet=0.05, limit=1)
        s.write("".join(w + "\r" for w in [*part, "echo all-of-it"]))
        said += boardio.clean(s.wait_for(r"\nall-of-it\r?\n[^\n]*$", timeout))
    return said


def exact(line, out):
    return len(re.findall(rf"^{re.escape(line)}$", out, re.M))


class Beside:
    """A line that runs in a session of its own meanwhile; `out` is what it said, `took` how long it was."""

    def __init__(self, line, settle=1.0):
        self.line, self.settle, self.out, self.took = line, settle, "(no answer)", 0

    def work(self):
        began = time.monotonic()
        self.out = q.run(self.line, 200)
        self.took = time.monotonic() - began

    def __enter__(self):
        self.thread = threading.Thread(target=self.work, daemon=True)
        self.thread.start()
        time.sleep(self.settle)
        return self

    def __exit__(self, *_):
        self.thread.join(210)


def stop(name, runs=1):
    """`core1 stop` for the program with this name, by its number if there are two."""
    listed = r.run("core1")
    m = re.search(rf"^(?:(\d): )?\S*/{name}: started by", listed, re.M)
    if not m:
        return f"not listed: {listed!r}"
    return r.run(f"core1 stop {m.group(1)}" if m.group(1) else "core1 stop")


def hostile():
    with Beside("native keeps 45") as beside:
        for name, want in (("read_sram", FAULT), ("run_data", FAULT), ("write_code", FAULT), ("write_flash", FAULT),
                           ("deep_stack", FAULT), ("bad_calls", r"^held$"), ("forged_return", r"^held$"), ("dirty", r"^clean$"),
                           ("doubles", r"^good$")):
            out = p.run(f"native {name}", 60)
            say(re.search(want, out, re.M), f"beside keeps, {name}: {out.strip()[-100:]!r}")
        out = p.run("time native bad_spans", 60)
        say("time: " in out and "(failed)" not in out, f"beside keeps, bad_spans: {out.strip()[-100:]!r}")
        for name in ("loop", "flood", "sleeps"):
            box = []
            t = threading.Thread(target=lambda: box.append(p.run(f"native {name}{' > flooded' if name == 'flood' else ''}", 60)))
            t.start()
            time.sleep(1.5)
            both = r.run("core1")
            say(len(re.findall(r"^[12]: ", both, re.M)) == 2, f"both are listed: {both!r}")
            began = time.monotonic()
            stop(name)
            t.join()
            say(re.search("(?m)" + STOPPED, box[0]) and time.monotonic() - began < 2.5,
                f"beside keeps, {name} stopped after {time.monotonic() - began:.1f} s: {box[0].strip()[-80:]!r}")
        out = r.run("core1")
        say(beside.thread.is_alive() and "keeps" in out and not out.startswith("1:"), f"keeps is left: {out!r}")
    say(exact("kept", beside.out) == 1, f"keeps: {beside.out!r}")


def many():
    """Starts and ends in one place while the other's program goes on."""
    began, done, ended = time.monotonic(), 0, [0, 0, 0]
    with Beside("native keeps 600") as beside:
        while done < args.runs:
            out = lines(p, ["native -m 64K hello", "native -m 128K read_sram", "native -m 128K doubles", "native -m 64K hello"] * 25, 300)
            for i, n in enumerate((exact("hello", out), exact("good", out), len(re.findall(r"^native: .*read_sram stopped: ", out, re.M)))):
                ended[i] += n
            done += 100
        took = time.monotonic() - began
        say(beside.thread.is_alive(), "keeps still runs: it ends at once if it lost anything")
        stop("keeps")
    say(ended == [done // 2, done // 4, done // 4], f"{ended} of {done} ended as they must beside keeps, in {took:.0f} s")
    say(re.search("(?m)" + STOPPED, beside.out) and "LOST" not in beside.out, f"keeps: {beside.out!r}")
    with Beside("native keeps 5") as beside:
        out = lines(p, ["native hello", "native read_sram"] * 20)
    say(exact("hello", out) == 20, f"{exact('hello', out)} of 20 beside a second keeps")
    say(exact("kept", beside.out) == 1, f"the second keeps: {beside.out!r}")


def waits():
    """One that computes without a call beside one that waits, and beside one that wants to begin."""
    for _ in range(3):
        with Beside("native sleeps for-ever", 1.0) as beside:
            t = threading.Thread(target=lambda: p.run("native loop", 60))
            t.start()
            time.sleep(1.0)
            began = time.monotonic()
            stop("sleeps")
            beside.thread.join(20)
            took = time.monotonic() - began
        say(re.search("(?m)" + STOPPED, beside.out) and took < 2, f"one that waits, stopped beside one that computes: {took:.1f} s")
        say("loop" in r.run("core1"), "the other one computes on")
        stop("loop")
        t.join()
    with Beside("native loop", 1.0):
        box = []
        t = threading.Thread(target=lambda: box.append(p.run("native hello", 60)))
        t.start()
        time.sleep(3.0)
        stop("loop")
        t.join()
    say("waiting for core 1:" in box[0] and "loop is computing" in box[0] and exact("hello", box[0]) == 1,
        f"one that has to wait to begin: {box[0]!r}")
    out = p.run("native hello | native ask", 30)
    say("can't be piped" in out and "[hello]" not in out and "nothing" in r.run("core1"), f"no pipe between two: {out!r}")


def questions():
    """Two from one shell, both with a question for `fg`."""
    p.write("native ask &\rnative ask &\r")
    time.sleep(2)
    p.drain(quiet=0.5, limit=4)
    out = r.run("core1")
    say(out.count("waiting for a line") == 2, f"two that ask: {out!r}")
    r.run("core1 stop 1")
    time.sleep(1.5)
    out = r.run("core1")
    say(out.count("waiting for a line") == 1, f"one was stopped, the other still asks: {out!r}")
    jobs = boardio.clean(p.run("jobs"))
    m = re.search(r"\[(\d)\][^\n]*(?:question|stopped)[^\n]*ask", jobs)
    say(m, f"its shell's jobs: {jobs!r}")
    r.run("core1 stop")
    time.sleep(1.5)
    p.drain(quiet=0.5, limit=4)
    say("nothing" in r.run("core1"), "both are gone")


def compile_():
    with Beside("native keeps 25") as beside:
        p.run("cc hello.c -o made", 60)
        say(exact("hello", p.run("native made", 60)) == 1, "compiled beside keeps, and runs")
    say(exact("kept", beside.out) == 1, f"keeps: {beside.out!r}")
    with Beside("cc hello.c -o made2", 0.5) as beside:
        out = p.run("cc hello.c -o made3", 60)
    say("not enough memory: " in out and "in one piece" in out, f"two compilers don't fit: {out!r}")
    say(exact("hello", p.run("native made2", 60)) == 1, "the first one finished")


have = [n for n in PROGRAMS if os.path.exists(f"{OUT}/{n}-O2")]
if len(have) < len(PROGRAMS):
    sys.exit(f"not built: {sorted(set(PROGRAMS) - set(have))} (this says how: --help)")
p, q, r = shell(args.user), shell(args.user), shell("root")
if "no such" not in p.run("ls two"):
    sys.exit("~/two is there already: from a run that was stopped? Remove it first")


def up():
    m = re.search(r"up (\d+)d (\d+):(\d+):(\d+)", r.run("uptime"))
    return sum(int(x) * y for x, y in zip(m.groups(), (86400, 3600, 60, 1)))


up0, clock0 = up(), time.monotonic()
p.run("mkdir two")
try:
    sftp([x for n in have for x in (f"put {OUT}/{n}-O2 two/{n}", f"chmod 755 two/{n}")] + [f"put {ROOT}/sdk/examples/hello.c two/hello.c"])
    p.run("cd two")
    q.run("cd two")
    print(r.run("version").strip().splitlines()[0])
    print("before:", " | ".join(x.strip() for x in r.run("mem").splitlines()[:3]))
    for step in STEPS:
        {"hostile": hostile, "many": many, "waits": waits, "questions": questions, "compile": compile_}[step]()
finally:
    for s in (p, q, r):
        s.close()
    p, r = shell(args.user), shell("root")
    for n in (2, 1):
        r.run(f"core1 stop {n}")
    time.sleep(1.5)
    say("nothing" in r.run("core1"), "core 1 is free")
    say(up() - up0 >= time.monotonic() - clock0 - 5, "the board didn't restart")
    print("after: ", " | ".join(x.strip() for x in r.run("mem").splitlines()[:3]))
    p.run("rm -r two")
    p.close()
    r.close()
sys.exit(bad != 0)
