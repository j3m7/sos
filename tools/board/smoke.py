#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# A scripted smoke run on a test board: logs in over SSH and on the USB console, runs the
# read-only checks of docs/feature-review.md (sections 3 to 16) and a small file round trip in
# /smoke, and prints PASS or FAIL for each, with the image's commit, the glitch detector's reset
# count and any health WARN. About 90 s with every module. docs/development.md, "Board smoke run".
#
#   SOS_CONSOLE_PASSWORD=... tools/board/smoke.py --who NAME [--board B] [--host sos] [--port PATH]
#   tools/board/smoke.py --who NAME --no-console        (SSH only: no password needed)
#   tools/board/smoke.py --who NAME --only pipes,lua    (only those modules; `core` names the
#                                                        built-in steps)
#   tools/board/smoke.py --list                         (the steps, without a board)
#   tools/board/smoke.py --who NAME --no-card           (a board without a card: the card's
#                                                        steps are left out, and the board is
#                                                        checked to say it has none)
#
# Modules: tools/board/smoke.d/<feature>.py, each a feature's checks from docs/feature-review.md
# (SECTION), run over SSH in a scratch directory of its own (DIR, with the FILES it may leave,
# removed at the end): STEPS = [(name, (command, [patterns], {options})) or (name, check)], where
# a check takes the SSH channel and returns (passed, detail). A PR adding a feature adds or
# extends its module instead of a scratch script (docs/development.md, "Board smoke run").
# A module needs the card unless it says NEEDS_CARD = False (then it uses no file, and its DIR
# isn't made on a run with --no-card): a new module is left out of a card-less run until it
# says it can run there.
#
# It changes nothing but /smoke on the card (made, then removed) and the log: no settings, no
# clock, no OTP, no flashing. The board is --board, or the one boards.conf lists as shared
# (docs/development.md, "Boards and board slots"); its console is found by its serial. A shared
# board's slot must be yours first (lock.sh take --who NAME --expect T --note smoke);
# the password comes only from the environment and is never printed. Exits 0 when every step
# passes, 1 when one fails, 2 when it couldn't run.

import argparse
import glob
import hashlib
import importlib.util
import os
import re
import secrets
import socket
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import boardio  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
A_TXT = "one\ntwo\n"

# The first line of `version`: "SOS <commit>" before any release tag, "SOS <describe> (<commit>)"
# after one (issue #658); group 1 is the commit either way.
VERSION_LINE = r"^SOS (?:v[0-9]\S* \()?([0-9a-f]{12})"

