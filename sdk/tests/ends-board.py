#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""How native programs end on a board (docs/design/program-end.md section 6), about 6 minutes. By hand only.

    sdk/tests/ends-board.py --board <name> --who <who holds its slot> [--runs 1000] [<step>...]

The board needs an image with the test commands, and the user (--user, claude) must be allowed to run native programs.
Build the programs first: `just test-sdk`, or sdk/tests/programs.sh, sdk/tools/libc.sh and in_screen (this says how).

Steps, all of them if none is named: hostile, screen, after, flash, many, time. Files go to ~/ends and are removed
at the end; `flash` adds and removes the group `endstest` over and over. No flashing, no restart.
Exit status 0: every line was as it must be, the board never restarted, and core 1 was reset as often as --resets says (0).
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
ap.add_argument("--resets", type=int, default=0, help="how many resets of core 1 are right; -1: don't look")
ap.add_argument("steps", nargs="*")
args = ap.parse_args()
STEPS = args.steps or ["hostile", "screen", "after", "flash", "many", "time"]
board, HOST, why = boardio.pick_target(args.board)
why = why or boardio.slot_holder_check(args.who, board["name"])
if why:
    sys.exit(why)
KEY = [os.path.expanduser(x) for x in KEYS.get(args.user, [])]
OUT = os.path.join(ROOT, "sdk/out")
PROGRAMS = ["hello", "dirty", "read_sram", "run_data", "write_code", "write_flash", "deep_stack", "loop", "flood", "sleeps",
            "bad_calls", "bad_spans", "forged_return", "in_screen"]
bad = 0


def say(ok, text):
    global bad
    bad += not ok
    print(time.strftime("%H:%M:%S"), "ok  " if ok else "BAD ", text, flush=True)


def shell(user, tty=False):
    s = boardio.Ssh(HOST, user, KEY if user == args.user else ())
    if tty:
        s.close()
        s = boardio.Ssh(HOST, user, [*(KEY if user == args.user else ()), "-tt"])
    s.login()
    return s


def sftp(lines):
    p = subprocess.run(["sftp", *KEY, "-o", "BatchMode=yes", "-b", "-", f"{args.user}@{HOST}"],
                       input="\n".join(lines) + "\n", capture_output=True, text=True, timeout=120)
    if p.returncode:
        sys.exit("sftp: " + p.stderr.strip()[-300:])


def lines(s, what, timeout=120):
    """Many lines in one go, the board taking each when the one before has ended. Everything they said."""
    s.drain(quiet=0.1, limit=1)
    s.write("".join(w + "\r" for w in what) + "echo all-of-it-$((1))\r")
    return boardio.clean(s.wait_for(r"\nall-of-it[^\n]*\n(?:.*)$", timeout))


def number(s, line, pattern):
    m = re.search(pattern, s.run(line))
    if not m:
        sys.exit(f"{line}: no answer")
    return int(m.group(1))


p, r = shell(args.user), shell("root")
resets_now = lambda: number(r, "core1 resets", r"was reset (\d+) times")  # noqa: E731
FAULT = r"stopped: .*(at 0x|stack|memory)"
STOPPED = r"stopped"


def stopped_by_other(line, after=1.5, then=()):
    """Runs it, and `core1 stop` as root from beside, `then` right behind it in the same breath."""
    box = []
    t = threading.Thread(target=lambda: box.append(p.run(line, 60)))
    t.start()
    time.sleep(after)
    r.write("".join(x + "\r" for x in ("core1 stop", *then)))
    t.join()
    r.drain(quiet=0.4, limit=5)
    return box[0]


def fine(what):
    """The next one starts at once, finds nothing, and works."""
    out = lines(p, ["native dirty", "native hello"])
    say("clean" in out and "DIRTY" not in out and re.search(r"[Hh]ello", out), f"after {what}: the next ones")


def hostile():
    for name, want in (("read_sram", FAULT), ("run_data", FAULT), ("write_code", FAULT), ("write_flash", FAULT),
                       ("deep_stack", FAULT), ("bad_calls", "held"), ("bad_spans", ""), ("forged_return", "held")):
        out = p.run(f"native {name}", 60)
        say(re.search(want, out), f"{name}: {out.strip()[-110:]!r}")
        fine(name)
    for name in ("loop", "flood", "sleeps"):
        out = stopped_by_other(f"native {name} > /dev/null" if name == "flood" else f"native {name}")
        say(re.search(STOPPED, out), f"{name}: {out.strip()[-110:]!r}")
        fine(name)


def screen():
    t = shell(args.user, tty=True)
    t.run("cd ends")
    for how in ("exit", "fault", "loop"):
        if how == "loop":
            threading.Timer(3, lambda: r.write("core1 stop\r")).start()
        out = t.run(f"native in_screen {how}", 30, keys=" ", keys_after=1.0)
        say(how == "exit" or re.search("stopped", out), f"screen, {how}: {out.strip()[-110:]!r}")
        out = t.run("echo the-shell-is-back")
        say("the-shell-is-back" in out, f"screen, {how}: the shell's line")
        r.drain(quiet=0.4, limit=5)
        fine(f"the screen's {how}")
    t.close()


