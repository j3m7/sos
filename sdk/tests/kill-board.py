#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# `kill <id>` on a board (docs/design/ps-kill.md), for a program that is a job, one that waits at its prompt and a card job; from
# a script, and by whom. About a minute. It needs the package `lua`, whose interpreter is the program here. It unmounts the card for a moment.
#
#   python3 sdk/tests/kill-board.py --board dev-4 --who "<lock name>" [--user claude]

import argparse
import os
import re
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, "tools/board"))
import boardio  # noqa: E402

KEYS = {"claude": ["-i", "~/.ssh/claude_sos", "-o", "IdentitiesOnly=yes"]}
ap = argparse.ArgumentParser()
ap.add_argument("--board")
ap.add_argument("--who", required=True)
ap.add_argument("--user", default="claude")
args = ap.parse_args()
board, HOST, why = boardio.pick_target(args.board)
why = why or boardio.slot_holder_check(args.who, board["name"])
if why:
    sys.exit(why)
bad = 0


def say(ok, text):
    global bad
    bad += not ok
    print(time.strftime("%H:%M:%S"), "ok  " if ok else "BAD ", text, flush=True)


def shell(user):
    s = boardio.Ssh(HOST, user, [os.path.expanduser(x) for x in KEYS.get(user, [])])
    s.login()
    return s


def ids(s):
    return re.findall(r"^ *(\d+)  \S", s.run("ps"), re.M)


def gone(s, limit=5):
    end = time.monotonic() + limit
    while ids(s):
        if time.monotonic() > end:
            return False
        time.sleep(0.3)
    return True


p, r = shell(args.user), shell("root")
if ids(r):
    sys.exit("something runs there already: " + r.run("ps"))
print(r.run("version").strip().splitlines()[0])
try:
    out = p.run("core1")
    say("unknown command" in out, f"no core1 command: {out.strip()!r}")
    r.run("lua -e 'while true do end' &")                    # root's program, a job of root's shell
    time.sleep(1)
    n = ids(r)
    say(len(n) == 1 and f"(ID {n[0]})" in r.run("jobs"), f"jobs shows the ID too: {r.run('jobs').strip()!r}")
    out = p.run(f"kill {n[0]}")
    say("started by root: only they and root may stop it" in out and ids(r) == n, f"not {args.user}'s to stop: {out.strip()!r}")
    out = r.run("kill 1")
    say("no program 1; for job 1 of this shell: kill %1" in out and ids(r) == n, f"a plain number is no job: {out.strip()!r}")
    out = shell("root").run(f"kill {n[0]}")
    say(re.search(rf"stopping {n[0]} \S*lua", out) and gone(r), f"stopped from another session: {out.strip()!r}")
    out = r.run("jobs")
    say("running" not in out, f"its shell has noticed: {out.strip()!r}")
    old = n[0]
    p.run("lua -e 'while true do end' &")
    time.sleep(1)
    out = p.run(f"kill {old}")
    n = ids(p)
    say(f"no program {old}" in out and len(n) == 1 and int(n[0]) > int(old), f"the old number stops nothing: {out.strip()!r}")
    p.run(f"echo 'kill {n[0]}' > kill-test.sh")
    p.run("chmod +x kill-test.sh")
    out = p.run("sh kill-test.sh")
    say(f"stopping {n[0]}" in out and gone(p), f"from a script: {out.strip()!r}")
    p.run("echo 'kill %1' > kill-test.sh")
    out = p.run("sh kill-test.sh")
    say("not in a script" in out, f"but no job of the shell: {out.strip()!r}")
    p.run("rm kill-test.sh")
    q = shell(args.user)                                    # Lua's prompt ends, not only its line
    q.write("lua\r")
    q.wait_for(r"\n> $", 10)
    n = ids(p)
    out = p.run(f"kill {n[0]}") if n else "not listed"
    said = q.wait_for(boardio.PROMPT_RE + "$", 10)
    say("stopped" in boardio.clean(said) and gone(p), f"Lua's prompt: {out.strip()!r}, {boardio.clean(said).strip()[-80:]!r}")
    q.close()
    out = r.run("sd unmount", 30)                           # a card job, which only reads
    r.run("sd scan &")
    time.sleep(2)
    n = ids(r)
    row = r.run("ps")
    said = p.run(f"kill {n[0]}") if n else ""
    say(n and "sd scan" in row and "may stop it" in said, f"a card job is root's: {row.strip().splitlines()[-1]!r}, {said.strip()!r}")
    if n:
        out = r.run(f"kill {n[0]}")
        say("stopping" in out and gone(r, 10), f"and root stops it: {out.strip()!r}")
finally:
    r.close()
    r = shell("root")
    for x in ids(r):
        r.run(f"kill {x}")
    time.sleep(1)
    r.run("sd mount", 60)
    out = r.run("ls /home")
    say(args.user in out, "the card is mounted")
    p.close()
    r.close()
sys.exit(bad != 0)