# (name, command, patterns every one of which must match the output). Run over SSH, in order.
SSH_STEPS = [
    ("version", "version", [VERSION_LINE, r"board: serial [0-9A-F]{16}"]),
    ("uptime", "uptime", [r"^up \d+d \d\d:\d\d:\d\d \(last reset: "]),
    ("glitch", "glitch", [r"detector resets since power-on: \d+"]),
    ("health", "health", [r"^resets +PASS", r"boot checks: \d+ ms"]),
    ("mem", "mem", [r"^heap: +\d+ in use", r"^stack: \d+ peak"]),
    ("net", "net", [r"wifi: +up", r"ip: +\d+\.\d+\.\d+\.\d+",
                    r"dns: +\d+\.\d+\.\d+\.\d+.* \(dhcp\)", r"\d+ hits, \d+ misses"]),
    ("temp", "temp", [r"chip temperature: -?[\d.]+ C"]),
    ("clocks", "clocks", [r"^sys +(\S+|[\d.]+ MHz) +[\d.]+ MHz +150\.0 MHz ",
                          r"^wifi +(\S+|[\d.]+ MHz) +[\d.]+ MHz +50\.0 MHz +sys / \d+$"]),
    ("power", "power", [r"supply \(VSYS\): [\d.]+ V"]),
    ("timectl", "timectl", [r"^time: +\d{4}-\d\d-\d\d \d\d:\d\d:\d\d UTC", r"^rtc: "]),
    ("timectl zone", lambda ssh: zone_step(ssh), None),
    ("tls roots", "tls roots", [r"^roots: +/var/conf/tls/roots\.pem approved, \d+ certificate"]),
    ("wifi", "wifi", [r"^wifi state: +connected"]),
    ("ping", "ping 1.1.1.1 3", [r"\d+ sent, [1-9]\d* received"]),
    # A name (DNS) for a host that answers pings: letsencrypt.org's don't, every day.
    ("ping by name", "ping one.one.one.one 2",
     [r"^ping one\.one\.one\.one \(\d+\.\d+\.\d+\.\d+\)", r"\d+ sent, [1-9]\d* received"]),
    # ext4, the only file system SOS mounts (docs/design/ext4.md §17).
    ("sd", "sd", [r"^volume: +ext4,", r"since boot 0 failed"]),
    ("dmesg", lambda ssh: dmesg_step(ssh), None),
    ("log", "log", [r"^files: +writing"]),
    ("who", "who", [r"^\* +\d+ +\S+ +ssh "]),
    ("help", "help | wc", [r"^\d+ \d+ \d+$"]),
    ("man", "man | wc", [r"^[1-9]\d* \d+ \d+$"]),
    ("https", "fetch https://letsencrypt.org/robots.txt - | wc", [r"^200 OK", r"^\d+ \d+ [1-9]\d*$"]),
    ("lua", "lua -e 'print(1 + 1)'", [r"^2$"]),
    ("lua sha256", "lua -e 'print(sos.hash(\"sha256\", \"abc\"))'",
     [r"^ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad$"]),
    ("lua https", "lua -e 'local r = sos.http.get(\"https://letsencrypt.org/robots.txt\") "
     "print(r.status, #r.body)'", [r"^200\t[1-9]\d*$"]),
]

# The core steps that need a card, left out with --no-card (docs/design/board-plus2w.md §8.3):
# the volume, the log files, the manual pages, the time zone bundle. The /smoke round trip
# (files, fetch to a file, gzip, tar, sftp) is left out whole.
CARD_STEPS = {"sd", "log", "man", "timectl zone"}

# Instead, with --no-card: the board says it has no card, and its card check doesn't fault.
NO_CARD_STEPS = [
    ("log: no card", "log", [r"^files: +no card mounted"]),
    ("health: card", boardio.health_step("card", [r"^card +SKIP +.*no card mounted"]), None),
]

# With no card, Lua's gate (/sys/bin/lua) can't be read and Lua is root's alone (docs/design/
# groups.md §5): an ordinary login's Lua steps become this refusal, and a module that starts Lua
# (USES_LUA = True) is left out for it. Root's run them as on a card.
LUA_STEPS = {"lua", "lua sha256", "lua https"}
NO_CARD_LUA_REFUSED = ("lua: root's alone", "lua -e 'print(1 + 1)'",
                       [r"no adopted card to read /sys/bin/lua from: only root may start Lua"])
# In an image without Lua (a Pico Plus 2 W's, docs/building.md): this in place of every `lua` step, and the modules
# that start Lua are left out, whoever logs in.
NO_LUA_STEP = ("lua: not in the image", "lua /x.lua", [r"^lua: unknown command \(this image has no Lua\)$"])

# Instead, on an image built for no carrier (`version`: "..., no carrier)"; build-targets.md §3):
# there is no card code at all. Its commands, log files and health rows aren't there, nor is Lua's
# `io`, and `require` answers "no card on this board" (script_bridge.h, SCRIPT_NO_CARD). TLS trusts
# the roots built into the image, as there is no file with others.
NO_CARRIER_TEXT = "no card on this board"


def is_root(ssh):
    """Whether this login is root's (an ordinary login is the other case: dmesg and /sys/log are
    root's, docs/design/permissions.md §4, §5)."""
    return ssh._login_name() == "root"


def dmesg_step(ssh):
    """dmesg is root's (step 1): root sees the log's lines, an ordinary login is told it needs root."""
    out = ssh.run("dmesg | tail 3", timeout=60)
    if is_root(ssh):
        return expect(out, [r"^\[ *\d+\.\d+\] "])
    return expect(out, [r"^dmesg: needs root"])


