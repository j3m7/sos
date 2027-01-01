#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""Two programs, and four, at once on a board (docs/design/two-programs.md sections 8 and 11), about 8 minutes. By hand only.

    sdk/tests/two-board.py --board <name> --who <who holds its slot> [--runs 1000] [<step>...]

The user (--user, claude) must be allowed to run native programs, and `cc` be on the board. Build the programs first:
`just test-sdk`, or sdk/tests/programs.sh. The screens need in_screen as well, which
ends-board.py says how to build. Steps, all if none is named: hostile, many, waits, questions, screens, turns, four, cron, compile, ps.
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
STEPS = args.steps or ["hostile", "many", "waits", "questions", "screens", "turns", "four", "cron", "compile", "ps"]
board, HOST, why = boardio.pick_target(args.board)
why = why or boardio.slot_holder_check(args.who, board["name"])
if why:
    sys.exit(why)
KEY = [os.path.expanduser(x) for x in KEYS.get(args.user, [])]
OUT = os.path.join(ROOT, "sdk/out")
PROGRAMS = ["hello", "read_sram", "run_data", "write_code", "write_flash", "deep_stack", "loop", "flood", "sleeps", "bad_calls",
            "bad_spans", "forged_return", "dirty", "doubles", "ask", "keeps", "spins", "in_screen"]
FAULT = r"native: .*stopped: .*(at 0x|stack|memory)"
STOPPED = r"^native: .*stopped"
bad = 0


def say(ok, text):
    global bad
    bad += not ok
    print(time.strftime("%H:%M:%S"), "ok  " if ok else "BAD ", text, flush=True)


def shell(user, *more):
    s = boardio.Ssh(HOST, user, [*(KEY if user == args.user else ()), *more])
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


def rows(s):
    """`ps` in that session: a dictionary for each row, by its number."""
    out = s.run("ps")
    head = re.search(r"^ *ID .*WHAT", out, re.M)
    if not head:
        return {}
    found = {}
    for line in out[head.end():].splitlines():
        m = re.match(r" *(\d+)  (\S+) +(\S+(?: %\d)?) +(\w+) +(\S+) +(\S+) +(-|(?:[\d.]+ (?:\w+ )?of )?[\d.]+ \w+)  (.*)", line)
        if m:
            found[int(m[1])] = dict(zip(("user", "where", "state", "age", "cpu", "memory", "what"), m.groups()[1:]))
    return found


def one(s, what):
    return next(((n, x) for n, x in rows(s).items() if what in x["what"]), (0, {}))


def stop(name, last=False):
    """`kill` for the program with this name; `last`: the later one of two."""
    found = [n for n, x in rows(r).items() if x["what"].endswith("/" + name)]
    if not found:
        return f"not listed: {rows(r)}"
    return r.run(f"kill {found[-1 if last else 0]}")


def free():
    return "nothing runs" in r.run("ps")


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
            both = rows(r)
            say(len(both) == 2, f"both are listed: {both}")
            began = time.monotonic()
            stop(name)
            t.join()
            say(re.search("(?m)" + STOPPED, box[0]) and time.monotonic() - began < 2.5,
                f"beside keeps, {name} stopped after {time.monotonic() - began:.1f} s: {box[0].strip()[-80:]!r}")
        out = rows(r)
        say(beside.thread.is_alive() and "keeps" in str(out) and len(out) == 1, f"keeps is left: {out}")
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
        say("loop" in str(rows(r)), "the other one computes on")
        stop("loop")
        t.join()
    with Beside("native loop", 1.0):
        began = time.monotonic()
        out = lines(p, ["native hello"] * 10)
        took = (time.monotonic() - began) * 100
        stop("loop")
    began = time.monotonic()
    out += lines(p, ["native hello"] * 10)
    say(exact("hello", out) == 20, f"ten start beside one that computes: {took:.0f} ms each, alone {(time.monotonic() - began) * 100:.0f}")
    with Beside("native loop", 1.0):            # both compute: each has its turns
        t = threading.Thread(target=lambda: p.run("native loop", 60))
        t.start()
        time.sleep(1.5)
        for n in (2, 1):
            began = time.monotonic()
            stop("loop", n == 2)
            time.sleep(1.2)
        t.join()
    say(free(), "two that compute are both stopped")
    out = p.run("native hello | native ask", 30)
    say("can't be piped" in out and "[hello]" not in out and free(), f"no pipe between two: {out!r}")


