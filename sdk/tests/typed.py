#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""typed.py <line> <program> [arguments]: runs it on a terminal of its own and types the line when it has been silent for a
second. What it showed goes to stdout, with <asked> where the line was typed."""
import os
import pty
import select
import sys

pid, fd = pty.fork()
if not pid:
    os.execvp(sys.argv[2], sys.argv[2:])
shown, typed = b"", False
while select.select([fd], [], [], 20 if typed else 1.5)[0] or not typed:
    if not select.select([fd], [], [], 0)[0]:
        shown += b"<asked>"
        os.write(fd, sys.argv[1].encode() + b"\n")
        typed = True
        continue
    try:
        data = os.read(fd, 4096)
    except OSError:
        break
    if not data:
        break
    shown += data
os.waitpid(pid, 0)
sys.stdout.buffer.write(shown.replace(b"\r", b""))
