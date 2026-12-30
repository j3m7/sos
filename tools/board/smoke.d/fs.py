# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# smoke.py module: the card layout, docs/design/fs-layout.md (phase 2): the stores at their
# paths under /sys and /var, and the protection rules as an SSH session sees them: an ordinary
# login has /sys and /var/conf refused and /var/inbox writable; root over SSH (smoke.py --user
# root) writes /var/conf, has a root prompt ("root@sos# "), and is still refused what is the serial
# console's alone (docs/design/users.md §8). Over SSH, in /smoke-fs. Run it on a card that has
# been moved to the new layout (the runbook in the phase 2 PR); it changes nothing outside
# /smoke-fs but one file it writes and removes in /var/inbox (or /var/conf, for root).

import re

import boardio          # tools/board, on smoke.py's path

SECTION = "8"
DIR = "/smoke-fs"
FILES = []


def refused(cmd):
    """An ordinary user may not change this path: the file layer says "permission denied" (the
    path is root's: owner and mode, docs/design/permissions.md §3)."""
    def check(ssh):
        out = ssh.run(cmd)
        ok = "permission denied" in out
        return ok, "" if ok else f"{cmd!r} wasn't refused: {out[:200]!r}"
    return check


def is_root(ssh):
    """Whether this SSH session is root's: its login name (boardio.Ssh._login_name())."""
    return ssh._login_name() == "root"


def only_for(who, steps):
    """The step `steps[who]` for an ordinary login or for root: one entry in STEPS, chosen when
    it runs (the session's user is known only then)."""
    def check(ssh):
        spec = steps["root" if is_root(ssh) else "user"]
        if callable(spec):
            return spec(ssh)
        cmd, patterns = spec
        out = ssh.run(cmd)
        missing = [p for p in patterns if not re.search(p, out, re.M)]
        return not missing, "" if not missing else f"{cmd!r}: no {missing}: {out[:200]!r}"
    return check


def prompt_follows_user(ssh):
    """"root@<hostname># " for root, "<user>@<hostname>> " for anyone else (users.md decision 12)."""
    ssh.run("version")
    host = re.search(r"^hostname: (\S+)$", ssh.run("hostname"), re.M)
    if not host:
        return False, "hostname: no name shown"
    want = f"{ssh._login_name()}@{host.group(1)}" + ("# " if is_root(ssh) else "> ")
    got = ssh.last_prompt
    return got == want, "" if got == want else f"the prompt was {got!r}, not {want!r}"


def root_writes_conf(ssh):
    """Root over SSH may change /var/conf (the file layer's cred is root's): a directory made
    and removed."""
    out = ssh.run("mkdir /var/conf/smoke-fs") + ssh.run("rm /var/conf/smoke-fs")
    ok = "permission denied" not in out and "failed" not in out
    return ok, "" if ok else f"root's change in /var/conf: {out[:200]!r}"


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
# sdcard_health_state() (a card job's "<job> running": sd scan, sd probe, sd format) and
# src/core/statecheck.c give them. Over ext4 `sd check` holds no card, so it has no reason here.
STALE_SKIPS = ("card unmounted by hand", "sd scan running", "sd probe running",
               "sd format running", "no card mounted")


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
    if m.group(1) == "WARN" and "approved roots.pem missing" in line:
        # A freshly formatted card has no approved roots (tls roots): a WARN about that, not
        # about /sys/log.
        return True, "WARN: approved roots.pem missing (a fresh card); not about /sys/log"
    ok = m.group(1) == "PASS" and "/sys/log ok" in line
    return ok, "" if ok else line[:160]


def old_paths_gone(ssh):
    top = ssh.run("ls /")
    left = [d for d in ("certs", "man", "tz", "mail", "autorun.lua", "lib")
            if re.search(rf"^{re.escape(d)}$", top, re.M)]
    return (not left), "" if not left else f"old store paths still at the top: {left}"


def conf_step(cmd):
    """An ordinary login is refused `cmd`; root over SSH may change /var/conf and is checked
    separately (root_writes_conf)."""
    return only_for("conf", {"user": refused(cmd), "root": lambda ssh: (True, "")})


STEPS = [
    # /sys/log is root's at 0700: root lists it, an ordinary login is refused.
    ("logs in /sys/log", only_for("log", {"root": ("ls /sys/log", [r"daemon\.log", r"auth\.log"]),
                                          "user": refused("ls /sys/log")})),
    ("health card: /sys/log", card_health),
    # A user's own ~/lib comes first for a user's login (run-by-name.md §7); root's has none.
    ("Lua modules in /var/lua/lib", ("lua -e 'print(package.path)'", [
        r"^(/home/[a-z0-9_-]+/lib/\?\.lua;/home/[a-z0-9_-]+/lib/\?/init\.lua;)?/var/lua/lib/\?\.lua;"])),
    ("old store paths gone", old_paths_gone),
    ("the prompt follows the user", prompt_follows_user),
    ("/sys refused over SSH (not for root)", conf_step("mkdir /sys/smoke-fs")),
    ("/sys/log refused over SSH (not for root)", conf_step("rm /sys/log/kern.log")),
    ("/var itself refused (not for root)", conf_step("mv /var /var2")),
    ("/var/conf refused (root writes it)", only_for("conf", {
        "user": refused("mkdir /var/conf/smoke-fs"), "root": root_writes_conf})),
    ("/var/inbox writable", inbox_writable),
    # An ordinary login is told root is needed; root is told the serial console is.
    ("man --from needs root", only_for("man", {
        "user": ("man install --from /var/inbox/none", [r"needs root"]),
        "root": ("man install --from /var/inbox/none", [r"no such file"])})),   # any path: §7
    ("tz --from needs root", only_for("tz", {
        "user": ("timectl zone install --from /var/inbox/none", [r"needs root"]),
        "root": ("timectl zone install --from /var/inbox/none", [r"no such file"])})),
    ("config reset is console only, for root too", ("config reset", [r"only on the serial console"])),
]
