#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""typed.py <line> <program> [arguments]: runs it on a terminal of its own and types the line when it has shown something
and then been silent for a second and a half. Its status is this one's; 124: it was stopped, silent for 30 seconds. What it showed goes to stdout, with <asked> where the line was typed."""
import os
import pty
import select
import signal
import sys

pid, fd = pty.fork()
if not pid:
    os.execvp(sys.argv[2], sys.argv[2:])
shown, typed = b"", False
while True:
    if not select.select([fd], [], [], 1.5 if shown and not typed else 30)[0]:
        if typed or not shown:
            os.kill(pid, signal.SIGKILL)
            break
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
ended = os.waitstatus_to_exitcode(os.waitpid(pid, 0)[1])
sys.stdout.buffer.write(shown.replace(b"\r", b""))
sys.stdout.flush()
sys.exit(ended if ended >= 0 else 124)