def questions():
    """Two from one shell, both with a question for `fg`."""
    p.write("native ask &\rnative ask &\r")
    time.sleep(2)
    p.drain(quiet=0.5, limit=4)
    out = [x["state"] for x in rows(r).values()]
    say(out == ["asks"] * 2, f"two that ask: {out}")
    stop("ask")
    time.sleep(1.5)
    out = [x["state"] for x in rows(r).values()]
    say(out == ["asks"], f"one was stopped, the other still asks: {out}")
    jobs = boardio.clean(p.run("jobs"))
    m = re.search(r"\[(\d)\][^\n]*(?:question|stopped)[^\n]*ask", jobs)
    say(m, f"its shell's jobs: {jobs!r}")
    stop("ask")
    time.sleep(1.5)
    p.drain(quiet=0.5, limit=4)
    say(free(), "both are gone")


def screens():
    """Two full screens in two sessions: each has its own keys, and the end of one leaves the other's."""
    global q
    q.close()                                   # the board has four sessions
    a, b = shell(args.user, "-tt"), shell(args.user, "-tt")
    ends = {
        "q": (lambda s, name: s.write("q"), r"is done"),
        "Ctrl-\\": (lambda s, name: s.write("\x1c"), r"stopped|\^\\"),
        "kill": (lambda s, name: stop("in_screen", True), r"stopped"),
    }

    def opens(s, name):
        s.write(f"native in_screen keys {name}\r")
        return s.wait_for(name + r" got -, 0", 10)

    def types(s, name, key, n):
        s.write(key)
        return s.wait_for(rf"{name} got {key}, {n}(?!\d)", 5)
    try:
        for s in (a, b):
            s.run("cd two")
        for how, (end, words) in ends.items():
            opens(a, "ann")
            opens(b, "bob")
            both = rows(r)
            say(len(both) == 2, f"two screens: {both}")
            saw = ["", ""]
            for i in range(1, 11):
                saw[0] += types(a, "ann", "abcdefghij"[i - 1], i)
                saw[1] += types(b, "bob", "ABCDEFGHIJ"[i - 1], i)
            say("bob" not in saw[0] and "ann" not in saw[1] and not re.search(r"got [A-J]", saw[0]) and not re.search(r"got [a-j]", saw[1]),
                "ten keys each, and each its own")
            end(b, "bob")
            said = b.wait_for(boardio.PROMPT_RE + "$", 10)
            out = b.run("echo the-shell-is-back")
            say("the-shell-is-back" in out and re.search(words, said), f"bob's ended by {how}, and the shell is back")
            types(a, "ann", "k", 11)
            opens(b, "bob")                         # beside ann's again
            types(b, "bob", "z", 1)
            types(a, "ann", "l", 12)
            a.write("q")
            a.wait_for(r"ann is done", 10)
            types(b, "bob", "y", 2)
            b.write("q")
            b.wait_for(r"bob is done", 10)
        opens(a, "ann")
        b.write("native in_screen fault\r")
        b.wait_for(FAULT, 10)
        types(a, "ann", "m", 1)
        say(True, "one faults in its screen, the other goes on")
        b.write("native in_screen loop\r")         # it computes: ann waits, and is there again after it
        time.sleep(1.5)
        a.write("n")
        stop("in_screen", True)
        a.wait_for(r"ann got n, 2", 10)
        say(True, "one computes in its screen and is stopped, the other goes on")
        a.write("q")
        a.wait_for(r"ann is done", 10)
    except boardio.Error as e:
        say(False, f"screens: {e}")
    finally:
        a.close()
        b.close()
        time.sleep(2)
        q = shell(args.user)
        q.run("cd two")
    say(free(), "both are gone")


