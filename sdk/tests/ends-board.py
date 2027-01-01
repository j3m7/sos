#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""How native programs and scripts end on a board (docs/design/program-end.md section 6), about 11 minutes. By hand only.

    sdk/tests/ends-board.py --board <name> --who <who holds its slot> [--runs 1000] [<step>...]

The board needs an image with the test commands, and the user (--user, claude) must be allowed to run native programs.
Build the programs first: `just test-sdk`, or sdk/tests/programs.sh, sdk/tools/libc.sh, in_screen and ways (this says how).

Steps, all of them if none is named: hostile, ways, spins, two, scripts, screen, after, flash, many, time. Files go to ~/ends and are removed
at the end; `flash` changes the time zone over and over and puts the old one back. No flashing, no restart.
Exit status 0: every line was as it must be, the board never restarted, and core 1 was reset as often as --resets says (0).
"""
import argparse
import contextlib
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
ap.add_argument("--stop", action="store_true", help="end at the first line that isn't as it must be")
ap.add_argument("--programs", help="the directory they are in, if not sdk/out: those of another form, or another compiler")
ap.add_argument("steps", nargs="*")
args = ap.parse_args()
STEPS = args.steps or ["hostile", "ways", "spins", "two", "scripts", "screen", "after", "flash", "many", "time"]
board, HOST, why = boardio.pick_target(args.board)
why = why or boardio.slot_holder_check(args.who, board["name"])
if why:
    sys.exit(why)
KEY = [os.path.expanduser(x) for x in KEYS.get(args.user, [])]
OUT = args.programs or os.path.join(ROOT, "sdk/out")
made = lambda n: f"{OUT}/{n}.elf" if n == "ways" else f"{OUT}/{n}-O2"      # GCC's, and our compiler's  # noqa: E731
PROGRAMS = ["hello", "dirty", "read_sram", "run_data", "write_code", "write_constant", "write_flash", "deep_stack", "loop", "flood",
            "sleeps", "bad_calls", "bad_spans", "bad_shared", "false_use", "stack_in_code", "forged_return", "gap_read", "gap_write_low", "gap_calls", "own_stack", "own_stack_low", "in_screen", "ways"]
bad = 0


def say(ok, text):
    global bad
    bad += not ok
    print(time.strftime("%H:%M:%S"), "ok  " if ok else "BAD ", text, flush=True)
    if args.stop and not ok:
        args.stop = False               # (the clean-up still says what it finds)
        raise SystemExit("stopped at the first one that isn't as it must be")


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
    """Many lines, as many at a time as the board keeps while a job runs (256 bytes), so that nothing waits for this PC
    between them. Everything they said."""
    said, what = "", list(what)
    while what:
        part = [what.pop(0)]
        while what and sum(len(w) + 1 for w in [*part, what[0]]) < 220:
            part.append(what.pop(0))
        s.drain(quiet=0.05, limit=1)
        s.write("".join(w + "\r" for w in [*part, "echo all-of-it"]))
        said += boardio.clean(s.wait_for(r"\nall-of-it\r?\n[^\n]*$", timeout))
    return said


def number(s, line, pattern):
    m = re.search(pattern, s.run(line))
    if not m:
        sys.exit(f"{line}: no answer")
    return int(m.group(1))


p, r = shell(args.user), shell("root")
resets_now = lambda: 0 if args.resets < 0 else number(r, "core1 resets", r"was reset (\d+) times")  # noqa: E731
FAULT = r"native: .*stopped: .*(at 0x|stack|memory)"
STOPPED = r"^native: .*stopped"


def running():
    """The numbers `ps` gives, the newest last."""
    return re.findall(r"^ *(\d+)  \S", r.run("ps"), re.M)


def stopped_by_other(line, after=1.5, then=(), both=False):
    """Runs it, and `kill` as root from beside, `then` right behind it in the same breath."""
    box = []
    t = threading.Thread(target=lambda: box.append(p.run(line, 60)))
    t.start()
    time.sleep(after)
    r.write("".join(x + "\r" for x in (f"kill {' '.join(running())}", *then)))
    t.join()
    said = boardio.clean(r.drain(quiet=0.8 if then else 0.4, limit=8))
    out = box[0] if box else "(no answer)"
    return (out, said) if both else out


# With no more memory than they need: beside two scripts of 2 MB the free PSRAM can lie in pieces that are smaller than what a program
# gets that says nothing (1 MB of heap, and its data), and one that gets none is refused. `dirty` has 1.6 MB of its own.
DIRTY, HELLO, WAYS = "native -m 1700K dirty", "native -m 64K hello", "native -m 64K ways"


def exact(line, out):
    """How often the board printed just this line (not its echo, not an error with the word in it)."""
    return len(re.findall(rf"^{re.escape(line)}$", out, re.M))


def fine(what):
    """The next one starts at once, finds nothing, and works."""
    out = lines(p, [DIRTY, HELLO])
    good = exact("clean", out) == 1 and exact("hello", out) == 1
    if not good:                        # (first: with --stop the line below is the last)
        print("         memory:", " | ".join(x.strip() for x in r.run("mem").splitlines()[:3]), flush=True)
    say(good, f"after {what}: the next ones{'' if good else f': {out.strip()[-600:]!r}'}")


class Beside:
    """Lines sent over and over by a session of its own while the test runs. Each round must match every one of `wants`."""

    def __init__(self, user, what, wants, first=()):
        self.user, self.what, self.wants, self.first = user, what, wants, first
        self.stop, self.rounds, self.wrong = threading.Event(), 0, ""
        self.thread = threading.Thread(target=self.work, daemon=True)

    def work(self):
        try:
            s = shell(self.user)
            for x in self.first:
                s.run(x)
            while not self.stop.is_set():
                out = lines(s, self.what)
                if not all(re.search(w, out, re.M) for w in self.wants):
                    self.wrong = out[-300:]
                    break
                self.rounds += 1
            s.close()
        except Exception as e:          # it is said by __exit__
            self.wrong = repr(e)

    def __enter__(self):
        self.thread.start()
        return self

    def __exit__(self, *_):
        self.stop.set()
        self.thread.join(150)
        say(not self.wrong and self.rounds > 1 and not self.thread.is_alive(),
            f"beside it, {self.rounds} rounds of {self.what[0]!r} and the like {self.wrong!r}")


def hostile():
    for name, want in (("read_sram", FAULT), ("run_data", FAULT), ("write_code", FAULT), ("write_constant", FAULT), ("write_flash", FAULT),
                       ("deep_stack", FAULT), ("bad_calls", r"^held$"), ("bad_shared", r"^held$"), ("false_use", r"^held$"), ("stack_in_code", FAULT), ("bad_spans", None), ("forged_return", r"^held$"),
                       ("gap_read", FAULT), ("gap_write_low", FAULT), ("gap_calls", r"^clean$"), ("own_stack", r"^held$"), ("own_stack_low", FAULT)):
        out = p.run(f"time native {name}", 60)
        failed = "(failed)" in out
        good = failed and re.search(want, out) if want == FAULT else not failed and re.search(want or "time: ", out, re.M)
        say(good, f"{name}: {out.strip().splitlines()[0][-110:]!r}{' (failed)' if failed else ''}")
        fine(name)
    for name in ("loop", "flood", "sleeps"):
        out = stopped_by_other(f"native {name} > flooded" if name == "flood" else f"native {name}")
        say(re.search("(?m)" + STOPPED, out), f"{name}: {out.strip()[-110:]!r}")
        fine(name)


# Core 0's stack, its variables, core 1's own stack, the flash, the ROM, the chip's registers and the processor's, no memory.
PLACES = ["0x20081f00", "0x20002000", "0x20080f00", "0x10001000", "0x100", "0x40010000", "0xd0000100", "0xe000ed00",
          "0xe0080010", "0xf0000000", "0xfffffff8"]


SUM = ("lua -e \"local s,x=0.5,1.0 for i=1,300000 do x=(x*1.0000001+i/3.0)/1.5 s=s+x-i*0.1 end "
       "print(string.format('%.17g',s))\"")       # doubles, all the time


def alone():
    m = re.search(r"^-?\d\S*$", p.run(SUM, 120), re.M)
    if not m:
        raise SystemExit("doubles in a script: no result")
    return m[0]


def ways():
    """Odd stack pointers and instructions (ways.c), then the same beside another program and two scripts with doubles."""
    def one(line, want=None):
        out = p.run(f"time {WAYS} {line}", 60)
        failed = "(failed)" in out
        good = not failed and exact("held", out) == 1 if want else failed and re.search("(?m)" + STOPPED, out) and "GOT OUT" not in out
        say(good, f"ways {line}: {' '.join(re.findall('^native: .*|^held|^WRONG|^GOT OUT', out, re.M))[-110:]!r}")

    want = [rf"^{re.escape(alone())}$"]
    for beside in (False, True):
        with contextlib.ExitStack() as others:
            if beside:
                # Two sessions, as the board has four shells: one script all the time, another in turns with a program.
                others.enter_context(Beside(args.user, [SUM], want))
                others.enter_context(Beside(args.user, [SUM, *[HELLO] * 5], [*want, r"^hello$"], ["cd ends"]))
            for at in PLACES:
                for how in ("svc", "udf", "bkpt", "bxns", "load"):
                    one(f"sp {at} {how}")
                    if not beside:
                        one(f"sp {at} {how} plain")
                fine(f"a stack at {at}")
            for name in ("undefined", "bad_return", "nonsecure", "nonsecure_call", "vlstm_outside", "doubles_other", "pins",
                         "redundancy", "write 0xe0080000", "write 0xe0080004", "read 0xe0080004", "write 0xe000ed08",
                         "write 0x18000000", "read 0x14000000", "write 0x14000000"):       # the cache's upkeep, the flash past it
                one(name)
                fine(name)
            out = p.run(f"{WAYS} vlstm_odd", 60)     # the architecture leaves open what it does: the next ones must be fine
            say(re.search("(?m)" + STOPPED + "|^GOT OUT$", out), f"ways vlstm_odd: {out.strip()[-110:]!r}")
            fine("vlstm_odd")
            one("doubles_left")
            one("doubles_new", "held")
            fine("doubles_left")
            for name in ("vlstm", "vlstm_now", "vlldm_ones", "many", "half", "doubles_kept", "events", "masks"):
                one(name, "held")
            fine("those")


def spins():
    """Those that then do nothing of their own, until `kill`."""
    for what in [*(f"sp {at} spin" for at in PLACES), "vlstm_spin"]:      # nothing of its own happens: a tick or the bell finds it
        out = stopped_by_other(f"{WAYS} {what}", 0.5)
        say(re.search("(?m)" + STOPPED, out), f"ways {what}: {out.strip()[-110:]!r}")
    fine("those")


def two():
    """Two scripts at once, each half way through an operation on doubles when the other's turn comes."""
    want = alone()
    with Beside(args.user, [SUM], [rf"^{re.escape(want)}$"]):
        n = sum(exact(want, p.run(SUM, 120)) for _ in range(20))
    say(n == 20, f"doubles in two scripts at once: {n} of 20 as alone, {want}")