def zone_step(ssh):
    """The time zone bundle is on the card once `timectl zone install` or a download has put it
    there; a freshly formatted card has none, and says so."""
    out = ssh.run("timectl zone", timeout=60)
    if re.search(r"^bundle: none on the card", out, re.M):
        return True, "skipped: no bundle installed on this card"
    return expect(out, [r"^bundle: tzdata \w+"])


def absent(cmd, pattern):
    """A check that `cmd`'s output has no line matching `pattern`."""
    def check(ssh):
        out = ssh.run(cmd, timeout=60)
        hit = [l for l in out.splitlines() if re.search(pattern, l)]
        return (not hit), "" if not hit else f"unexpected: {hit[0]!r}"
    return check


NO_CARRIER_STEPS = [
    ("log: no files", absent("log", r"^files:"), None),
    ("health: no card rows", absent("health", r"^(card|sd-bus|sd-check) "), None),
    ("sd: not a command", "sd", [r"unknown command"]),
    ("tls roots: built-in", "tls roots", [r"^built-in: \S.*ISRG Root X1"]),
    ("lua: no io", "lua -e 'print(sos.features().FILES, io)'", [r"^false\tnil$"]),
    ("lua: require", "lua -e 'print(pcall(require, \"nosuch\"))'", [NO_CARRIER_TEXT]),
    ("fetch: no file", "fetch https://letsencrypt.org/robots.txt", [r"usage: fetch .*no card"]),
    ("fetch -", "fetch https://letsencrypt.org/robots.txt - | wc", [r"^[1-9]\d* \d+ \d+$"]),
    ("redirect: no card", "echo x > /x", [r"^>: " + NO_CARRIER_TEXT + "$"]),
    ("lua <file>: no card", "lua /x.lua", [r"usage: lua .*" + NO_CARRIER_TEXT]),
]

# The files /smoke may hold after a run, removed before and after.
SMOKE_FILES = ["a.txt", "r.txt", "d.log", "d.log.gz", "s.tgz", "u.bin"]


# How long to wait for sshd after a reset: the board starts sshd only once Wi-Fi has joined,
# and a failed first join adds seconds (#929's first run).
SSHD_WAIT = 60


def ssh_address(host, user):
    """The address and port ssh itself would connect to for host (its config's HostName/Port),
    or None for a host reached through a ProxyCommand or ProxyJump: the probe can't follow those,
    since only the proxy knows the board's address."""
    target = f"{user}@{host}" if user else host
    out = subprocess.run(["ssh", "-G", target], capture_output=True, text=True, check=True).stdout
    conf = dict(line.split(" ", 1) for line in out.splitlines() if " " in line)
    if conf.get("proxycommand", "none") != "none" or conf.get("proxyjump", "none") != "none":
        return None
    return conf.get("hostname", host), int(conf.get("port", "22"))


def wait_for_sshd(addr, port, limit=SSHD_WAIT):
    """Waits until the board's SSH port takes a TCP connection: right after a flash or reset,
    sshd isn't listening yet. Only the port is waited for; the login itself is tried once.
    Returns the seconds waited, or None if the port never took a connection within limit.

    The connection that succeeds is closed at once. sshd logs it as an accepted connection,
    and counts it as one connection without a login against this address: the per-address
    penalty refuses an address only after 30 of those within 60 s (SSH_PENALTY_* in
    src/ssh/pico-sshd/server.c), and connects tried before sshd listens aren't counted."""
    t0 = time.monotonic()
    while True:
        try:
            with socket.create_connection((addr, port), timeout=3):
                return time.monotonic() - t0
        except OSError:
            pass
        if time.monotonic() - t0 >= limit:
            return None
        time.sleep(1)


