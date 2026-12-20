# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""SSH: the key exchange, a login, a command's round trip, a keystroke's echo, a paste, output."""

import importlib.util
import os
import re
import select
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
    ("ssh.paste", "KB/s", "higher", "64 KB pasted at the prompt (lines cleared with Ctrl-U)"),
    ("ssh.output.gen", "KB/s", "higher", "125 KB a Lua loop prints to the terminal (no card)"),
]

PASTE_LINE = 200                    # bytes of each pasted line, under the shell's 256
PASTE_LINES = 320                   # 64,000 bytes in all
GEN_LINES = 1600                    # 80 bytes each with the newline: 128,000 bytes


def paste(b, timeout=120.0):
    """Seconds to paste PASTE_LINES lines at the prompt of a terminal session (`ssh -tt`, the
    line editor's input as a person's paste reaches it), each cleared with Ctrl-U so nothing
    runs, then `echo` a marker: what the session takes in. The editor draws once per batch of
    input, so a paste cleared before the next redraw is hardly echoed.

    Written as the board takes it and read as it comes: the board stops reading while output
    waits to go out (pico-sshd's flow control), so writing it all first could wait for ever."""
    s = boardio.Ssh(b.host, b.a.user, extra=("-tt",))
    try:
        s.wait_for(benchlib.PROMPT_RE + r"\s*$", 20)
        s.drain(quiet=0.3, limit=2.0)
        marker = "paste-done-%d" % int(time.monotonic() * 1000)
        body = b"".join((b"p" * PASTE_LINE) + b"\x15" for _ in range(PASTE_LINES))
        body += ("echo " + marker + "\r").encode()
        # Its output starts a line; the echo of the line typed has "echo " before it.
        want = ("\n" + marker + "\r\n").encode()
        seen = bytearray()
        t0 = time.monotonic()
        while True:
            if time.monotonic() - t0 > timeout:
                raise benchlib.Failed(f"paste: no marker in {timeout:.0f} s",
                                      f"{len(body)} bytes still to send")
            w = [s.fd_out] if body else []
            r, w, _ = select.select([s.fd], w, [], 0.5)
            if w:
                n = os.write(s.fd_out, body[:4096])
                body = body[n:]
            if r:
                data = os.read(s.fd, 65536)
                if not data:
                    raise benchlib.Failed("paste: connection closed")
                seen += data
                if want in seen[-8192:]:
                    return time.monotonic() - t0
                if len(seen) > 1 << 20:
                    del seen[:-8192]
    finally:
        s.close()
        time.sleep(0.5)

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
            s.wait_for(benchlib.PROMPT_RE + r"$", 20)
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

    nbytes = PASTE_LINES * (PASTE_LINE + 1)
    b.add("ssh.paste", b.repeat(lambda: nbytes / 1024 / paste(b)))

    gen = ("lua -e 'local s = string.rep(\"g\", 79) for i = 1, %d do print(s) end'"
           % GEN_LINES)
    probe = b.out("lua -e 'print(1+1)'")
    if probe.strip().endswith("2"):
        b.add("ssh.output.gen", b.rate(
            gen, GEN_LINES * 80, timeout=120,
            check=lambda o: None if o.count("g" * 79) >= GEN_LINES - 2
            else f"{o.count('g' * 79)} lines, not {GEN_LINES}"))
    else:
        b.skip(["ssh.output.gen"], "no Lua in this build")

    if not b.data:
        b.skip(["ssh.output"], "no card")
        return
    d = b.data
    b.add("ssh.output", b.rate(f"cat {benchlib.DIR}/text.txt", d["text"], timeout=300,
                               check=lambda o: None if o.count("\n") >= d["text_lines"] - 2
                               else f"{o.count(chr(10))} lines, not {d['text_lines']}"))