GOOD = ('lua -e "local s=0.5 for i=1,2000 do s=s+i*0.25 end print(s)"', "500250.5")


def scripts():
    """The test image's own programs in a script's box (`core1 user`), then Lua's ends, each followed by a good script."""
    names = r.run("core1 user list").split()
    say(len(names) > 30, f"{len(names)} programs for a script's box")
    for name in names:
        out = r.run(f"core1 user {name}", 60)
        line = out.strip().splitlines()[-1] if out.strip() else ""
        good = re.search(rf"^OK +{re.escape(name)}:", out, re.M) and exact(GOOD[1], lines(p, [GOOD[0]])) == 1
        say(good, f"in the box, {name}: {line[-120:]!r}")
    for name, line, want in (("an error", "lua -e \"error('no')\"", r"^lua: .*no"),
                             ("a loop", 'lua -e "while true do end"', r"^lua: .*interrupted"),
                             ("a sleep", 'lua -e "sos.sleep(100000)"', r"^lua: .*interrupted"),
                             ("a long call", "lua -e \"print(('a'):rep(9999):find(('.-'):rep(9)..'b'))\"", r"^lua: .*interrupted"),
                             ("no memory", "lua -e \"local t={} for i=1,1e9 do t[i]=('x'):rep(9999)..i end\"", r"^lua: .*memory")):
        out = p.run(line, 60) if name in ("an error", "no memory") else stopped_by_other(line)
        good = re.search("(?m)" + want, out) and exact(GOOD[1], lines(p, [GOOD[0]])) == 1
        say(good, f"a script with {name}: {out.strip()[-110:]!r}")
        fine(f"a script with {name}")
    for how in ("bss", "block", "stack", "arena", "code", "overflow", "panic", "assert", "canary", "undefined",
                "irq"):                 # the last in a tick
        out = lines(p, [f"lua -e \"print(sos.fault('{how}'))\"", GOOD[0]])
        say(re.search(r"^lua: .*stopped: ", out, re.M) and exact(GOOD[1], out) == 1,
            f"Lua, its C code at fault, {how}: {' '.join(re.findall('^lua: .*', out, re.M))[-120:]!r}")
    out = stopped_by_other("lua -e \"sos.fault('hang')\"")   # in C code that never looks: cut off 10 s after the stop
    say("it was cut off" in out and exact(GOOD[1], lines(p, [GOOD[0]])) == 1, f"Lua, cut off: {out.strip()[-120:]!r}")
    fine("a cut script")
    out = lines(p, [GOOD[0], "native -m 64K hello", "native -m 64K read_sram"] * 100, 300)
    n = exact(GOOD[1], out), exact("hello", out), len(re.findall(r"^native: .*stopped: ", out, re.M))
    say(n == (100, 100, 100), f"scripts and programs in turn: {n} of 100 each")