class Run:
    def __init__(self, verbose):
        self.verbose = verbose
        self.results = []           # (name, ok, detail, seconds)
        self.facts = {}

    def step(self, name, fn):
        t0 = time.monotonic()
        try:
            ok, detail = fn()
        except boardio.Error as e:
            ok, detail = False, str(e)
        dt = time.monotonic() - t0
        self.results.append((name, ok, detail, dt))
        shown = detail if not ok or self.verbose else ""
        print(f"  {'PASS' if ok else 'FAIL'}  {name:<16} {dt:5.1f} s  {shown}".rstrip(), flush=True)
        return ok

    def failed(self):
        return [r for r in self.results if not r[1]]


def expect(out, patterns):
    missing = [p for p in patterns if not re.search(p, out, re.M)]
    if missing:
        return False, f"no match for {missing[0]!r} in: {out[:300]!r}"
    return True, ""


def ssh_steps_named(run, ssh, names):
    ssh_steps(run, ssh, names)


def has_lua(version):
    """Whether `version`'s features line has LUA among what is in the image."""
    m = re.search(r"^features: +(.*)$", version, re.M)
    return not m or "LUA" in m[1].split("(off:")[0].split()


def installed(ssh, name):
    """Whether the program `name` is on the card (its package: docs/building.md). A Pico 2 W runs none."""
    return re.search(rf"^{re.escape(name)}: /\S+ \(native(?!, not)", ssh.run(f"which {name}", timeout=20), re.M) is not None


def starts_lua(step):
    return isinstance(step[1], str) and step[1].split()[:1] == ["lua"]


def ssh_steps(run, ssh, only=None, no_card=False, no_carrier=False, no_lua=False):
    steps = SSH_STEPS
    if no_card:
        left_out = CARD_STEPS | ({"tls roots"} if no_carrier else set())
        steps = [s for s in SSH_STEPS if s[0] not in left_out] + \
            (NO_CARRIER_STEPS if no_carrier else NO_CARD_STEPS)
        if not no_carrier and not is_root(ssh):     # an image with no card code has no gate
            steps = [s for s in steps if s[0] not in LUA_STEPS] + [NO_CARD_LUA_REFUSED]
    if no_lua:
        steps = [s for s in steps if not starts_lua(s)] + [NO_LUA_STEP]
    for name, cmd, patterns in steps:
        if only and name not in only:
            continue
        if name == "man" and not installed(ssh, "man"):
            print("  man: not run, the program isn't on this board")
            continue

        def one(cmd=cmd, patterns=patterns, name=name):
            if callable(cmd):                   # a check of its own (boardio.health_step())
                return cmd(ssh)
            out = ssh.run(cmd, timeout=60)
            ok, detail = expect(out, patterns)
            if name == "version" and ok:
                run.facts["image"] = re.search(VERSION_LINE, out, re.M).group(1)
                run.facts["serial"] = re.search(r"serial ([0-9A-F]{16})", out).group(1)
            if name == "glitch" and ok:
                run.facts["glitch resets"] = int(re.search(r"power-on: (\d+)", out).group(1))
            if name == "health":
                fails = [l for l in out.splitlines() if re.match(r"^\S+ +FAIL ", l)]
                run.facts["health warn"] = [l for l in out.splitlines()
                                            if re.match(r"^\S+ +WARN ", l)]
                if fails:
                    return False, "; ".join(fails)
            if name == "help" and ok:
                run.facts["ssh commands"] = int(out.split()[0])
            return ok, detail
        run.step(name, one)


