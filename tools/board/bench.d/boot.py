# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""Boot: `reboot` to the next SSH prompt, and the boot checks' own time.

First in a run, so that everything after it starts from the same state whatever ran before."""

import re
import socket
import time

import benchlib

GROUP = "boot"
ORDER = 10
NEEDS_CARD = False
SLOW = True                         # left out of a --quick run
FIGURES = [
    ("boot.ssh", "s", "lower", "`reboot` to the next SSH prompt"),
    ("boot.checks", "ms", "lower", "the boot checks, as `health` reports them"),
]


def wait_for_sshd(addr, port, limit):
    t0 = time.monotonic()
    while time.monotonic() - t0 < limit:
        try:
            with socket.create_connection((addr, port), timeout=3):
                return True
        except OSError:
            time.sleep(0.5)
    return False


def run(b):
    where = benchlib.ssh_address(b.target)
    if where is None:
        raise benchlib.Skip("the board is behind a ProxyCommand or ProxyJump: can't see it "
                            "come back")
    t0 = time.monotonic()
    b.ssh.write("reboot\r")
    # The board restarts without closing the connection: the client would wait out TCP.
    time.sleep(1.5)                                 # and not the old sshd, on its way down
    b.drop()
    if not wait_for_sshd(*where, limit=90):
        raise benchlib.Failed("sshd didn't come back within 90 s of `reboot`")
    b.open()
    b.add("boot.ssh", [time.monotonic() - t0])
    m = re.search(r"boot checks: (\d+) ms", b.out("health"))
    if m:
        b.add("boot.checks", [int(m.group(1))])
    else:
        b.skip(["boot.checks"], "`health` has no `boot checks: N ms` line")
