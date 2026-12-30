#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""tools/board/beside.py against a board in memory: a good board passes, and each thing that can go wrong on a bad one is noticed.
And the watcher script itself, where there is a Lua 5.5: with each of its checks spoiled it must fail."""

import argparse
import contextlib
import importlib.util
import io
import os
import re
import shutil
import subprocess
import sys
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
spec = importlib.util.spec_from_file_location("beside", os.path.join(ROOT, "tools/board/beside.py"))
b = importlib.util.module_from_spec(spec)
spec.loader.exec_module(b)
PROMPT = "claude@sos> "
KEPT = "kept: 120 rounds, 0 wrong, longest gap 31 ms, core 0 12 ms\n"


class Board:
    """Time that only passes when somebody waits, what runs on core 1, and what is wrong with this board (`fault`)."""

    def __init__(self, fault="", kept=KEPT):
        self.fault, self.kept, self.time, self.next, self.jobs, self.resets, self.booted = fault, kept, 1000.0, 100, {}, 0, 0.0
        self.health = "PASS"
        self.ran = []

    def clock(self):
        return self.time

    def sleep(self, s):
        self.time += s

    def connect(self, _user):
        return Session(self)


class Session:
    def __init__(self, board):
        self.b, self.job = board, None

    def drain(self, **_):
        return ""

    def close(self):
        pass

    def write(self, text):
        """A line that takes a while: how it ends is known when it starts, or at a `kill`."""
        line, b_ = text.strip(), self.b
        if self.job and self.job["line"] == "lua" and self.job["end"] is None:      # typed at Lua's prompt
            may = "read_at" in line and "0x20020000" in line or b_.fault == "own" and "write_at" in line
            self.job["said"] = "got-through\ttrue\n> " if may else ""
            if not may:
                self.job.update(end=b_.time, out="" if text == "\x04\r" else "lua: stopped: bad memory access\n")
            return
        b_.next += 1
        self.job = {"id": b_.next, "line": line, "end": None, "out": ""}
        b_.jobs[b_.next] = self.job
        b_.ran.append(line)
        timed = line.startswith("time ")
        if "keeps" in line or "watch" in line:
            self.job.update(end=b_.time + int(re.search(r" (\d+)", line.replace("512K", ""))[1]), out=b_.kept)
        elif "sos.fault" in line and "hang" not in line or "got-through" in line and "sos.fault" not in line:
            through = b_.fault == "through" and "write_at" in line or "sos.fault" not in line
            self.job.update(end=b_.time + 0.2, out="got-through\tfalse\ntime: 0.2 s\n" if through else
                            "lua: x.lua stopped: bad memory access at 0x20001234\ntime: 0.2 s (failed)\n")
            if b_.fault == "reset" and "bss" in line:
                b_.resets += 1
            if b_.fault == "restart" and "bss" in line:
                b_.booted = b_.time
            if b_.fault == "neighbour" and "bss" in line:
                for n in [n for n, j in b_.jobs.items() if j is not self.job and "keeps" in j["line"]]:
                    b_.jobs[n].update(end=b_.time)
            if b_.fault == "health":
                b_.health = "FAIL"
        elif "nests" in line or "memory." in line:
            self.job.update(end=b_.time + 3, out=("way 2 got through\ntime: 3 s (failed)\n" if b_.fault == "nests" else "held\ntime: 3 s\n"))
        elif "files.lua" in line:
            n = 5 if b_.fault == "files" and any("files.lua" in x for x in b_.ran[:-1]) else 6
            self.job["out"] = "" if b_.fault == "silent" else f"open {n}\n"
        assert timed or line == "lua" or "keeps" in line or "watch" in line

    def wait_for(self, pattern, timeout):
        j, b_ = self.job, self.b
        if j["line"] == "lua" and j["end"] is None:     # at Lua's prompt
            if "> " not in pattern:
                raise b.boardio.Error("timed out")
            return "\n" + j.get("said", "> ")
        if j["end"] is None or j["end"] > b_.time + timeout:
            raise b.boardio.Error("timed out")
        b_.time = max(b_.time, j["end"])
        b_.jobs.pop(j["id"], None)
        return j["line"] + "\n" + j["out"] + PROMPT

    def run(self, line, timeout=30):
        b_ = self.b
        b_.time += 0.1
        for n in [n for n, j in b_.jobs.items() if j["end"] is not None and j["end"] <= b_.time]:
            del b_.jobs[n]
        if line == "ps":
            return "   ID USER WHAT\n" + "".join(f"  {n}  claude  {j['line']}\n" for n, j in b_.jobs.items())
        if line == "uptime":
            up = int(b_.time - b_.booted)
            return f"up {up // 86400}d {up // 3600 % 24}:{up // 60 % 60:02}:{up % 60:02}"
        if line == "core1 resets":
            return f"core 1 was reset {b_.resets} times"
        if line == "health":
            return f"heap      PASS  fine\ncore1     WARN  a script\nstorage   {b_.health}  x\n"
        if line == "core1 places":
            return "".join(f"{n} {part} 0x{at:x} 0x{at + 0x400:x}\n" for n, j in b_.jobs.items()
                           for part, at in (("stack", 0x20010000), ("arena", 0x11000000), ("answers", 0x20020000), ("private", 0x20030000)))
        if line.startswith("kill "):
            j = b_.jobs[int(line[5:])]
            how = "stopped: bad memory access" if b_.fault == "crash" else "hadn't ended: it was cut off" if "hang" in j["line"] else "the script was stopped ('kill')"
            swallowed = b_.fault == "swallowed" and "stubborn.py" in j["line"]
            said = f"lua: {how}"
            if ".py" in j["line"]:              # as the board's Python says it, unless the script caught it
                said = ("python: interrupted" if "stubborn" in j["line"] else "python: Traceback (most recent call last):\n"
                        '  File "x.py", line 6, in <module>\nKeyboardInterrupt: ')
            j.update(end=b_.time + (9 if swallowed or b_.fault == "late" else 0.3 if "hang" not in j["line"] else 10),
                     out=j["out"] + said + "\ntime: 2 s (failed)\n")
            return "stopping"
        if "keeps" in line:
            b_.time += 1
            return b_.kept
        return ""


def go(board, watch="script", steps=None, **more):
    args = argparse.Namespace(**{"watch": watch, "user": "claude", "python": False, "spoil": None, "near_s": 170, **more})
    said = io.StringIO()
    with contextlib.redirect_stdout(said):
        run = b.Run(board.connect, args, board.clock, board.sleep)
        try:
            run.steps(steps or (["faults", "ends"] if watch == "none" else ["faults", "near", "own", "ends", "python"]))
        except b.boardio.Error as e:
            run.say(False, str(e))
        run.clean()
    return [x[8:].strip() for x in said.getvalue().splitlines() if " BAD " in x], said.getvalue(), board


class Runs(unittest.TestCase):
    def test_a_good_board(self):
        for watch in ("none", "program", "script", "both"):
            bad, said, board = go(Board(), watch)
            self.assertEqual(bad, [], watch)
            self.assertEqual("write_at" in said, watch != "none")
            self.assertFalse(board.jobs)
            self.assertLess(board.time, 1000 + 600)             # ten minutes in all

    def test_what_a_neighbour_is_tried_with(self):
        ran = " ".join(go(Board(), "script", ["near"])[2].ran)
        for at in ("0x20010000", "0x20010200", "0x200103fc", "0x15000000"):
            for how in ("read_at", "write_at", "run_at"):
                self.assertIn(f"'{how}', {at})", ran)

    def test_each_failure_is_noticed(self):
        for fault, step, word in (("through", "near", "IT GOT THROUGH"), ("reset", "faults", "was reset 1 times"),
                                  ("restart", "faults", "didn't restart"), ("neighbour", "faults", "still watching"),
                                  ("late", "ends", "only after"), ("nests", "ends", "nests"), ("files", "ends", "files"), ("crash", "ends", "not ended by"), ("silent", "ends", "how many files"),
                                  ("own", "own", "own, write_at answers"),
                                  ("swallowed", "python", "stubborn.py: only after"),
                                  ("health", "faults", "storage FAIL")):
            bad = go(Board(fault), "script", [step])[0]
            self.assertTrue(any(word in x for x in bad), (fault, bad))
        self.assertTrue(any("IT GOT THROUGH" in x for x in go(Board(), "none", ["through"])[0]))

    def test_each_watcher_is_judged(self):
        for kept, word in (("LOST doubles: 5 rounds, 1 wrong, longest gap 1 ms, core 0 1 ms\n", "LOST doubles"),
                           (KEPT.replace("gap 31", "gap 350"), "stayed away for 350"),
                           (KEPT.replace("core 0 12", "core 0 60000"), "kept it waiting for 60000"), (KEPT.replace("120", "3"), "only 3 rounds"),
                           ("lua: stopped\n", "no last line")):
            for watch in ("none", "script", "both"):
                bad = go(Board(kept=kept), watch, ["faults"])[0]
                self.assertTrue(any(word in x for x in bad), (kept, watch, bad))

    def test_a_step_without_a_neighbour_is_refused(self):
        tool = [sys.executable, os.path.join(ROOT, "tools/board/beside.py"), "--who", "x"]
        for more in (["--watch", "none", "near"], ["--watch", "program", "--spoil", "hash"], ["--watch", "none", "nonsense"]):
            self.assertEqual(subprocess.run([*tool, *more], capture_output=True, timeout=60).returncode, 2, more)

    def test_no_neighbours_are_a_failure(self):
        self.assertEqual(b.parse_places("core1: usage\n"), {})
        self.assertEqual(b.parse_places(" 101 stack 20010000 20018000\n101 arena 0x11000000 0x11000000\n"), {101: {"stack": (0x20010000, 0x20018000)}})


class Watchers(unittest.TestCase):
    SPOILS = ("memory", "whole", "double", "wait", "file")

    def each(self, *command):
        def one(*more, gap_ms=60000):               # a busy PC keeps it waiting too
            p = subprocess.run([*command, "1", *more], capture_output=True, text=True, timeout=60)
            return p.returncode, b.judge_watch(p.stdout, gap_ms)
        self.assertEqual(one(), (0, ""))
        for spoil in self.SPOILS:
            status, why = one(spoil)
            self.assertTrue(status and why.startswith("LOST"), (spoil, status, why))
        self.assertIn("stayed away", one("turn", gap_ms=340)[1])

    def test_lua(self):
        lua = os.environ.get("LUA") or shutil.which("lua")
        if not lua or "5.5" not in subprocess.run([lua, "-v"], capture_output=True, text=True).stdout:
            self.skipTest("no Lua 5.5")
        self.each(lua, os.path.join(ROOT, "tests/scripts-beside/keeps.lua"))

    def test_python(self):
        self.each(sys.executable, os.path.join(ROOT, "tests/scripts-beside/keeps.py"))


if __name__ == "__main__":
    unittest.main()
