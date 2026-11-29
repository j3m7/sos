# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# smoke.py module: the card layout, docs/design/fs-layout.md (phase 2): the stores at their
# paths under /sys and /var, and the protection rules as an SSH session sees them (/sys and
# /var/conf refused, /var/inbox writable). Over SSH, in /smoke-fs. Run it on a card that has
# been moved to the new layout (the runbook in the phase 2 PR); it changes nothing outside
# /smoke-fs but one file it writes and removes in /var/inbox.

import re

SECTION = "8"
DIR = "/smoke-fs"
FILES = []


def refused(cmd):
    """An SSH session may not change this path: the file commands say so."""
    def check(ssh):
        out = ssh.run(cmd)
        ok = "not allowed to change this path" in out
        return ok, "" if ok else f"{cmd!r} wasn't refused: {out[:200]!r}"
    return check


def inbox_writable(ssh):
    out = ssh.run("echo smoke > /var/inbox/smoke-fs.txt")
    got = ssh.run("cat /var/inbox/smoke-fs.txt")
    ssh.run("rm /var/inbox/smoke-fs.txt")
    ok = "smoke" in got
    return ok, "" if ok else f"writing /var/inbox failed: {out[:120]!r} {got[:120]!r}"


def card_health(ssh):
    """The card check names /sys/log, once it has run (a minute or so after boot)."""
    out = ssh.run("health")
    m = re.search(r"^card\s+(\S+)\s.*$", out, re.M)
    if not m:
        return False, "no card line in health"
    line = m.group(0)
    if "never" in line:
        return True, "the card check hasn't run yet (just after boot)"
    ok = m.group(1) == "PASS" and "/sys/log ok" in line
    return ok, "" if ok else line[:160]


def old_paths_gone(ssh):
    top = ssh.run("ls /")
    left = [d for d in ("certs", "man", "tz", "mail", "autorun.lua", "lib")
            if re.search(rf"\s{re.escape(d)}/?$", top, re.M)]
    return (not left), "" if not left else f"old store paths still at the top: {left}"


STEPS = [
    ("logs in /sys/log", ("ls /sys/log", [r"daemon\.log", r"auth\.log"])),
    ("health card: /sys/log", card_health),
    ("Lua modules in /var/lua/lib", ("lua -e 'print(package.path)'", [r"^/var/lua/lib/\?\.lua;"])),
    ("old store paths gone", old_paths_gone),
    ("/sys refused over SSH", refused("mkdir /sys/smoke-fs")),
    ("/sys/log refused over SSH", refused("rm /sys/log/syslog")),
    ("/var itself refused", refused("mv /var /var2")),
    ("/var/conf refused", refused("mkdir /var/conf/smoke-fs")),
    ("/var/inbox writable", inbox_writable),
    ("man --from is console-only", ("man install --from /var/inbox/none", [r"console only"])),
    ("tz --from is console-only", ("time zone install --from /var/inbox/none",
                                   [r"console only"])),
]