def screen():
    t = shell(args.user, tty=True)
    try:
        t.run("cd ends")
        for how in ("exit", "fault", "loop"):
            timer = threading.Timer(3, lambda: r.write(f"kill {' '.join(running())}\r"))
            if how == "loop":
                timer.start()
            out = t.run(f"time native in_screen {how}", 30)
            failed = "(failed)" in out
            say(not failed and "time: " in out if how == "exit" else failed and re.search(FAULT if how == "fault" else "stopped", out),
                f"screen, {how}: {out.strip()[-160:]!r}")
            out = t.run("echo the-shell-is-back")
            say(exact("the-shell-is-back", out) == 1, f"screen, {how}: the shell's line")
            r.drain(quiet=0.4, limit=5)
            fine(f"the screen's {how}")
    finally:
        t.close()


def after():
    """A script, a card job, doubles and the compiler, each straight after a program that faulted and one that was cut."""
    lua = "local s=0.5 for i=1,20000 do s=s+i*0.25 end print(s)"
    others = [("a script", f'lua -e "{lua}"', r"^50002500\.5$"), ("a card job", "sha256sum hello", r"[0-9a-f]{64}"),
              ("doubles", "native doubles", r"^good$")]
    if "(native)" in p.run("which cc"):
        others.append(("the compiler", "cc hello.c -o made", None))
    else:
        say(False, "no cc on this board")
    for name, line, want in others:
        def right(out):
            if want:
                return re.search(want, out, re.M)
            made = lines(p, ["native made", "rm made"])
            return exact("hello", made) == 1
        say(right(p.run(line, 120)), f"{name}, before")
        out = lines(p, ["native read_sram", line])
        say(re.search(FAULT, out) and right(out), f"{name}, after a fault")
        cut = stopped_by_other("native loop")
        out = p.run(line, 120)
        say(re.search("(?m)" + STOPPED, cut) and right(out), f"{name}, after a cut")