def turns():
    """What one that only computes loses to the other, and what a key waits beside it."""
    def spins():
        m = re.search(r"^ms (\d+)", p.run("native spins", 60), re.M)
        return int(m.group(1)) if m else 0

    alone = sorted(spins() for _ in range(3))[1]
    say(alone > 1000, f"computes alone: {alone} ms")
    # The second: 27 to 76 % for the same code, with where the linker puts it in flash (2026-12-29).
    for line, name, most in (("native sleeps for-ever", "one that waits", 1.02), ("native sleeps", "one that sleeps 50 us at a time", 1.9),
                             ("native loop", "one that computes too", 2.2)):
        with Beside(line):
            took = spins()
            stop(line.split()[1])
        say((1.7 if "loop" in line else 0.98) * alone < took < alone * most, f"beside {name}: {took} ms, {took / alone * 100 - 100:+.1f} %")
    global q
    q.close()
    a = shell(args.user, "-tt")
    try:
        a.run("cd two")
        for line in (None, "native loop"):
            t = threading.Thread(target=lambda: p.run(line, 60))
            if line:
                t.start()
                time.sleep(1)
            a.write("native in_screen keys ann\r")
            a.wait_for(r"ann got -, 0", 10)
            waits = []
            for i in range(1, 41):
                began = time.monotonic()
                a.write("abcdefgh"[i % 8])
                a.wait_for(rf"ann got {'abcdefgh'[i % 8]}, {i}(?!\d)", 10)
                waits.append((time.monotonic() - began) * 1000)
                time.sleep(0.05)
            a.write("q")
            a.wait_for(r"ann is done", 10)
            if line:
                stop("loop")
                t.join()
            waits.sort()
            say(waits[20] < 100, f"a key {'beside one that computes' if line else 'alone'}: {waits[20]:.0f} ms in the middle, {waits[36]:.0f} for the slowest tenth, {waits[-1]:.0f} at most")
    except boardio.Error as e:
        say(False, f"turns: {e}")
    finally:
        a.close()
        time.sleep(1)
        q = shell(args.user)
        q.run("cd two")


def four():
    """As many as there are places: none disturbs another, a fifth is refused, and an end makes room.

    Each says that it needs 256 KB: of those that say nothing, 2 MB each, only three fit."""
    with Beside("native -m 256K keeps 20"):
        for i in range(3):
            p.run(f"native -m 256K keeps 12 > kept{i} &")
        time.sleep(1)
        say(len(rows(r)) == 4, f"four run: {rows(r)}")
        out = p.run("native -m 256K hello")
        say("no place for another program" in out, f"a fifth is refused: {out.strip()!r}")
        time.sleep(13)
        out = p.run("cat kept0 kept1 kept2")
        say(exact("kept", out) == 3, f"three keep: {out.strip()!r}")
        for i in range(3):
            p.run(f"native -m 256K loop > kept{i} &")
        time.sleep(1)
        ids = [n for n, x in rows(r).items() if x["what"].endswith("/loop")]
        say(len(ids) == 3, f"three compute beside it: {ids}")
        r.run(f"kill {ids[1]}")
        time.sleep(1.5)
        left = [n for n, x in rows(r).items() if x["what"].endswith("/loop")]
        say(left == [ids[0], ids[2]], f"the middle one was stopped: {left}")
        say(exact("hello", p.run("native -m 256K hello", 20)) == 1, "and there is room for another")
        for n in left:
            r.run(f"kill {n}")
        time.sleep(1.5)
    with Beside("native -m 256K keeps 20"):                 # it wakes every millisecond or so
        for i in range(2):
            p.run(f"native -m 256K spins 40 > kept{i} &")
        time.sleep(15)
        took = [int(x) for x in re.findall(r"^ms (\d+)", p.run("cat kept0 kept1"), re.M)]
        say(len(took) == 2 and max(took) < 1.25 * min(took), f"two compute beside one that wakes all the time, in equal parts: {took} ms")
    say(free(), "all are gone")


def cron():
    """An entry's program starts beside one that runs, and is skipped beside four."""
    out = p.run("cron add every 6h -- native -m 256K two/hello")
    m = re.search(r"entry (\d+)", out)
    if not m:
        say(False, f"cron add: {out!r}")
        return
    n = m.group(1)
    try:
        with Beside("native -m 256K keeps 20"):
            p.run(f"cron run {n}")
            time.sleep(4)
            out = p.run("cat /home/%s/cron.log" % args.user)
            say(exact(f"cron {n}: hello", out) == 1, f"cron's beside keeps: {out.strip()[-120:]!r}")
            said = [p.run(f"native -m 256K sleeps for-ever > slept{i} &") for i in range(3)]
            time.sleep(1)
            say(len(rows(r)) == 4, f"four run: {said}")
            r.run(f"cron run {n}")
            time.sleep(3)
            for _ in range(3):
                stop("sleeps")
            time.sleep(1.5)
            out = p.run("cron")
            say("core 1" in out, f"skipped beside four: {out.strip()[-200:]!r}")
            p.run(f"cron run {n}")
            time.sleep(4)
            out = p.run("cat /home/%s/cron.log" % args.user)
            say("core 1" not in p.run("cron") and exact(f"cron {n}: hello", out) == 2, f"it runs again once a place is free: {out.strip()[-160:]!r}")
        with Beside("native loop"):                 # one that only computes doesn't keep it out
            p.run(f"cron run {n}")
            time.sleep(4)
            out = p.run("cat /home/%s/cron.log" % args.user)
            say(exact(f"cron {n}: hello", out) == 3, f"cron's beside one that computes: {out.strip()[-160:]!r}")
            stop("loop")
    finally:
        p.run(f"cron del {n}")
        p.run("rm /home/%s/cron.log" % args.user)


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
def seconds(cpu):
    return float(cpu[:-1]) if re.fullmatch(r"[\d.]+s", cpu or "") else -1


