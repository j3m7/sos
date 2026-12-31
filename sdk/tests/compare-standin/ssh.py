#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""ssh and sftp for compare-standin.sh: see there."""
import os
import re
import shlex
import shutil
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.realpath(__file__)))
import program  # noqa: E402

HERE, WORK = os.path.dirname(os.path.realpath(__file__)), os.environ["STANDIN"]
argv = sys.argv[1:]
words = []
tty = False
while argv:
    a = argv.pop(0)
    if a in ("-o", "-i", "-b") and not words:
        argv.pop(0)
    elif a == "-tt" and not words:
        tty = True
    else:
        words.append(a)
if os.path.exists(f"{WORK}/gone"):
    sys.exit(255)
if os.environ.get("GONE") and os.environ["GONE"] in " ".join(words):
    open(f"{WORK}/gone", "w").close()
user = words.pop(0).split("@")[0]
home = f"{WORK}/home/{user}"
mapped = lambda t: re.sub(r"\btime (?=\S*cc )", "timed ", re.sub(r"(?<![\w.])/var/(mail|bin)\b", rf"{WORK}/var/\1", t))  # noqa: E731

if os.path.basename(sys.argv[0]) == "sftp":
    os.chdir(home)
    for line in sys.stdin:
        may_fail = line.startswith("-")
        w = shlex.split(mapped(line.lstrip("-")))
        try:
            if w[0] == "mkdir":
                os.mkdir(w[1])
            elif w[0] == "chmod":
                os.chmod(w[2], int(w[1], 8))
                program.stands_for(w[2])
            elif w[0] == "put" and w[1] == "-r":
                shutil.copytree(w[2], w[3])
            elif w[0] == "put":
                shutil.copyfile(w[1], w[2])
                os.chmod(w[2], 0o644)
            else:
                sys.exit(f"sftp: {line}")
        except OSError as e:
            if not may_fail:
                sys.exit(f"sftp: {e}")
    sys.exit(0)

if os.environ.get("CONNECTIONS"):
    with open(os.environ["CONNECTIONS"], "a") as f:
        print("terminal" if tty else " ".join(words), file=f)
env = {**os.environ, "HOME": home, "USER": user, "BASH_ENV": f"{HERE}/board.sh", "HERE": HERE, "PS1": f"{user}@standin> ", "TERM": "dumb"}
os.chdir(home)
if words:
    line = " ".join(words)
    if re.search(r"(?<![&>])&(?![&\d])", line):
        print("&: a background job would end with the connection", file=sys.stderr)
        sys.exit(2)
    if len(line) > 255:
        sys.exit("line too long")
    sys.exit(subprocess.run(["bash", "-c", mapped(line)], env=env).returncode)
os.execvpe("bash", ["bash", "--noprofile", "--rcfile", f"{HERE}/board.sh", "-i"], env)