def file_steps(run, ssh, host, user):
    def clear():
        for f in SMOKE_FILES:
            ssh.run(f"rm /smoke/{f}", timeout=20)
        ssh.run("rm /smoke", timeout=20)

    def make():
        clear()
        ssh.run("mkdir /smoke")
        ssh.run("echo one > /smoke/a.txt")
        ssh.run("echo two >> /smoke/a.txt")
        out = ssh.run("cat /smoke/a.txt")
        if out != A_TXT.rstrip("\n"):
            return False, f"cat gave {out!r}"
        want = hashlib.sha256(A_TXT.encode()).hexdigest()
        out = ssh.run("sha256sum /smoke/a.txt")
        return expect(out, [rf"^{want}  /smoke/a\.txt$"])
    run.step("files", make)

    run.step("fetch", lambda: expect(
        ssh.run("fetch https://letsencrypt.org/robots.txt /smoke/r.txt", timeout=60),
        [r"^saved /smoke/r\.txt: [1-9]\d* bytes", r"^sha256: [0-9a-f]{64}$"]))

    def gzip_round_trip():
        # Root copies the daemon log (/sys/log is root's, 0700); an ordinary login a text of its own.
        ssh.run("cp /sys/log/daemon.log /smoke/d.log" if is_root(ssh) else "help > /smoke/d.log",
                timeout=60)
        before = re.search(r"^([0-9a-f]{64})  ", ssh.run("sha256sum /smoke/d.log"), re.M)
        if not before:
            return False, "no hash of /smoke/d.log"
        ssh.run("gzip /smoke/d.log", timeout=60)
        return expect(ssh.run("zcat /smoke/d.log.gz | sha256sum", timeout=60),
                      [rf"^{before.group(1)}  -$"])
    run.step("gzip", gzip_round_trip)

    def tar():
        ssh.run("tar czf /smoke/s.tgz -C /smoke a.txt r.txt", timeout=30)
        return expect(ssh.run("tar tf /smoke/s.tgz"), [r" a\.txt$", r" r\.txt$"])
    if installed(ssh, "tar"):
        run.step("tar", tar)
    else:
        print("  tar: not run, the program isn't on this board")

    def sftp():
        data = secrets.token_bytes(256 * 1024)
        want = hashlib.sha256(data).hexdigest()
        with tempfile.TemporaryDirectory() as tmp:
            up, down = os.path.join(tmp, "u.bin"), os.path.join(tmp, "u2.bin")
            with open(up, "wb") as f:
                f.write(data)
            batch = os.path.join(tmp, "batch")
            with open(batch, "w") as f:
                remote = ssh.to_board("/smoke/u.bin")       # in the user's home, for a user
                f.write(f"put {up} {remote}\nget {remote} {down}\n")
            target = f"{user}@{host}" if user else host
            p = subprocess.run(["sftp", "-q", "-o", "BatchMode=yes", "-b", batch, target],
                               capture_output=True, text=True, timeout=120)
            if p.returncode != 0:
                return False, f"sftp: {p.stderr.strip()[:200]}"
            with open(down, "rb") as f:
                if hashlib.sha256(f.read()).hexdigest() != want:
                    return False, "the file came back different"
        return expect(ssh.run("sha256sum /smoke/u.bin", timeout=60), [rf"^{want}  /smoke/u\.bin$"])
    run.step("sftp", sftp)

    def cleanup():
        clear()
        out = ssh.run(f"ls {ssh.at_top()}")
        if re.search(r"^smoke$", out, re.M):
            return False, "/smoke is still there"
        return True, ""
    run.step("cleanup", cleanup)


def refresh_card_check(run, port, password):
    """`health run card` on the console, before the SSH steps read the health table.

    The card check yields to whatever holds files ("files open"), is not gated, and so only runs
    again after its 6-hour period: a file command or SFTP transfer in the minutes before the
    smoke run leaves a SKIP that the fs module's card step would report (#550). `health run` is
    console-only."""
    con = boardio.Console(port, password)
    try:
        def refresh():
            con.login()
            out = con.run("health run card")
            ok = re.search(r"^card\s+(PASS|WARN|FAIL|SKIP)\b", out, re.M) is not None
            return ok, "" if ok else f"health run card gave {out[:120]!r}"
        run.step("card check refreshed", refresh)
    finally:
        con.close()