def after():
    """A script, a card job and the compiler, each straight after a program that faulted and one that was cut."""
    others = (("a script", 'lua -e "local s=0.5 for i=1,20000 do s=s+i*0.25 end print(s)"', r"50002500\.5"),
              ("a card job", "sha256sum hello", r"[0-9a-f]{64}"),
              ("floating point", "native doubles", r"."))
    for name, line, want in others:
        first = p.run(line, 60)
        say(re.search(want, first), f"{name}: {first.strip()[-80:]!r}")
        out = lines(p, ["native read_sram", line])
        say(first.strip() in out, f"{name}, after a fault")
        stopped_by_other("native loop")
        say(p.run(line, 60).strip() == first.strip(), f"{name}, after a cut")


def flash():
    """Settings are written while programs fault, and right after a ring."""
    writes = ["group add endstest", "group del endstest"]
    stop = threading.Event()

    def writer():
        w = shell("root")
        while not stop.is_set():
            lines(w, writes)
        w.close()
    t = threading.Thread(target=writer)
    t.start()
    n = 0
    for _ in range(6):
        out = lines(p, ["native read_sram", "native hello", "native deep_stack"] * 10)
        n += len(re.findall(r"stopped: ", out))
    stop.set()
    t.join()
    say(n == 120, f"{n} of 120 faults while settings were written")
    for i in range(10):
        out = stopped_by_other("native loop", 0.8 + i * 0.03, writes)
        say(re.search(STOPPED, out), f"cut {i}, then settings: {out.strip()[-80:]!r}")
    r.run("group del endstest")
    fine("those")


def many():
    """In turn: exits, faults, stopped at a call, now and then cut; while the card is written and SSH is used."""
    stop = threading.Event()

    def busy():
        b = shell(args.user)
        b.run("cd ends")
        while not stop.is_set():
            lines(b, ["cp doubles copy1", "cp copy1 copy2", "rm copy1 copy2", "ls"])
        b.close()
    t = threading.Thread(target=busy)
    t.start()
    done = ends = 0
    began = time.monotonic()
    while done < args.runs:
        out = lines(p, ["native -m 32K hello", "native -m 32K read_sram"] * 24, 300)
        ends += len(re.findall(r"[Hh]ello", out)) - out.count("K hello") + len(re.findall(r"stopped: ", out))
        ends += bool(re.search(STOPPED, stopped_by_other("native -m 32K sleeps", 0.3)))
        ends += bool(re.search(STOPPED, stopped_by_other("native -m 32K loop", 0.3)))
        done += 50
    stop.set()
    t.join()
    say(ends == done, f"{ends} of {done} ended as they must, in {time.monotonic() - began:.0f} s")
    fine("those")


def time_():
    """A start and an end, and a program that computes."""
    for name, line in (("hello", "native -m 32K hello"), ("doubles", "native -m 64K doubles")):
        took = []
        for _ in range(5):
            began = time.monotonic()
            lines(p, [line] * 40)
            took.append((time.monotonic() - began) / 40 * 1000)
        print(f"         {name}: {' '.join(f'{x:.1f}' for x in took)} ms each")


p.run("mkdir ends")
have = [n for n in [*PROGRAMS, "doubles"] if os.path.exists(f"{OUT}/{n}-O2")]
if len(have) < len(PROGRAMS) + 1:
    sys.exit(f"not built: {sorted({*PROGRAMS, 'doubles'} - set(have))}. in_screen: in sdk/, tools/libc.sh <tcc>, then "
             "tools/cc.sh <tcc> --libc -O2 tests/in_screen.c -o out/in_screen-O2")
sftp([x for n in have for x in (f"put {OUT}/{n}-O2 ends/{n}", f"chmod 755 ends/{n}")])
p.run("cd ends")
lines(p, ["native hello"])
up = lambda: r.run("uptime")  # noqa: E731
boots = lambda: number(r, "uptime", r"up (\d+)d") * 86400 + sum(  # noqa: E731
    int(x) * y for x, y in zip(re.search(r"up \d+d (\d+):(\d+):(\d+)", up()).groups(), (3600, 60, 1)))
up0, clock0, resets0 = boots(), time.monotonic(), resets_now()
print(r.run("version").strip())
print("before:", " | ".join(x.strip() for x in r.run("mem").splitlines()[:3]))
try:
    for step in STEPS:
        {"hostile": hostile, "screen": screen, "after": after, "flash": flash, "many": many, "time": time_}[step]()
finally:
    n = resets_now() - resets0
    say(args.resets < 0 or n == args.resets, f"core 1 was reset {n} times")
    say(boots() - up0 >= time.monotonic() - clock0 - 5, "the board didn't restart")
    print("after: ", " | ".join(x.strip() for x in r.run("mem").splitlines()[:3]))
    p.run("cd ..")
    p.run("rm -r ends")
    p.close()
    r.close()
sys.exit(bad != 0)