# A setting that is one value, and that nothing but the clock's display goes by.
ZONES = (["timectl zone Asia/Tokyo", "timectl zone America/Denver"], [r"^zone: +Asia/Tokyo", r"^zone: +America/Denver"])


def zone():
    """The time zone as it is saved, name and rule; and whether the card's zones have just that rule for it."""
    out = r.run("timectl zone")
    m = re.search(r"^zone: +(\S+)\s+rule: +(\S+)", out, re.M)
    return (m[1], m[2]) if m else None, "on the card" in out and "its rule for" not in out and "it has no zone" not in out


def flash():
    """Settings are written while programs fault, and right after a ring."""
    faults = hellos = 0
    with Beside("root", *ZONES):
        for _ in range(3):
            out = lines(p, ["native read_sram", "native hello", "native deep_stack"] * 10)
            faults += len(re.findall(r"^native: .*stopped: ", out, re.M))
            hellos += exact("hello", out)
    say(faults == 60 and hellos == 30, f"{faults} of 60 faults and {hellos} of 30 others while settings were written")
    for i in range(10):
        out, wrote = stopped_by_other("native loop", 0.8 + i * 0.03, ZONES[0], True)
        say(re.search("(?m)" + STOPPED, out) and all(re.search(w, wrote, re.M) for w in ZONES[1]), f"cut {i}, settings right behind it")
    fine("those")