def console_steps(run, port, password, ssh):
    con = boardio.Console(port, password)
    try:
        run.step("console login", lambda: (con.login(), (True, ""))[1])

        def version():
            out = con.run("version")
            ok, detail = expect(out, [VERSION_LINE])
            if ok and "image" in run.facts and run.facts["image"] not in out:
                return False, "a different commit than over SSH"
            return ok, detail
        run.step("console version", version)

        def more_commands():
            out = con.run("help | wc")
            m = re.match(r"^(\d+) ", out)
            if not m:
                return False, f"help | wc gave {out!r}"
            run.facts["console commands"] = int(m.group(1))
            if int(m.group(1)) <= run.facts.get("ssh commands", 0):
                return False, "the console lists no more commands than SSH"
            return True, ""
        run.step("console help", more_commands)

        def wall():
            token = f"smoke-{secrets.token_hex(4)}"
            ssh.drain(quiet=0.2, limit=1.0)
            con.run(f"wall {token}")
            seen = ssh.drain(quiet=1.0, limit=5.0)
            if token not in seen:
                return False, "the SSH session didn't get the console's wall message"
            return True, ""
        run.step("wall", wall)
    finally:
        con.close()                      # logout; closing the port locks the console as well


def behind_main(image, min_image=""):
    """How the image compares with current main, and
    with the board's min-image in boards.conf when it has one."""
    def git(*a):
        p = subprocess.run(["git", "-C", ROOT, *a], capture_output=True, text=True, timeout=60)
        return p.stdout.strip() if p.returncode == 0 else None
    git("fetch", "-q", "origin", "main")
    main_c = git("rev-parse", "--short=12", "origin/main")
    if not image or not main_c:
        return "main: can't compare (no image commit, or origin/main unknown)"
    if git("rev-parse", "--verify", "-q", f"{image}^{{commit}}") is None:
        return f"main is {main_c}; the image's commit {image} isn't in this checkout (git fetch?)"
    behind = git("rev-list", "--count", f"{image}..origin/main")
    ahead = git("rev-list", "--count", f"origin/main..{image}")
    if behind == "0" and ahead == "0":
        return f"main is {main_c}: the board runs current main" + \
            floor_note(git, image, min_image)
    text = f"main is {main_c}: the image is {behind} commit(s) behind it"
    if ahead != "0":
        text += f" and {ahead} ahead (a branch build)"
    return text + floor_note(git, image, min_image)


def floor_note(git, image, min_image):
    """", and contains the board's min-image X", or why that can't be said (empty when the board
    has no floor)."""
    if not min_image:
        return ""
    if git("rev-parse", "--verify", "-q", f"{min_image}^{{commit}}") is None:
        return f"; the board's min-image {min_image} isn't in this checkout"
    p = subprocess.run(["git", "-C", ROOT, "merge-base", "--is-ancestor", min_image, image],
                       capture_output=True, timeout=60)
    if p.returncode == 0:
        return f", and contains the board's min-image {min_image}"
    return f"; it does NOT contain the board's min-image {min_image}"


def load_modules():
    mods = {}
    for path in sorted(glob.glob(os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                              "smoke.d", "*.py"))):
        name = os.path.splitext(os.path.basename(path))[0]
        spec = importlib.util.spec_from_file_location(f"smoke_{name}", path)
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        mods[name] = mod
    return mods


def needs_card(mod):
    """Whether a smoke.d module needs the card: yes unless it says NEEDS_CARD = False."""
    return getattr(mod, "NEEDS_CARD", True) is not False


def module_steps(run, ssh, name, mod, no_card=False, no_carrier=False, no_lua=False):
    """A module's steps in its scratch directory, which is made first and removed after. On a
    board without a card (a module with NEEDS_CARD = False), there is no scratch directory. A
    step with the option card_code (a command an image built for no carrier leaves out) is left
    out on such an image."""
    def steps():
        for step_name, spec in mod.STEPS:
            if callable(spec):
                fn = spec
            else:
                cmd, patterns, *rest = spec
                opts = rest[0] if rest else {}
                if no_carrier and opts.get("card_code") or no_lua and starts_lua((step_name, cmd)):
                    continue

                def fn(ssh, cmd=cmd, patterns=patterns, opts=opts):
                    return expect(ssh.run(cmd, timeout=opts.get("timeout", 60),
                                          keys=opts.get("keys")), patterns)
            run.step(f"{name}: {step_name}", lambda fn=fn: fn(ssh))

    if no_lua and getattr(mod, "USES_LUA", False) and not getattr(mod, "WITHOUT_LUA", False):
        run.step(f"{name}: left out (the image has no Lua)", lambda: (True, ""))
        return
    if no_card:
        if getattr(mod, "USES_LUA", False) and not no_carrier and not is_root(ssh):
            run.step(f"{name}: left out (Lua is root's without a card)", lambda: (True, ""))
            return
        steps()
        return

    def clear():
        for f in getattr(mod, "FILES", []):
            ssh.run(f"rm {mod.DIR}/{f}", timeout=20)
        ssh.run(f"rm {mod.DIR}", timeout=20)
    clear()
    ssh.run(f"mkdir {mod.DIR}")
    try:
        steps()
    finally:
        def cleanup():
            clear()
            if re.search(rf"^{re.escape(mod.DIR.strip('/'))}$", ssh.run(f"ls {ssh.at_top()}"), re.M):
                return False, f"{mod.DIR} is still there"
            return True, ""
        run.step(f"{name}: cleanup", cleanup)