def ps():
    """`ps`: the states, the times, the numbers and who sees the path."""
    say("nothing runs" in r.run("ps"), "ps with nothing")
    with Beside("native loop"):                     # alone, it has one turn without an end
        n, a = one(r, "/loop")
        began = time.monotonic()
        time.sleep(4)
        m, b = one(r, "/loop")
        took = time.monotonic() - began
        say(n == m >= 100 and a["state"] == b["state"] == "runs" and abs(seconds(b["cpu"]) - seconds(a["cpu"]) - took) < 0.5,
            f"computes alone: {a} and {took:.1f} s later {b}")
        t = threading.Thread(target=lambda: p.run("native sleeps for-ever", 60))
        t.start()
        time.sleep(3)
        all_ = rows(r)
        k, w = one(r, "/sleeps")
        say(len(all_) == 2 and k > n and w["state"] == "waits" and seconds(w["cpu"]) < 0.3, f"one that waits: {k} {w}")
        say(w["user"] == args.user and w["where"].isdigit() and w["where"] != b["where"], f"each in its session: {all_}")
        say(all_[n]["what"].endswith("/loop"), "root sees another's path")
        stop("sleeps")
        t.join()
        t = threading.Thread(target=lambda: p.run("native ask", 60))
        t.start()
        time.sleep(1.5)
        k2, w = one(r, "/ask")
        say(k2 > k and w["state"] == "asks", f"one that asks: {k2} {w}")
        stop("ask")
        t.join()
        stop("loop")
    r.run("cd /home/%s/two" % args.user)
    p.run("native loop &")                          # in the background
    time.sleep(1)
    n, a = one(p, "/loop")
    say(re.fullmatch(r"\d+ %1", a.get("where", "")), f"a job: {n} {a}")
    p.run("kill %1")
    time.sleep(1.5)
    box = []
    t = threading.Thread(target=lambda: box.append(r.run("lua -e 'while true do end'", 60)))
    t.start()                                       # root's, which others see without its text
    time.sleep(3)
    mine = list(rows(p).values())
    say(len(mine) == 1 and mine[0]["user"] == "root" and mine[0]["what"] == "lua -e" and mine[0]["state"] == "runs" and
        1.5 < seconds(mine[0]["cpu"]) < 4 and "while" not in str(mine), f"root's script, as {args.user} sees it: {mine}")
    second = shell("root")
    say("while true" in str(rows(second)), f"and root: {rows(second)}")
    for n in rows(second):
        second.run(f"kill {n}")
    t.join()
    t = threading.Thread(target=lambda: box.append(r.run("sd health", 60)))
    t.start()                                       # a card job: it may be over before one sees it
    seen = {str(x) for _ in range(8) for x in rows(second).values()}
    t.join()
    print("      a card job, if it was seen:", seen, flush=True)
    second.close()
    out = p.run("cron add every 6h -- native two/sleeps for-ever")
    m = re.search(r"entry (\d+)", out)
    if m:
        p.run(f"cron run {m[1]}")
        time.sleep(3)
        n, a = one(p, "/sleeps")
        say(a.get("where") == "cron", f"cron's: {n} {a}")
        stop("sleeps")
        time.sleep(1.5)
        p.run(f"cron del {m[1]}")
    else:
        say(False, f"cron add: {out!r}")
    say("nothing runs" in r.run("ps"), "ps with nothing, at the end")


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
        {"hostile": hostile, "many": many, "waits": waits, "questions": questions, "screens": screens, "turns": turns, "four": four, "cron": cron, "compile": compile_, "ps": ps}[step]()
finally:
    for s in (p, q, r):
        s.close()
    p, r = shell(args.user), shell("root")
    for n in rows(r):
        r.run(f"kill {n}")
    time.sleep(1.5)
    say(free(), "core 1 is free")
    say(up() - up0 >= time.monotonic() - clock0 - 5, "the board didn't restart")
    print("after: ", " | ".join(x.strip() for x in r.run("mem").splitlines()[:3]))
    p.run("rm -r two")
    p.close()
    r.close()
sys.exit(bad != 0)
