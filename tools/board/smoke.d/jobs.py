# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# smoke.py module: background jobs (#652 phases 1-2, #716, #717; docs/design/jobs.md),
# docs/feature-review.md section 2 steps 17-23: `<line> &`, held output and its notice, `jobs`,
# `jobs -o`, `kill`, the refusals, Ctrl-Z and `bg`, a question that stops a job. Over SSH; the job that runs a while is a Lua loop (one script at a time: no other
# script may run meanwhile). What it doesn't do: the 16 KB limit and the console lock (by hand).

import re
import time

import boardio          # tools/board, on smoke.py's path

SECTION = "2"
DIR = "/smoke-jobs"
FILES = []
NEEDS_CARD = False      # no file is read or written: runs on a board without a card
USES_LUA = True         # its long job is a Lua loop: root's alone without a card (smoke.py)
WITHOUT_LUA = True      # on an image without it the long job is a ping, and what needs Lua is left out


# A notice comes at the prompt: over `ssh -T` (no terminal) the prompt can't be erased, so it
# follows the prompt on the same line.
NOTICE = r"^(?:" + boardio.PROMPT_RE + r")?"


def _all(out, patterns):
    missing = [p for p in patterns if not re.search(p, out, re.M)]
    return (not missing), "" if not missing else f"no match for {missing[0]!r}: {out[-300:]!r}"


def quick_job(ssh):
    """A job that ends at once: its notice and output follow the prompt."""
    out = ssh.run("echo smoke-bg &")
    out += "\n" + ssh.run("jobs")
    return _all(out, [r"^\[1\] echo smoke-bg$", NOTICE + r"\[1\] done: echo smoke-bg$", r"^smoke-bg$",
                      r"^no background jobs$"])


LOOP = "lua -e 'for i = 1, 300 do print(\"tick \" .. i) sos.sleep(100) end' &"
PING = "ping 1.1.1.1 60 &"


def long_job(ssh):
    """The line of a job that prints for 30 s or more, what `jobs` shows of it, and its output's lines."""
    if "this image has no Lua" in ssh.run("lua /x.lua"):
        return PING, r"ping 1\.1\.1\.1", [r"^ping 1\.1\.1\.1.*: ", r"seq=\d+"]
    return LOOP, "lua -e", [r"^tick 1$", r"^tick \d+$"]


def held_then_killed(ssh):
    """A job that prints for 30 s: nothing on screen while it runs, `jobs` lists it, `jobs -o`
    shows what it holds, `kill` stops it with its notice."""
    line, shown, prints = long_job(ssh)
    out = ssh.run(line)
    ok, why = _all(out, [r"^\[1\] " + shown])
    if not ok:
        return ok, why
    if re.search(prints[-1], ssh.run("version"), re.M):
        return False, "a background job's output reached the screen"
    ok, why = _all(ssh.run("jobs"), [r"^\[1\] running +\d+ s +" + shown,
                                     r"^ +\d+ bytes of output held$"])
    if not ok:
        return ok, why
    if line is PING:
        time.sleep(2)
    ok, why = _all(ssh.run("jobs -o %1", timeout=20), prints)
    if not ok:
        return ok, why
    out = ssh.run("kill %1", timeout=20)
    out += "\n" + ssh.run("jobs")
    return _all(out, [NOTICE + r"\[1\] killed: " + shown, r"^no background jobs$"])


def ctrl_z_then_bg(ssh):
    """Ctrl-Z stops a foreground job; `bg` runs it on; `kill` ends it."""
    line, shown, _ = long_job(ssh)
    out = ssh.run(line[:-2], keys="\x1a", keys_after=1.0)
    ok, why = _all(out, [r"^\[1\] stopped: " + shown])
    if not ok:
        return ok, why
    ok, why = _all(ssh.run("jobs"), [r"^\[1\] stopped +\d+ s +" + shown])
    if not ok:
        return ok, why
    ok, why = _all(ssh.run("bg"), [r"^\[1\] " + shown + r" .* &$"])
    if not ok:
        return ok, why
    out = ssh.run("kill %1", timeout=20)
    return _all(out, [NOTICE + r"\[1\] killed: " + shown])


def question_stops(ssh):
    """A job that asks in the background stops; `bg` refuses it; `kill` cancels its question."""
    if "this image has no Lua" in ssh.run("lua /x.lua"):
        return True, "left out: its question is Lua's prompt"
    out = ssh.run("lua &")
    out += "\n" + ssh.run("jobs")
    ok, why = _all(out, [NOTICE + r"\[1\] stopped: lua \(asks a question; 'fg %1'\)$",
                         r"^\[1\] stopped +\d+ s +lua +\(ID \d+\) +\(asks a question\)$"])
    if not ok:
        return ok, why
    ok, why = _all(ssh.run("bg"), [r"^bg: \[1\] asks a question: 'fg %1' answers it$"])
    if not ok:
        return ok, why
    out = ssh.run("kill %1", timeout=20)
    out += "\n" + ssh.run("jobs")
    return _all(out, [NOTICE + r"\[1\] killed: lua$", r"^no background jobs$"])


STEPS = [
    ("&: a quick job's notice", quick_job),
    ("&: held output, jobs, jobs -o, kill", held_then_killed),
    ("&: the pager refused", ("more /x &", [r"^&: more runs only in the foreground$"])),
    ("&: the editor refused", ("edit /x &", [r"^&: edit runs only in the foreground$"],
                                {"card_code": True, "built_in_edit": True})),
    ("kill: no such job", ("kill %3", [r"^kill: no job %3 in this shell \('jobs'\)$"])),
    ("Ctrl-Z, bg, kill", ctrl_z_then_bg),
    ("&: a question stops the job", question_stops),
]
