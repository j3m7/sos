# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# smoke.py module: the card layout, docs/design/fs-layout.md (phase 2): the stores at their
# paths under /sys and /var, and the protection rules as an SSH session sees them (/sys and
# /var/conf refused, /var/inbox writable). Over SSH, in /smoke-fs. Run it on a card that has
# been moved to the new layout (the runbook in the phase 2 PR); it changes nothing outside
# /smoke-fs but one file it writes and removes in /var/inbox.

import re

import boardio          # tools/board, on smoke.py's path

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


# The card check's SKIP reasons that describe the card when the check last ran, not now: by the
# time this step runs, the steps before it have used the card over SSH, so it is mounted. The
# check runs every 6 hours, so after an `sd unmount` (for an `sd check` before the smoke run, say)
# its last result stays one of these until it runs again (#429). src/files/sdcard.c
# sdcard_health_state() and src/core/statecheck.c give them.
STALE_SKIPS = ("card unmounted by hand", "sd check running", "card being formatted",
               "no card mounted")


def card_health(ssh):
    """The card check names /sys/log, once it has run with the card mounted. Just after a boot it
    hasn't run yet (its first run is 90 s after boot): health_row() waits for it (#1066)."""
    line, why = boardio.health_row(ssh, "card")
    if why:
        return False, why
    m = re.match(r"^card\s+(\S+)\s", line)
    if m.group(1) == "SKIP":
        stale = next((r for r in STALE_SKIPS if r in line), None)
        if stale:
            return True, f"the card check last ran with the card unusable ({stale}); not since"
        return False, line[:160]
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
    ("tz --from is console-only", ("timectl zone install --from /var/inbox/none",
                                   [r"console only"])),
]
