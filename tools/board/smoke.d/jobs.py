# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# smoke.py module: background jobs (#652 phase 1, #716; docs/design/jobs.md), docs/feature-review.md
# section 2 steps 17-21: `<line> &`, held output and its notice, `jobs`, `jobs -o`, `kill`, and the
# refusals. Over SSH; the job that runs a while is a Lua loop (one script at a time: no other
# script may run meanwhile). What it doesn't do: the 16 KB limit and the console lock (by hand).

import re

SECTION = "2"
DIR = "/smoke-jobs"
FILES = []


# A notice comes at the prompt: over `ssh -T` (no terminal) the prompt can't be erased, so it
# follows "sos> " on the same line.
NOTICE = r"^(?:sos> )?"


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


def held_then_killed(ssh):
    """A job that prints for 30 s: nothing on screen while it runs, `jobs` lists it, `jobs -o`
    shows what it holds, `kill` stops it with its notice."""
    out = ssh.run(LOOP)
    ok, why = _all(out, [r"^\[1\] lua -e"])
    if not ok:
        return ok, why
    if re.search(r"^tick ", ssh.run("version"), re.M):
        return False, "a background job's output reached the screen"
    ok, why = _all(ssh.run("jobs"), [r"^\[1\] running +\d+ s +lua -e",
                                     r"^ +\d+ bytes of output held$"])
    if not ok:
        return ok, why
    ok, why = _all(ssh.run("jobs -o %1", timeout=20), [r"^tick 1$", r"^tick \d+$"])
    if not ok:
        return ok, why
    out = ssh.run("kill %1", timeout=20)
    out += "\n" + ssh.run("jobs")
    return _all(out, [NOTICE + r"\[1\] killed: lua -e", r"^no background jobs$"])


STEPS = [
    ("&: a quick job's notice", quick_job),
    ("&: held output, jobs, jobs -o, kill", held_then_killed),
    ("&: the pager refused", ("more /x &", [r"^&: more runs only in the foreground$"])),
    ("&: the editor refused", ("edit /x &", [r"^&: edit runs only in the foreground$"])),
    ("kill: no such job", ("kill %3", [r"^kill: no job %3 in this shell \('jobs'\)$"])),
]
