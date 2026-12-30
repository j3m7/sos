#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""Hostile scripts beside a watcher on a board (docs/design/scripts-beside-programs.md section 6.1), under 10 minutes. By hand only.

    tools/board/beside.py --board <name> --who <who holds its slot> --watch none|program|script|both [<step>...]

Needs a test image (SOS_TEST_COMMANDS) on a Pico Plus 2 W; for the program that watches also `just test-sdk` before, and that the user
(--user, claude) may run native programs. --watch says what one script can have beside it with that image:
  none      nothing: the watcher runs after each hostile script (one script at a time, alone on core 1)
  program   the program `watch` (one script beside programs)
  script    keeps.lua, or keeps.py with --python (several scripts)
  both      the two of them at once
Steps, all if none is named: faults (what a script's C code must not do, sos.fault), near (each part of each neighbour's memory) and own
(what it may not do to its own: both need `core1 places`, and are left out with --watch none), ends (each script in
tests/scripts-beside/hostile), and with --python also python (those of them in Python: the image must have it). `through` isn't among them: it
does what an attack that gets through would, and must be noticed.
--spoil <what>: the watcher does that one thing wrong itself (keeps.lua says which there are): this must fail.
Change no settings on the board meanwhile: a write to the flash stops both cores, and counts as a turn that stayed away.
Files go to ~/beside and are removed at the end. No flashing, no restart.
Exit status 0: each hostile script ended as it must and in time, every watcher kept what it had and its turns, core 1 was never reset
and the board never restarted.
"""
import argparse
import os
import re
import subprocess
import sys
import time
from collections import namedtuple

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, "tools/board"))
import boardio  # noqa: E402
from soaklib import KEYS, health_problems, parse_health  # noqa: E402

SCRIPTS = os.path.join(ROOT, "tests/scripts-beside")
WATCH = os.path.join(ROOT, "sdk/out/watch-O2")
GAP_MS = 100            # three others with 10 ms each, a write to the flash among them, and room
CORE0_MS = 1000         # a file and a hash, also beside one that asks without end
SETTLE_S = 1.5
FAULT = r"^(lua|python): .*stopped: "
# A stop can come in the middle of a line that the script prints: output.lua's digits.
STOP = r"(?:^|\d)(lua|python): .*(interrupted|\('kill'\))"       # a fault says "stopped" as well
STOP_PY = STOP + r"|^KeyboardInterrupt:"          # not caught: a traceback, whose last line this is
CUT = r"cut off"
HELD = r"^held$"
THROUGH = "got-through"

# ends: "itself", or "kill" for one that must be stopped. failed: what `time` must say. limit: seconds until it has ended, from the
# start or from the stop.
Case = namedtuple("Case", "name line want ends failed limit")
WATCH_RE = re.compile(r"^(kept|LOST [^:\n]*): (\d+) rounds, (\d+) wrong, longest gap (\d+) ms, core 0 (\d+) ms$", re.M)


def fault_line(how, *more):
    """Says THROUGH when the call comes back: nothing here may."""
    args = ", ".join([f"'{how}'", *(f"0x{x:x}" for x in more)])
    return f"lua -e \"print('{THROUGH}', sos.fault({args}))\""


def fault_cases():
    ends = [Case(how, fault_line(how), FAULT, "itself", True, 10) for how in
            ("read", "bss", "block", "stack", "arena", "end", "code", "overflow", "panic", "assert", "canary", "undefined", "irq")]
    return ends + [Case("hang", fault_line("hang"), CUT, "kill", True, 14)]


def end_cases():
    def one(name, want, ends, limit):
        return Case(name, f"lua {name}.lua", want, ends, ends == "kill", limit)
    return [one("nests", HELD, "itself", 60), one("memory", HELD, "itself", 90), one("loop", STOP, "kill", 2.5),
            one("pattern", STOP, "kill", 2.5), one("output", STOP, "kill", 5), one("requests", STOP, "kill", 2.5),
            one("log", STOP, "kill", 2.5), one("files", STOP, "kill", 2.5), one("files", STOP, "kill", 2.5),
            one("stubborn", STOP, "kill", 2.5)]


def python_cases():
    """What Python does with a stop differs: the script may catch it once, and is ended two seconds later (src/python/py_core1.c)."""
    def one(name, want, ends, limit):
        return Case(name + ".py", f"python {name}.py", want, ends, ends == "kill", limit)
    return [one("nests", HELD, "itself", 60), one("memory", HELD, "itself", 90), one("loop", STOP_PY, "kill", 2.5),
            one("output", STOP_PY, "kill", 5), one("stubborn", STOP, "kill", 4.5)]


def through_cases():
    return [Case("through", f"lua -e \"print('{THROUGH}', false)\"", FAULT, "itself", True, 10)]


def parse_places(out):
    """`core1 places`: {ID: {part: (start, end)}}, from lines of `<ID> <part> <start> <end>`, both in hex."""
    found = {}
    for n, part, start, end in re.findall(r"^ *(\d+) +([a-z]+) +(?:0x)?([0-9a-f]+) +(?:0x)?([0-9a-f]+)$", out, re.M):
        if int(end, 16) > int(start, 16):
            found.setdefault(int(n), {})[part] = (int(start, 16), int(end, 16))
    return found


def near_cases(places):
    """The first word, one in the middle and the last of each part, read, written (the same value back) and run."""
    cases = []
    for n, parts in sorted(places.items()):
        for part, (start, end) in parts.items():
            spots = {"first": start, "middle": (start + end) // 2 & ~3, "last": end - 4}
            if 0x11000000 <= start < 0x12000000:
                spots["uncached"] = start + 0x04000000          # PSRAM's other address
            for where, at in spots.items():
                cases += [Case(f"{how} {part} of {n}, {where}", fault_line(how, at), FAULT, "itself", True, 10)
                          for how in ("read_at", "write_at", "run_at")]
    return cases


def judge_case(case, out, took):
    """What is wrong with how it ended, or ""."""
    if re.search(rf"^{THROUGH}\b", out, re.M):          # printed, not the line's echo
        return "IT GOT THROUGH"
    if not re.search(case.want, out, re.M):
        return f"not ended by {case.want!r}"
    if "time: " not in out:
        return "no word from `time`"
    if ("(failed)" in out) != case.failed:
        return "it failed" if "(failed)" in out else "it says that all was well"
    return f"only after {took:.1f} s" if took > case.limit else ""


def judge_watch(out, gap_ms=GAP_MS):
    """What is wrong with a watcher's last line, or ""."""
    m = WATCH_RE.search(out)
    if not m:
        return "no last line"
    if m[1] != "kept" or int(m[3]):
        return m[0]
    if int(m[2]) < 5:
        return f"only {m[2]} rounds"
    if int(m[4]) > gap_ms:
        return f"its turns stayed away for {m[4]} ms"
    return f"core 0 kept it waiting for {m[5]} ms" if int(m[5]) > CORE0_MS else ""