def many():
    """In turn: exits, faults, stopped at a call, now and then cut; while the card is written and SSH is used."""
    done = ends = 0
    began = time.monotonic()
    load = ["cp doubles copy1", "cp copy1 copy2", "sha256sum doubles copy2", "rm copy1 copy2"]
    with Beside(args.user, load, [r"([0-9a-f]{64})[^\n]*\n\1"], ["cd ends"]):
        while done < args.runs:
            out = lines(p, ["native -m 64K hello", "native -m 64K read_sram"] * 24, 300)
            ends += exact("hello", out) + len(re.findall(r"^native: .*stopped: ", out, re.M))
            ends += bool(re.search("(?m)" + STOPPED, stopped_by_other("native -m 64K sleeps", 0.3)))
            ends += bool(re.search("(?m)" + STOPPED, stopped_by_other("native -m 64K loop", 0.3)))
            done += 50
    say(ends == done, f"{ends} of {done} ended as they must, in {time.monotonic() - began:.0f} s")
    fine("those")


def time_():
    """A start and an end, one more with floating point, and the compiler. In ms, five rounds of each."""
    for name, line, n in (("a script", GOOD[0], 20), ("hello", "native -m 64K hello", 40), ("doubles", "native -m 128K doubles", 40),
                          ("the compiler", "cc hello.c -o made", 2)):
        took = []
        for _ in range(5):
            began = time.monotonic()
            out = lines(p, [line] * n)
            took.append((time.monotonic() - began) / n * 1000)
            if "native: " in out:
                say(False, f"{name}: {out[-200:]!r}")
        print(f"         {name}: {' '.join(f'{x:.1f}' for x in took)} ms each")


have = [n for n in [*PROGRAMS, "doubles"] if os.path.exists(made(n))]
if len(have) < len(PROGRAMS) + 1:
    sys.exit(f"not built: {sorted({*PROGRAMS, 'doubles'} - set(have))}. in_screen: in sdk/, tools/libc.sh <tcc>, then "
             "tools/cc.sh <tcc> --libc -O2 tests/in_screen.c -o out/in_screen-O2; ways: tools/gcc.sh -O2 tests/ways.c -o out/ways.elf")
up = lambda: r.run("uptime")  # noqa: E731
boots = lambda: number(r, "uptime", r"up (\d+)d") * 86400 + sum(  # noqa: E731
    int(x) * y for x, y in zip(re.search(r"up \d+d (\d+):(\d+):(\d+)", up()).groups(), (3600, 60, 1)))
if "no such" not in p.run("ls ends"):
    sys.exit("~/ends is there already: from a run that was stopped? Remove it first")
zone0, comes_back = zone()
if "flash" in STEPS and not (zone0 and comes_back):
    sys.exit(f"`flash` changes the time zone, and couldn't put this one back as it is: {zone0}")
up0, clock0, resets0 = boots(), time.monotonic(), resets_now()
p.run("mkdir ends")
try:
    sftp([x for n in have for x in (f"put {made(n)} ends/{n}", f"chmod 755 ends/{n}")])
    sftp([f"put {ROOT}/sdk/examples/hello.c ends/hello.c"])
    p.run("cd ends")
    lines(p, ["native hello"])
    print(r.run("version").strip().splitlines()[0])
    print("before:", " | ".join(x.strip() for x in r.run("mem").splitlines()[:3]))
    for step in STEPS:
        {"hostile": hostile, "ways": ways, "spins": spins, "two": two, "scripts": scripts, "screen": screen, "after": after, "flash": flash, "many": many, "time": time_}[step]()
finally:
    p.close()                           # and new sessions, whatever these two were in the middle of
    r.close()
    p, r = shell(args.user), shell("root")
    for n in running():
        r.run(f"kill {n}")
    if "flash" in STEPS:
        r.run(f"timectl zone {zone0[0]}")
        say(zone()[0] == zone0, f"the time zone is as before: {' '.join(zone0)}")
    n = resets_now() - resets0
    say(args.resets < 0 or n == args.resets, f"core 1 was reset {n} times" if args.resets >= 0 else "resets not looked at")
    n = 0 if args.resets < 0 else number(r, "core1 resets", r"; (\d+) tasks began without")
    say(n == 0, f"{n} tasks began without core 1's stack limit")
    say(boots() - up0 >= time.monotonic() - clock0 - 5, "the board didn't restart")
    print("after: ", " | ".join(x.strip() for x in r.run("mem").splitlines()[:3]))
    p.run("rm -r ends")
    p.close()
    r.close()
sys.exit(bad != 0)
