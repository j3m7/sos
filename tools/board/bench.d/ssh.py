# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""SSH: the key exchange, a login, a command's round trip, a keystroke's echo, output."""

import importlib.util
import os
import re
import subprocess
import time

import benchlib
import boardio

GROUP = "ssh"
ORDER = 30
NEEDS_CARD = False
USES_DIR = True                     # ssh.output reads the text file
FIGURES = [
    ("ssh.keyscan", "ms", "lower", "TCP connect and key exchange (ssh-keyscan)"),
    ("ssh.login", "ms", "lower", "`ssh` started to the first prompt"),
    ("ssh.command", "ms", "lower", "`echo x`, sent to prompt back"),
    ("ssh.echo.p50", "ms", "lower", "a typed character's echo, median"),
    ("ssh.echo.p90", "ms", "lower", "a typed character's echo, 90th percentile"),
    ("ssh.output", "KB/s", "higher", "`cat` of the text file to the terminal (card)"),
]


def run(b):
    where = benchlib.ssh_address(b.target)
    if where is None:
        b.skip(["ssh.keyscan"], "behind a proxy")
    else:
        def keyscan():
            t0 = time.monotonic()
            p = subprocess.run(["ssh-keyscan", "-T", "10", "-t", "ed25519", "-p", str(where[1]),
                                where[0]], capture_output=True, text=True, timeout=30)
            dt = time.monotonic() - t0
            if "ssh-ed25519" not in p.stdout:
                raise benchlib.Failed("ssh-keyscan got no host key", p.stderr.strip()[:200])
            time.sleep(1.0)         # a connection without a login counts against this address
            return dt * 1000
        b.add("ssh.keyscan", b.repeat(keyscan, max(b.a.repeat, 5)))

    def login():
        t0 = time.monotonic()
        s = boardio.Ssh(b.host, b.a.user)
        try:
            s.wait_for(re.escape(benchlib.PROMPT) + r"$", 20)
            dt = time.monotonic() - t0
        finally:
            s.close()
        time.sleep(0.5)
        return dt * 1000
    b.add("ssh.login", b.repeat(login, max(b.a.repeat, 5)))

    b.add("ssh.command", [b.run("echo x", 10)[0] * 1000 for _ in range(30)])

    spec = importlib.util.spec_from_file_location(
        "echo_latency", os.path.join(benchlib.HERE, "echo-latency.py"))
    echo = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(echo)
    p50, p90, worst = [], [], 0.0
    for _ in range(b.a.repeat):
        try:
            # A client that spaces keystrokes out on purpose would be measured, not the board.
            rtts, _ = echo.echo_run(b.target, 40 if b.a.quick else 100,
                                    ["IgnoreUnknown=ObscureKeystrokeTiming",
                                     "ObscureKeystrokeTiming=no"])
        except SystemExit:
            raise benchlib.Failed("echo-latency.py's session got no prompt") from None
        s = sorted(rtts)
        p50.append(s[len(s) // 2])
        p90.append(s[int(len(s) * 0.9)])
        worst = max(worst, s[-1])
    b.add("ssh.echo.p50", p50, extra={"characters": len(s), "max": round(worst, 1)})
    b.add("ssh.echo.p90", p90)

    if not b.data:
        b.skip(["ssh.output"], "no card")
        return
    d = b.data
    b.add("ssh.output", b.rate(f"cat {benchlib.DIR}/text.txt", d["text"], timeout=300,
                               check=lambda o: None if o.count("\n") >= d["text_lines"] - 2
                               else f"{o.count(chr(10))} lines, not {d['text_lines']}"))