def main():
    ap = argparse.ArgumentParser(description="Scripted smoke run on a test board.")
    ap.add_argument("--who", help="your name in the board slot (tools/board/lock.sh)")
    ap.add_argument("--board", help="the board's name in boards.conf (default: its one shared "
                    "board)")
    ap.add_argument("--host", help="the board's SSH address (default: its `host` in boards.conf, "
                    "else sos when the file lists at most one board)")
    ap.add_argument("--user", default=None, help="SSH user: a user of the board, with the key listed for it (default: ssh's own choice)")
    ap.add_argument("--port", help="the console's serial port (default: the board's, by its "
                    "serial in boards.conf)")
    ap.add_argument("--no-console", action="store_true", help="SSH steps only")
    ap.add_argument("--no-card", action="store_true", help="a board without a card: leave out "
                    "the card's steps and the modules that need it, and check it says it has none")
    ap.add_argument("--only", help="comma-separated modules (smoke.d/), and `core` for the "
                    "built-in steps; default: all")
    ap.add_argument("--list", action="store_true", help="list the steps and exit")
    ap.add_argument("-v", "--verbose", action="store_true")
    args = ap.parse_args()

    mods = load_modules()
    wanted = set((args.only or ",".join(["core", *mods])).split(","))
    unknown = wanted - {"core", *mods}
    if unknown:
        ap.error(f"no module {', '.join(sorted(unknown))} (modules: {', '.join(mods)})")
    carded = sorted(m for m in wanted - {"core"} if needs_card(mods[m]))
    if args.no_card and args.only and carded:
        ap.error(f"--no-card: {', '.join(carded)} need(s) the card (NEEDS_CARD)")
    if args.no_card:
        wanted -= set(carded)
    if args.list:
        print("core (built in):")
        for name, cmd, _ in SSH_STEPS:
            print(f"  ssh      {name:<20} {cmd}")
        for name in ("files", "fetch", "gzip", "tar", "sftp", "cleanup"):
            print(f"  ssh      {name:<20} (in /smoke)")
        print("  console  card check refreshed (first, with the fs module: health run card)")
        for name in ("console login", "console version", "console help", "wall"):
            print(f"  console  {name}")
        print("  card: " + ", ".join(sorted(CARD_STEPS)) + " and the /smoke steps; with "
              "--no-card instead: " + ", ".join(n for n, _, _ in NO_CARD_STEPS))
        print("  an image for no carrier (needs --no-card), instead of those: " +
              ", ".join(n for n, _, _ in NO_CARRIER_STEPS))
        for name, mod in mods.items():
            card = "needs the card" if needs_card(mod) else "runs without a card"
            print(f"{name} (docs/feature-review.md section {mod.SECTION}, in {mod.DIR}; {card}):")
            for step_name, _ in mod.STEPS:
                print(f"  ssh      {step_name}")
        return 0
    board, args.host, why = boardio.pick_target(args.board, args.host)
    if why:
        print(f"smoke: {why}", file=sys.stderr)
        return 2
    args.port = args.port or boardio.console_port(board)
    if board["shared"]:
        if not args.who:
            ap.error(f"--who is required: {board['name']} is shared (the name you hold its "
                     "slot under)")
        why = boardio.slot_holder_check(args.who, board["name"])
        if why:
            print(f"smoke: {why}", file=sys.stderr)
            return 2
    password = os.environ.get("SOS_CONSOLE_PASSWORD")
    if "core" not in wanted:
        args.no_console = True                      # the console steps are core's
    if not args.no_console:
        if not password:
            print("smoke: set SOS_CONSOLE_PASSWORD, or --no-console for SSH only", file=sys.stderr)
            return 2
        if not args.port:
            print("smoke: which console? --port PATH, or list the board in boards.conf; "
                  "--no-console for SSH only", file=sys.stderr)
            return 2

    run = Run(args.verbose)
    t0 = time.monotonic()
    now = time.strftime("%Y-%m-%d %H:%M:%S UTC", time.gmtime())
    print(f"smoke run on {board['name']} ({args.host}), {now}"
          f"{', no card: card steps left out' if args.no_card else ''}")
    where = ssh_address(args.host, args.user)
    if where is None:
        print(f"{args.host} goes through a ProxyCommand or ProxyJump: not waiting for sshd")
    else:
        waited = wait_for_sshd(*where)
        if waited is None:
            print(f"smoke: sshd not reachable after {SSHD_WAIT} s ({where[0]} port {where[1]}): "
                  "is the board up and on the network?", file=sys.stderr)
            return 1
        print(f"sshd reachable after {waited:.1f} s")
    # After the wait, and once the port is there: right after a flash the console's port may
    # not be back yet, and fuser finds nothing on a port that doesn't exist.
    if not args.no_console:
        t_port = time.monotonic()
        while not os.path.exists(args.port) and time.monotonic() - t_port < 30:
            time.sleep(1)
        if not os.path.exists(args.port):
            print(f"smoke: {args.port} isn't there after 30 s: is the board on USB?",
                  file=sys.stderr)
            return 2
        if subprocess.run(["fuser", "-s", args.port]).returncode == 0:
            print(f"smoke: {args.port} is open in another program (picocom?)", file=sys.stderr)
            return 2
    if not args.no_console and "fs" in wanted and not args.no_card:
        refresh_card_check(run, args.port, password)
    ssh = boardio.Ssh(args.host, args.user)
    try:
        if not run.step("ssh login", lambda: (ssh.login(), (True, ""))[1]):
            return 1
        version = ssh.run("version", timeout=30)
        no_carrier, no_lua = ", no carrier)" in version, not has_lua(version)
        if no_carrier and not args.no_card:
            print("smoke: the image is built for no carrier (no card code): run with --no-card",
                  file=sys.stderr)
            return 2
        if "core" in wanted:
            ssh_steps(run, ssh, no_card=args.no_card, no_carrier=no_carrier, no_lua=no_lua)
            if not args.no_card:
                file_steps(run, ssh, args.host, args.user)
        else:
            # The image's commit and the glitch count for the report, whatever runs.
            ssh_steps_named(run, ssh, ("version", "glitch"))
        for name, mod in mods.items():
            if name in wanted:
                module_steps(run, ssh, name, mod, no_card=args.no_card, no_carrier=no_carrier,
                             no_lua=no_lua)
        if "core" in wanted and not args.no_console:
            console_steps(run, args.port, password, ssh)
    finally:
        ssh.close()

    f = run.facts
    print(f"image {f.get('image', '?')}, serial {f.get('serial', '?')}, "
          f"glitch detector resets since power-on: {f.get('glitch resets', '?')}")
    print(behind_main(f.get("image"), board["min_image"]))
    for line in f.get("health warn", []):
        print(f"health WARN: {' '.join(line.split())}")
    failed = run.failed()
    summary = f"{len(run.results) - len(failed)} of {len(run.results)} passed in " \
        f"{time.monotonic() - t0:.0f} s"
    if failed:
        summary += f"; FAILED: {', '.join(r[0] for r in failed)}"
    print(summary)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