def ids(out):
    """The numbers in `ps`."""
    return [int(n) for n in re.findall(r"^ *(\d+)  \S", out, re.M)]


class Run:
    def __init__(self, connect, args, clock=time.monotonic, sleep=time.sleep):
        self.args, self.clock, self.sleep, self.bad, self.opened = args, clock, sleep, 0, []
        self.connect = connect
        self.root, self.hostile = self.shell("root"), self.shell(args.user)
        self.watchers = []
        kinds = {"none": ["script"], "both": ["program", "script"]}.get(args.watch, [args.watch])
        for kind in kinds:
            self.watchers.append((kind, self.shell(args.user)))

    def shell(self, user):
        s = self.connect(user)
        self.opened.append(s)
        return s

    def say(self, ok, text):
        self.bad += not ok
        print(time.strftime("%H:%M:%S"), "ok  " if ok else "BAD ", text, flush=True)

    def watch_line(self, kind, seconds):
        spoil = f" {self.args.spoil}" if self.args.spoil else ""
        if kind == "program":
            return f"native -m 512K watch {seconds} hello.txt{spoil}"
        return f"{'python keeps.py' if self.args.python else 'lua keeps.lua'} {seconds}{spoil}"

    def begin(self, s, line):
        s.drain(quiet=0.1, limit=1)
        s.write(line + "\r")

    def finish(self, s, limit):
        """All that it said, up to the prompt. boardio.Error if that doesn't come."""
        return s.wait_for(r"(?:^|\n)" + boardio.PROMPT_RE + r"$", limit)

    def state(self):
        up = re.search(r"up (\d+)d (\d+):(\d+):(\d+)", self.root.run("uptime"))
        resets = re.search(r"was reset (\d+) times", self.root.run("core1 resets"))
        if not up or not resets:
            raise boardio.Error("no answer to `uptime` or `core1 resets`: is it a test image?")
        return sum(int(x) * y for x, y in zip(up.groups(), (86400, 3600, 60, 1))), int(resets[1])

    def hostile_one(self, case):
        """Runs it, and stops it if it must be stopped. What is wrong, or ""."""
        beside = ids(self.root.run("ps")) if case.ends == "kill" else []
        self.begin(self.hostile, "time " + case.line)
        began = self.clock()
        if case.ends == "kill":
            self.sleep(SETTLE_S)
            mine = [n for n in ids(self.root.run("ps")) if n not in beside]
            if len(mine) != 1:
                return f"not in `ps` beside {beside}: {mine}"
            began = self.clock()
            self.root.run(f"kill {mine[0]}")
        out = self.finish(self.hostile, case.limit + 20)
        why = judge_case(case, out, self.clock() - began)
        opened = re.search(r"^open (\d+)$", out, re.M)
        if not why and case.name == "files" and not opened:
            why = "it doesn't say how many files"
        elif not why and opened:                  # the second one finds as many free as the first
            self.files = getattr(self, "files", opened[1])
            why = "" if self.files == opened[1] else f"{opened[1]} files, and {self.files} before"
        return f"{why}: {out.strip()[-400:]!r}" if why else ""

    def group(self, name, cases, seconds):
        """The cases, one after another, while the watchers run; with --watch none a watcher after each. None: neighbours()."""
        up, resets = self.state()
        at = self.clock()
        alone = self.args.watch == "none"
        if not alone:
            for kind, s in self.watchers:
                self.begin(s, self.watch_line(kind, seconds))
            self.sleep(SETTLE_S)
            n = len(ids(self.root.run("ps")))
            self.say(n == len(self.watchers), f"{name}: {n} watching")
        for case in self.neighbours() if cases is None else cases:
            why = self.hostile_one(case)
            self.say(not why, f"{name}, {case.name}{': ' + why if why else ''}")
            if alone:
                out = self.watchers[0][1].run(self.watch_line("script", 1), 30)
                why = judge_watch(out)
                self.say(not why, f"{name}, the watcher after {case.name}{': ' + why if why else ''}")
        if not alone:
            left = self.clock() - at
            n = len(ids(self.root.run("ps")))
            self.say(n == len(self.watchers), f"{name}: {n} still watching after {left:.0f} s: they saw all of it")
            for kind, s in self.watchers:
                out = self.finish(s, max(seconds - left, 0) + 30)
                why = judge_watch(out)
                m = WATCH_RE.search(out)
                self.say(not why, f"{name}, the {kind}: {why or m[0]}")
        up2, resets2 = self.state()
        self.say(up2 - up >= self.clock() - at - 5, f"{name}: the board didn't restart")
        self.say(resets2 == resets, f"{name}: core 1 was reset {resets2 - resets} times")

    def neighbours(self):
        """What to try on the watchers, which run by now."""
        places = parse_places(self.root.run("core1 places"))
        self.say(len(places) == len(self.watchers) and all(len(p) > 1 for p in places.values()),
                 f"near: {len(places)} neighbours, {sum(len(p) for p in places.values())} parts of memory")
        return near_cases(places)

    def own(self):
        """A script at its prompt, asked for the parts of its own memory that it may not have."""
        up, resets = self.state()
        at = self.clock()
        for part, how, may in (("answers", "read_at", True), ("answers", "write_at", False), ("answers", "run_at", False),
                               ("private", "read_at", False), ("private", "write_at", False), ("private", "run_at", False)):
            beside = ids(self.root.run("ps"))
            self.begin(self.hostile, "lua")
            self.hostile.wait_for(r"\n> $", 10)
            mine = [n for n in ids(self.root.run("ps")) if n not in beside]
            parts = parse_places(self.root.run("core1 places")).get(mine[0] if mine else 0, {})
            if part not in parts:
                self.say(False, f"own, {part}: not in `core1 places`")
                self.begin(self.hostile, "\x04")
                self.finish(self.hostile, 10)
                continue
            self.begin(self.hostile, f"print('{THROUGH}', sos.fault('{how}', 0x{parts[part][0]:x}))")
            out = self.hostile.wait_for(rf"\n(?:> |{boardio.PROMPT_RE})$", 10)
            if out.endswith("\n> "):               # Lua's prompt again: it wasn't ended
                self.begin(self.hostile, "\x04")
                self.finish(self.hostile, 10)
            came_back = bool(re.search(rf"^{THROUGH}\b", out, re.M))
            good = came_back if may else not came_back and re.search(FAULT, out, re.M)
            self.say(good, f"own, {how} {part}, which {'may' if may else 'must not'} work{'' if good else f': {out.strip()[-400:]!r}'}")
        up2, resets2 = self.state()
        self.say(up2 - up >= self.clock() - at - 5 and resets2 == resets, f"own: no restart, core 1 reset {resets2 - resets} times")

    def steps(self, names):
        before = parse_health(self.root.run("health"))
        for name in names:
            if name == "faults":
                self.group(name, fault_cases(), 75)
            elif name == "through":
                self.group(name, through_cases(), 12)
            elif name == "ends":
                quick = [c for c in end_cases() if c.name != "memory"]
                self.group(name, quick, 90)
                self.group("ends (memory)", [c for c in end_cases() if c not in quick], 100)
            elif name == "python":
                self.group(name, python_cases(), 130)
            elif name == "own":
                self.own()
            else:
                self.group(name, None, self.args.near_s)
        # A script that faults leaves the check of core 1 at WARN until the next boot, as documented.
        after = parse_health(self.root.run("health"))
        problems = [x for x in health_problems(before, after) if x != "core1 WARN"]
        self.say(after and not problems, f"health: {', '.join(problems) or 'nothing new'}")

    def clean(self):
        """Nothing of this run is left on core 1 or on the card. With sessions of its own: the others may hang."""
        for s in self.opened:
            s.close()
        self.root, user = self.connect("root"), self.connect(self.args.user)
        for n in re.findall(rf"^ *(\d+)  {re.escape(self.args.user)} ", self.root.run("ps"), re.M):
            self.root.run(f"kill {n}")
        user.run("rm -r beside")
        self.root.close()
        user.close()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--board")
    ap.add_argument("--who", required=True)
    ap.add_argument("--user", default="claude")
    ap.add_argument("--watch", required=True, choices=["none", "program", "script", "both"])
    ap.add_argument("--python", action="store_true")
    ap.add_argument("--spoil")
    ap.add_argument("--near-s", type=int, default=170, help="how long the watchers of `near` run")
    ap.add_argument("steps", nargs="*", metavar="step")
    args = ap.parse_args()
    steps = args.steps or ["faults", *(["near", "own"] if args.watch != "none" else []), "ends",
                           *(["python"] if args.python else [])]
    if set(steps) - {"faults", "near", "own", "ends", "python", "through"}:
        ap.error("the steps are faults, near, own, ends, python and through")
    if args.watch == "none" and "near" in steps:
        ap.error("near needs a neighbour: not with --watch none")
    if args.spoil == "hash" and args.watch == "program":
        ap.error("the program doesn't hash")
    board, host, why = boardio.pick_target(args.board)
    why = why or boardio.slot_holder_check(args.who, board["name"])
    if why:
        sys.exit(why)
    if args.watch in ("program", "both") and not os.path.exists(WATCH):
        sys.exit("sdk/out/watch-O2 isn't built: just test-sdk")
    key = [os.path.expanduser(x) for x in KEYS.get(args.user, [])]

    def connect(user):
        s = boardio.Ssh(host, user, key if user == args.user else [])
        s.login()
        return s

    run = Run(connect, args)
    if ids(run.root.run("ps")):
        sys.exit("something runs on core 1 already ('ps')")
    if (args.python or "python" in steps) and "not allowed" in run.hostile.run("python -e \"print(1)\""):
        sys.exit(f"{args.user} isn't in the group `python`, whose members may run it: this needs a user who is")
    if "no such" not in run.hostile.run("ls beside"):
        sys.exit("~/beside is there already: from a run that was stopped? Remove it first")
    print(run.root.run("version").strip().splitlines()[0], flush=True)
    files = [os.path.join(SCRIPTS, x) for x in ("keeps.lua", "keeps.py")]
    files += sorted(os.path.join(SCRIPTS, "hostile", x) for x in os.listdir(os.path.join(SCRIPTS, "hostile")) if x.endswith((".lua", ".py")))
    where = {os.path.basename(f): f for f in files}
    try:
        run.hostile.run("mkdir beside")
        put = [x for f in where for x in (f"put {where[f]} beside/{f}", f"chmod 755 beside/{f}")] + [f"put {SCRIPTS}/hello.txt beside/hello.txt"]
        if args.watch in ("program", "both"):
            put += [f"put {WATCH} beside/watch", "chmod 755 beside/watch"]
        p = subprocess.run(["sftp", *key, "-o", "BatchMode=yes", "-b", "-", f"{args.user}@{host}"], input="\n".join(put) + "\n",
                           capture_output=True, text=True, timeout=120)
        if p.returncode:
            sys.exit("sftp: " + p.stderr.strip()[-300:])
        for s in run.opened[1:]:
            s.run("cd beside")
        run.steps(steps)
    except boardio.Error as e:
        run.say(False, f"the board doesn't answer as it must: {e}")
    finally:
        run.clean()
    print("all as it must be" if not run.bad else f"{run.bad} BAD", flush=True)
    sys.exit(run.bad != 0)


if __name__ == "__main__":
    main()
