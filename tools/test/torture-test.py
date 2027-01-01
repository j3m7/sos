# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# tools/board/torture.py against a board in memory: the files, the sessions with the last kept for
# root, the rule about failed connections, the background jobs, the large-job slot. Its clock runs
# fast. The runs go side by side; prints one FAIL line for each failed check and exits with their
# number. Run by tools/test/torture-test.sh.

import contextlib
import gzip
import hashlib
import importlib.util
import io
import os
import re
import shlex
import sys
import tarfile
import tempfile
import threading
import time
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, "tools", "board"))
spec = importlib.util.spec_from_file_location("torture", os.path.join(ROOT, "tools/board/torture.py"))
tt = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tt)
import boardio  # noqa: E402
import torturelib as tl  # noqa: E402

failed = 0
TREE = re.compile(r"/torture/w\d+/")


def check(cond, what):
    global failed
    if not cond:
        failed += 1
        print(f"FAIL: {what}", flush=True)


class FastClock:
    """`speed` seconds for each real one."""

    def __init__(self, speed):
        self.speed, self.t0 = speed, time.monotonic()

    def now(self):
        return (time.monotonic() - self.t0) * self.speed

    def sleep(self, s):
        time.sleep(s / self.speed)


class Board:
    """The board: what every session shares."""

    def __init__(self, clock, sessions=3, psram=True, jobs_board=6, jobs_shell=3, filters=4, sftp=0):
        self.clock, self.places, self.psram = clock, sessions, psram
        self.jobs_board, self.jobs_shell, self.filters = jobs_board, jobs_shell, filters
        self.lock = threading.RLock()
        self.files = {}                     # path -> bytes, or None for a directory
        self.sessions = []                  # the users logged in
        self.sftp, self.transfers = sftp, []    # places of SFTP's own among them (0: none), and who has one
        self.most_sftp = 0
        self.shells = []
        self.fail_times, self.fail_most, self.turned_away = [], 0, 0
        self.log = ["2026-12-24T12:00:00.000Z notice boot: up"]
        self.big = None                     # whose the large-job slot is
        self.boot = clock.now()
        self.leak = 0
        self.most_users = 0
        self.nomem = 0                      # this many lines that write a file are refused
        self.half = False                   # ... leaving a part of the file
        self.corrupt_after = None           # writes to a worker's tree until one is stored wrong
        self.refuse_all = False
        self.unknown = ()                   # users the board doesn't have
        self.big_s = 1.5                    # seconds a large job takes
        self.runs = set()                   # files marked to run
        self.core1_id = 104                 # its number in `ps`
        self.core1 = None                   # the script on core 1: [user, path, args, its end, in the background]
        self.kept = [None, None]            # detached shells
        self.cron, self.cron_at, self.cron_most = {}, clock.now() // 60, 4
        self.lua_kb = 1 << 20               # a script gets no more than this
        self.lua_why = None                 # why an entry's Lua script doesn't start
        self.in_use = 0                     # this many looks at an entry's file find it open
        self.cron_wrong = None              # what one run of an entry writes instead of its line
        self.polls = None                   # a test image's `load polls`: us of the longest pass
        self.mute = False                   # messages between the sessions aren't shown
        self.left_open = []                 # full-screen programs whose connection was dropped
        self.nodrop = False                 # detached shells aren't kept
        self.nostop = False                 # `kill` does nothing
        self.edit_wrong = False             # `edit` saves something else

    # sessions, and the rule about failed connections (server.c)
    def failure(self, all_used):
        now = self.clock.now()
        if self.fail_times and now - self.fail_times[0] > 60:
            self.fail_times = []
        self.fail_times += [now] * (2 if all_used else 1)
        self.fail_most = max(self.fail_most, len(self.fail_times))

    def admit(self, user, sftp=False):
        with self.lock:
            if user in self.unknown:
                self.failure(False)
                raise tt.LoginRefused.read(f"ssh login to board refused for the name {user!r}: the board has no such user")
            if self.refuse_all or len(self.fail_times) >= 30 and self.clock.now() - self.fail_times[-1] < 60:
                self.turned_away += 1
                raise tt.LoginRefused.read("Connection closed by 10.0.0.9 port 22")
            if len(self.sessions) >= self.places:
                raise tt.LoginRefused.read("Received disconnect: Too many connections: all "
                                           f"{self.places} SSH sessions are in use, try again later")
            users = sum(u != "root" for u in self.sessions)
            if user != "root" and users >= self.places - 1:
                self.failure(len(self.sessions) + 1 >= self.places)
                self.log.append(f"2026-12-24T12:00:01.000Z notice ssh: {user} refused: {tl.KEPT_FOR_ROOT}")
                raise tt.LoginRefused.read(f"ssh login to board refused for the name {user!r}: the board has "
                                           "no such user, or this machine's key is not listed for it")
            if self.sftp:                   # logged in: is there a place of this kind (ssh_login_admit_kind())
                shells = list(self.sessions)
                for u in self.transfers:
                    shells.remove(u)
                most = self.places - self.sftp
                if sftp and len(self.transfers) >= self.sftp:
                    raise tt.LoginRefused.read("subsystem request failed on channel 0\nConnection closed")
                if not sftp and (len(shells) >= most or
                                 user != "root" and sum(u != "root" for u in shells) >= most - 1):
                    why = tl.SHELL_KEPT_FOR_ROOT if len(shells) < most else "all shell sessions are in use"
                    self.log.append(f"2026-12-24T12:00:01.000Z notice auth: a login as {user} refused: {why}")
                    raise tt.LoginRefused.read(f"no session for you now: {why}\r\n")
                if sftp:
                    self.transfers.append(user)
                    self.most_sftp = max(self.most_sftp, len(self.transfers))
            self.sessions.append(user)
            self.most_users = max(self.most_users, sum(u != "root" for u in self.sessions))

    def drop(self, user, sftp=False):
        with self.lock:
            if user in self.sessions:
                self.sessions.remove(user)
                if sftp and self.sftp:
                    self.transfers.remove(user)

    # what goes on by itself: cron's minute (src/cron/cron.c), a script's end (src/script/)
    def tick(self):
        with self.lock:
            minute = self.clock.now() // 60
            if minute > self.cron_at:
                self.cron_at = minute
                for e in list(self.cron.values()):
                    if e["every"] == "1m":
                        self.scheduled(e)
            c = self.core1
            if c and c[4] and c[1].endswith("follow.lua"):
                source, out, last = c[2]
                data = self.files.get(source, b"")
                if data.endswith(last.encode() + b"\n"):
                    self.put(out, f"{hashlib.sha256(data).hexdigest()} {len(data)}\n".encode())
                    self.core1 = None
            elif c and self.clock.now() > c[3]:
                self.core1 = None

    def scheduled(self, e):
        w, e["last"] = e["what"].split(), "ok"
        if w[0] == "lua":
            why = self.lua_why or self.core1 and "a script is already running (one at a time; see 'ps')"
            if why:
                e["last"], log = "refused", f"/home/{e['user']}/cron.log"
                n = next(n for n, x in self.cron.items() if x is e)
                self.files[log] = self.files.get(log, b"") + f"2026-12-24 12:00:00 cron {n}: refused: {why}\n".encode()
            else:
                self.put(w[1] + ".txt", self.files.get(w[1] + ".txt", b"") + b"tick\n")
        else:
            sh = Shell.__new__(Shell)
            sh.b, sh.user, sh.bg = self, e["user"], {}
            sh.line(e["what"] if not self.cron_wrong else self.cron_wrong + " >> " + e["what"].split(" >> ")[-1])
        e["at"] = f"2026-12-24 12:{int(self.cron_at) % 60:02d} UTC"

    # files
    def put(self, path, data):
        with self.lock:
            if os.path.dirname(path) not in self.files:
                return "no such directory"
            if self.corrupt_after is not None and len(data) > 1000 and TREE.search(path):
                self.corrupt_after -= 1
                if self.corrupt_after == 0:
                    data = data[:500] + bytes([data[500] ^ 1]) + data[501:]
            self.files[path] = data
        return ""

    def children(self, d):
        return sorted(p for p in self.files if os.path.dirname(p) == d and p != d)

    def remove(self, path):
        for p in [p for p in self.files if p == path or p.startswith(path + "/")]:
            del self.files[p]


LONG = 1e12                                 # when a detached shell's job ends: once it is taken up again


class Shell:
    def __init__(self, board, user):
        self.b, self.user = board, user
        board.admit(user)
        self.last_prompt = f"{user}@fake{'#' if user == 'root' else '>'} "
        self.bg, self.open, self.between, self.last = {}, True, "", ""
        with board.lock:
            board.shells.append(self)

    def close(self):
        if self.open:
            self.open = False
            with self.b.lock:
                self.b.shells.remove(self)
            self.b.drop(self.user)

    def busy(self):
        now = self.b.clock.now()
        return any(t is None or t > now for t in self.bg.values())

    def drop(self):
        """The connection gone (session_dropped(), detach_shell())."""
        self.open = False
        b = self.b
        with b.lock:
            b.drop(self.user)
            if self.busy() and not b.nodrop:
                free = [i for i, k in enumerate(b.kept) if k is None]
                i = next(iter(free or [i for i, k in enumerate(b.kept) if not k.busy()]), None)
                if i is not None:
                    b.kept[i] = self
                    return
                b.log.append("2026-12-24T12:00:02.000Z warning sshd: session 2 not detached (no room): ended")
            b.shells.remove(self)

    def attach(self, label, timeout=30.0):
        b, i = self.b, int(label[1:]) - 1
        with b.lock:
            t = b.kept[i] if i < len(b.kept) else None
            if t is None or t.user != self.user:
                return f"attach: no detached shell {label} of yours ('attach' lists them)"
            b.kept[i] = None
            b.shells.remove(t)
            self.last, now = t.last, b.clock.now()
            self.bg = {n: now + 1 if t and t >= LONG else t for n, t in t.bg.items()}
        return f"attached to {label} (detached 0m ago)\n" + "".join(f"[{n}] running: x\n" for n in self.bg)

    def run(self, line, timeout=30.0):
        if not self.open or self.b.refuse_all:
            raise boardio.Error("connection closed")
        self.b.clock.sleep(0.3)
        self.b.tick()
        if line != "attach":
            self.last = line
        if line.endswith(" &"):
            return self.background(line[:-2])
        return self.line(line)

    def background(self, line):
        with self.b.lock:
            board = sum(len(s.bg) for s in self.b.shells)
            if len(self.bg) >= self.b.jobs_shell:
                return f"{line.split()[0]}: this shell has {self.b.jobs_shell} background jobs already ('jobs')"
            if board >= self.b.jobs_board and self.bg:
                return f"{line.split()[0]}: too many background jobs ({board} on the board)"
            n = min(set(range(1, 9)) - set(self.bg))
            self.bg[n] = None if line.startswith("tail -f") else self.b.clock.now() + (LONG if "/long" in line else 0.5)
        if not line.startswith("tail -f"):
            self.line(line)
        return f"[{n}] {line}"

    def line(self, line):
        b, target, more = self.b, None, False
        quoted = []                         # what is in quotes, out of the way of '|' and '>'

        def away(m):
            quoted.append(m.group(0))
            return f"\0{len(quoted) - 1}\0"

        def back(x):
            return re.sub("\0(\\d+)\0", lambda m: quoted[int(m.group(1))], x)
        line = re.sub("\"[^\"]*\"|'[^']*'", away, line)
        for mark in (" >> ", " > "):
            if mark in line:
                line, target = line.split(mark)
                more = mark == " >> "
                break
        stages = list(map(back, line.split(" | ")))
        if stages[0].split()[0] in ("tar", "gzip", "gunzip", "zcat", "unzip"):
            with b.lock:
                if b.big:
                    return f"{stages[0].split()[0]}: busy: {b.big} is running in another shell"
                b.big = stages[0].split()[0]
            b.clock.sleep(b.big_s)
        try:
            if target and b.nomem and "/seed/" not in target and TREE.search(target):
                b.nomem -= 1
                if b.half:
                    b.put(target, b"half")
                return "cat: not enough memory"
            data, said = self.command(shlex.split(stages[0]))
        finally:
            if stages[0].split()[0] == b.big:
                b.big = None
        if len(stages) - 1 > b.filters:
            return f"grep: {b.filters} filters in a line at most"
        for s in stages[1:]:
            data = self.filter(s.split(), data)
        if target:
            was = b.files.get(target, b"") if more else b""
            return said + b.put(target, was + data)
        return (data.decode("utf-8", "replace") + said).rstrip("\n")

    @staticmethod
    def filter(w, data):
        lines = data.splitlines(keepends=True)
        if w[0] == "grep":
            lines = [x for x in lines if (w[-1].encode() in x) == (w[1] != "-v")]
        elif w[0] in ("head", "tail"):
            n = int(w[1])
            lines = lines[:n] if w[0] == "head" else lines[-n:]
        elif w[0] == "wc":
            return b"%d %d %d\n" % (data.count(b"\n"), len(data.split()), len(data))
        elif w[0] == "sha256sum":
            return hashlib.sha256(data).hexdigest().encode() + b"  -\n"
        return b"".join(lines)

    def command(self, w):
        b, c, args = self.b, w[0], w[1:]
        with b.lock:
            f = b.files
            if c == "echo":
                return (" ".join(args) + "\n").encode(), ""
            if c == "which":
                return f"{args[0]}: /var/bin/{args[0]} (native)\n".encode(), ""
            if c == "mkdir":
                f[args[0]] = None
            elif c == "rm":
                if args[-1] not in f:
                    return b"", f"rm: {args[-1]}: no such file or directory"
                b.remove(args[-1])
            elif c == "cat":
                if args[0] not in f:
                    return b"", f"cat: {args[0]}: no such file or directory"
                if b.in_use and re.search(r"/(?:line|script)\d+\.txt$", args[0]):
                    b.in_use -= 1
                    return b"", f"cat: {args[0]}: in use by another command"
                return b"".join(f[a] for a in args), ""
            elif c in ("cp", "mv"):
                b.put(args[1], f[args[0]])
                if c == "mv":
                    del f[args[0]]
                else:
                    return b"", f"copied {len(f[args[1]])} bytes in 5 ms (3 KB/s)"
            elif c == "sh":
                return "".join(self.line(x) + "\n" for x in f[args[0]].decode().splitlines()).encode(), ""
            elif c == "ls":
                if args[-1] not in f:
                    return b"", f"ls: {args[-1]}: no such file or directory"
                if args[0] == "-A":
                    return "\n".join(map(os.path.basename, b.children(args[-1]))).encode(), ""
                return "".join(
                    f"{'drwxr-xr-x' if f[p] is None else '-rw-r--r--'} {self.user} {self.user} "
                    f"{len(f[p] or b'')} Dec 24 12:00 UTC {os.path.basename(p)}\n"
                    for p in b.children(args[-1])).encode(), ""
            elif c == "sha256sum":
                return "".join(f"{hashlib.sha256(f[a]).hexdigest()}  {a}\n" for a in args).encode(), ""
            elif c == "jobs":
                now = b.clock.now()
                self.bg = {n: t for n, t in self.bg.items() if t is None or t > now}
                return b"[1] running" if self.bg else b"no background jobs", ""
            elif c == "kill" and args[0][0] == "%":
                self.bg.pop(int(args[0][1:]), None)
            elif c == "tail":
                name = os.path.basename(args[-1])
                if name == "cron.log":
                    return b"".join(f.get(args[-1], b"").splitlines(keepends=True)[-int(args[0]):]), ""
                return ("\n".join(b.log[-40:]) if name == "auth.log" else f"tail: {name}: no such file").encode(), ""
            else:
                return getattr(self, "do_" + c.replace("-", "_"), self.unknown)(args), ""
        return b"", ""

    def unknown(self, args):
        return b"unknown command"

    def do_chmod(self, args):
        self.b.runs.add(args[1])
        return b""

    def do_attach(self, args):
        return "".join(f"d{i + 1}  {k.last:<36s} 0m ago, {'running' if k.busy() else 'idle'}\n" for i, k in enumerate(self.b.kept)
                       if k and k.user == self.user).encode() or b"attach: no detached shells of yours"

    def do_wall(self, args):
        others = [s for s in self.b.shells if s is not self]
        if not self.b.mute:
            for s in others:
                s.between += f"[wall 12:00 UTC {self.user}/2] {' '.join(args)}\n"
        return f"sent to {len(others)} shell{'s' if len(others) != 1 else ''}".encode()

    def do_ps(self, args):
        c = self.b.core1
        if not c:
            return b"nothing runs (a shell's background commands: 'jobs')"
        what = c[1] + "".join(" " + a for a in c[2]) if self.user in (c[0], "root") else "-"
        return (" ID  USER   WHERE  STATE  AGE   CPU  MEMORY  WHAT\n"
                f"{self.b.core1_id}  {c[0]}  {'-' if c[4] else '1'}      runs    3s  2.9s    2 MB  {what}").encode()

    def do_kill(self, args):
        b = self.b
        if not b.core1 or args != [str(b.core1_id)]:
            return f"kill: no program {args[0]} ('ps')".encode()
        path = " ".join([b.core1[1], *b.core1[2]])
        if not b.nostop:
            b.core1 = None
        return f"stopping {b.core1_id} {path}".encode()

    def do_lua(self, args):
        """Runs without the board's lock held while it takes its time."""
        b, limit, bg = self.b, 2048, False
        if args[0] == "-m":
            limit, args = int(args[1][:-1]), args[2:]
        if args[0] == "-b":
            bg, args = True, args[1:]
        path, args = args[0], args[1:]
        if b.core1:
            return b"lua: a script is already running (one at a time; see 'ps')"
        if path != "-e" and path not in b.runs:
            return f"lua: {path}: not marked to run: chmod +x".encode()
        b.core1_id += 1
        b.core1 = [self.user, path, args, b.clock.now() + 120, bg]
        if bg:
            return f"{path} runs in the background; output goes to the log ('dmesg'). 'ps', 'kill'.".encode()
        name, out = os.path.basename(path), ""
        if name == "la.lua":
            out = f"la ok {args[0]} {args[1]}"
        elif name == "timers.lua":
            out = f"ticks {args[0]}"
        elif name == "fill.lua":
            most = min(limit, b.lua_kb) * 9 // 10
            out = "".join(f"held {k}\n" for k in range(16, most, 16)) + "lua: not enough memory"
        elif name == "-e":
            out = "1"
        b.lock.release()
        try:
            b.clock.sleep(2)
        finally:
            b.lock.acquire()
        b.core1 = None
        return out.encode()

    others = ""                     # entries of the user's that aren't the run's

    def do_cron(self, args):
        b, line = self.b, ""
        mine = {n: e for n, e in sorted(b.cron.items()) if self.user in ("root", e["user"])}
        if not args:
            line += self.others if self.user != "root" else ""
            for n, e in mine.items():
                user = " user=1001" if self.user == "root" else ""
                last = f"; last: {e['at']}, {e['last']} after 0 s" if e["last"] else ""
                line += f"{n} every {e['every']} limit=2{user} on {e['what']}\n"
                line += (f"    of {e['user']}\n" if user else "") + f"    next: 2026-12-24 12:01 UTC{last}\n"
            return (line or "cron: no entries ('cron add' adds one; 'man cron')").encode()
        if args[0] == "status":
            return b"cron: on\nrunning: nothing"
        if args[0] == "del":
            if int(args[1]) not in mine:
                return f"cron: no entry {args[1]}".encode()
            del b.cron[int(args[1])]
            return f"cron: entry {args[1]} deleted".encode()
        if len(mine) >= b.cron_most:
            return f"cron: you have {b.cron_most} entries, the most a user has ('cron del' one)".encode()
        n = min(set(range(1, 17)) - set(b.cron))
        b.cron[n] = {"user": self.user, "every": args[2], "what": args[args.index("--") + 1], "last": None, "at": None}
        return f"cron: entry {n} added: next run 2026-12-24 12:01 UTC".encode()

    def do_tar(self, args):
        f, buf = self.b.files, io.BytesIO()
        if args[0] in ("cf", "czf"):
            with tarfile.open(fileobj=buf, mode="w:gz" if "z" in args[0] else "w") as t:
                top = args[3] + "/" + args[4]
                for p, d in f.items():
                    if d is not None and p.startswith(top + "/"):
                        i = tarfile.TarInfo(p[len(args[3]) + 1:])
                        i.size = len(d)
                        t.addfile(i, io.BytesIO(d))
            f[args[1]] = buf.getvalue()
        else:
            with tarfile.open(fileobj=io.BytesIO(f[args[1]])) as t:
                for i in t:
                    f[args[3] + "/" + i.name] = t.extractfile(i).read()
        return b"3 files, 1 directories: 2 KB in 1 s (2 KB/s)"

    def do_gzip(self, args):
        f = self.b.files
        if args[0] == "-c":
            return gzip.compress(f[args[1]], 1)
        f[args[0] + ".gz"] = gzip.compress(f.pop(args[0]), 1)
        return b"h.gz: 1 bytes from 2 (50%) in 1 ms (1 KB/s)"

    def do_gunzip(self, args):
        self.b.files[args[0][:-3]] = gzip.decompress(self.b.files.pop(args[0]))
        return b"h: 2 bytes in 1 ms (1 KB/s)"

    def do_zcat(self, args):
        return gzip.decompress(self.b.files[args[0]])

    def do_unzip(self, args):
        with zipfile.ZipFile(io.BytesIO(self.b.files[args[0]])) as z:
            for n in z.namelist():
                self.b.files[args[2] + "/" + n] = z.read(n)
        return b"3 files, 0 directories: 1 KB"

    def do_uptime(self, args):
        s = int(self.b.clock.now() - self.b.boot)
        return f"up 0d {s // 3600:02d}:{s // 60 % 60:02d}:{s % 60:02d} (last reset: reboot)".encode()

    def do_mem(self, args):
        b = self.b
        used = 90000 + 31000 * len(b.shells) + b.leak
        ps = "psram: 1000 in use, 8000000 total, largest request it surely meets 4000000; 0 bulk requests went to SRAM\n"
        return (f"heap:  {used} in use, {used + 9000} top, 380000 total\n       largest free block "
                f"{380000 - used - 5000} (9 above the top)\n{ps if b.psram else ''}  shell    31000        0, 40000 peak\n"
                "lwip:  900 in use, 9000 peak, 30000 total (lwIP's own heap)\nstack: 4400 peak of 16384 bytes\n").encode()

    def do_load(self, args):
        if args == ["polls", "reset"] and self.b.polls:
            return b"load polls: counting from now"
        if args == ["polls"] and self.b.polls:
            us = self.b.polls
            return (f"61 s, 90000 passes: work 410.5 us avg, {us} us max (12 s ago)\n"
                    "between passes: 200.1 us avg, 100000 us max, 80000 gaps\n"
                    f"card: 900 calls, 4000 ms, longest 90000 us; in the longest pass 12 calls, {us // 2} us, longest 9000 us\n"
                    "section            runs    avg us    max us    slow   share   longest\n"
                    "wifi              90000      20.0       900       0    5.0%       100\n"
                    f"card job            100       1.0         9       0    0.1%         0\n"
                    f"sshd              90000     300.0 {us:9d}      40   80.0% {us - 100:9d}\n").encode()
        if args:
            return b"usage: load"
        return b"core 0:   20 %\npass:    0.4 ms avg, 31 ms max, 100000 passes (last minute); now 0.4 ms avg, 9 ms max"

    def do_health(self, args):
        return b"resets   PASS  fine\nheap     PASS  ok\ncard     PASS  ok"

    def do_sd(self, args):
        return b"card:   SDHC\nerrors: since init 0 failed, 0 retried, 0 timeouts; since boot 0 failed, 0 retried, 0 timeouts\nvolume: ext4, 100 MB, 60 MB free, block 4096 bytes"

    def do_wifi(self, args):
        return (b"pools:  packets 1/32 in use (most 9, 0 failures); segments most 8/64 (0 failures); connections "
                b"most 5/12 (0 failures); heap most 9000/30000 (0 failures)")

    def do_who(self, args):
        b = self.b
        return "\n".join(["  0  console                  usb                      no   1h"] + [
            f"  {i + 1}  {u + '/' + str(i + 1):<24s} ssh 10.0.0.2             no   0m" for i, u in enumerate(b.sessions)] + [
            f"  d{i + 1} {k.user:<24s} (detached 0m)" for i, k in enumerate(b.kept) if k]).encode()

    def do_dmesg(self, args):
        return "\n".join(self.b.log[-25:]).encode()

    def do_version(self, args):
        return b"SOS v9.9.9 (0123456789ab)\nfeatures: files"

    def do_reboot(self, args):
        self.b.boot, self.b.kept = self.b.clock.now(), [None, None]
        for s in list(self.b.shells):
            s.close()
        raise boardio.Error("connection closed")


class Sftp:
    def __init__(self, board, user):
        self.b, self.user, self.open, self.half = board, user, True, None
        board.admit(user, sftp=True)

    def run(self, commands, timeout=600.0):
        lines, errors = [], []
        for c in commands:
            w = c.split()
            with self.b.lock:
                f = self.b.files
                if w[0] == "put":
                    with open(w[1], "rb") as fh:
                        why = self.b.put(w[2], fh.read())
                    errors += [why] if why else []
                elif w[0] == "get":
                    with open(w[2], "wb") as fh:
                        fh.write(f[w[1]])
                elif w[0] == "ls":
                    if w[-1] not in f:
                        errors.append(f"Can't ls: \"{w[-1]}\" not found")
                    lines += [f"{'drwxr-xr-x' if f[p] is None else '-rw-r--r--'}    1 1000 1000 "
                              f"{len(f[p] or b''):8d} Dec 24 12:00 {p}" for p in self.b.children(w[-1])]
                elif w[0] == "mkdir":
                    f[w[1]] = None
                elif w[0] == "chmod":
                    self.b.runs.add(w[2])
                elif w[0] == "rename":
                    f[w[2]] = f.pop(w[1])
                elif w[0] in ("rm", "rmdir"):
                    if w[1] in f:
                        del f[w[1]]
                    else:
                        errors.append("not found")
        self.b.clock.sleep(1)
        return 1.0, lines + errors, errors

    def send(self, command):
        self.half = command.split()

    def kill(self):
        if self.half:
            with open(self.half[1], "rb") as fh:        # no put(): the harness removes this one unread
                self.b.files[self.half[2]] = fh.read()[:3000]
        self.close()

    def close(self):
        if self.open:
            self.open = False
            self.b.drop(self.user, sftp=True)


class Tty:
    """A terminal's end of a session: the shell with its echo, and as much of `edit`, `more` and
    `watch` as the harness types at. Rows are sent as src/edit/screen.c sends them, whole and only
    those that changed. Written from that source: never compared with what the real programs send."""

    def __init__(self, board, user):
        self.sh, self.b = Shell(board, user), board
        self.last_prompt = self.sh.last_prompt
        self.out, self.typed, self.program, self.sized = b"", "", None, False
        self.shown = {}

    def read(self, timeout):
        data, self.out = self.out[:700], self.out[700:]     # in pieces, cut anywhere
        return data

    def close(self, at_prompt=True):
        if self.program:                    # the board keeps the shell, its program running
            self.b.left_open.append(self.program)
        self.sh.close()

    def write(self, data):
        text = data.decode()
        if self.program and text == "\x1b[24;160R":
            self.draw()
        elif self.program:
            self.key(text)
        else:
            line, enter, _ = text.partition("\r")
            self.out += line.encode()
            if enter:
                self.enter(line)

    def enter(self, line):
        self.out += b"\r\n"
        w = line.split()
        if w[0] in ("edit", "more", "watch"):
            if self.b.nomem and w[0] == "edit":
                self.b.nomem -= 1
                self.out += b"edit: not enough memory\r\n" + self.last_prompt.encode()
                return
            self.program, self.path, self.shown = w[0], w[-1], {}
            self.lines, self.at, self.saved, self.tenths, self.warned = [""], 0, "", 20, False
            self.keyed = False
            self.out += b"\x1b[?1049h\x1b[?7l\x1b[999;999H\x1b[6n"
            return
        text = self.sh.run(line)
        self.out += ((text + "\n" if text else "") + self.last_prompt).replace("\n", "\r\n").encode()

    def key(self, k):
        self.keyed = True
        if self.program == "edit":
            if k == "\x11":
                if self.saved or self.warned:
                    return self.leave()
                self.warned = True          # not saved: once more
            elif k == "q" and self.warned:
                self.warned = False
            if k == "\x13":
                data = "\n".join(self.lines).encode()
                self.b.put(self.path, data[::-1] if self.b.edit_wrong else data)
                self.saved = f"saved, {len(data)} bytes"
            elif k == "\r":
                self.lines.append("")
            else:
                self.lines[-1] = self.lines[-1][:-1] if k == "\x7f" else self.lines[-1] + k
        elif k == "q":
            return self.leave()
        elif self.program == "more":
            self.at += {"j": 1, "k": -1, " ": 22, "b": -22}.get(k, 0)
        else:
            self.tenths += {"+": 5, "-": -5}.get(k, 0)
        self.draw()

    def draw(self):
        rows, cursor = {}, (24, 1)
        if self.program == "edit":
            rows = {i + 1: x for i, x in enumerate(self.lines)}
            cursor = (len(self.lines), len(self.lines[-1]) + 1)
            rows[23] = f"\x1b[7m t1.txt      line {cursor[0]}/{cursor[0]} col {cursor[1]} \x1b[m"
            rows[24] = self.saved
        elif self.program == "more":
            rows[24] = "q quits, h lists the keys" if not self.keyed else f"\x1b[7m text.txt        lines {self.at + 1}-{self.at + 23}/... 3% \x1b[m"
        else:
            rows[1] = f"Every {self.tenths // 10}.{self.tenths % 10} s: mem        up 0:01:02"
        self.out += b"\x1b[?25l"
        for r in range(1, 25):
            x = rows.get(r, "~" if self.program == "edit" else "")
            if self.shown.get(r) != x:
                self.shown[r] = x
                self.out += f"\x1b[{r};1H\x1b[K{x}".encode()
        self.out += f"\x1b[{cursor[0]};{cursor[1]}H\x1b[?25h".encode()

    def leave(self):
        self.program = None
        self.out += b"\x1b[24;1H\x1b[K\x1b[?25h\x1b[?7h\x1b[?1049l" + self.last_prompt.encode()


class Target:
    def __init__(self, board):
        self.b = board

    def shell(self, user):
        return Shell(self.b, user)

    def tty(self, user):
        return Tty(self.b, user)

    def sftp(self, user):
        return Sftp(self.b, user)

    def scp(self, user, source, dest, up):
        s = Sftp(self.b, user)
        s.run([f"put {source} {dest}" if up else f"get {source} {dest}"])
        s.close()
        return 1.0, ""

    def wait_up(self):
        self.b.failure(False)
        return True


def run(name, board_args=(), args=(), during=None, speed=90, quick=True, slot=None):
    """One run on a fake board: (the exit status, the Run, the board, the report, its directory)."""
    clock = FastClock(speed)
    board = Board(clock, **dict(board_args))
    out = os.path.join(TMP, name)
    os.makedirs(out)
    a = tt.parse_args(["run", "--who", "T", *(["--quick"] if quick else []), "--minutes", "1.2", *args])
    r = tt.Run(a, "fake", Target(board), out, clock=clock, slot=slot)
    if during:
        during(board, r)
    code = r.go()
    with open(os.path.join(out, "report.md")) as f:
        text = f.read()
    return code, r, board, text, out


def when_paused(r, what, until=lambda: True, each=False):
    """what() right after the run's first pause, or each phase's (each) or each mix's ("mix"), then nothing goes on in the
    run's own thread until until() is true or the run stops. The run leaves the time of a pause out
    of its phase, so what a check needs has happened however slowly this machine runs the threads."""
    real, seen = r.pause, set()

    def pause(phase, mix):
        real(phase, mix)
        key = mix if each == "mix" else phase.name if each else ""
        if key in seen or r.stopping():
            return
        seen.add(key)
        what()
        end = time.monotonic() + 90
        while not until() and not r.stopping() and time.monotonic() < end:
            time.sleep(0.005)
    r.pause = pause


# --- whole runs ------------------------------------------------------------------------------------

def normal():
    def busy(b, r):
        def enough():
            did = {n: dict(c) for n, c in list(r.phase.lanes.items())}      # a look makes no lane
            return all(did.get("files", {}).get("ops", 0) > 3 if n == "files" else
                       did.get("sftp", {}).get("ups", 0) > 0 for n in
                       (["files"] if r.phase.name.startswith("files") else
                        ["sftp"] if r.phase.name.startswith("sftp") else ["files", "sftp"])) and r.phase.samples
        when_paused(r, lambda: None, enough, each=True)
    code, r, b, text, out = run("normal", args=["--only", "files,sftp"], during=busy)
    check(code == 0, f"a healthy board: {code}, {r.hard}, {r.couldnt}, {r.failures[:3]}")
    found = dict(r.limits)
    check((found["SSH sessions"], found["SSH sessions users may hold"], found["Background jobs of a shell"],
           found["Background jobs on the board"], found["Filters in a line"]) == (3, 2, 3, 6, 4), f"limits: {found}")
    check([(p.level, p.workers) for p in r.phases] == [(1, 1), (1, 1), (2, 2)], "phases")
    check(all(p.pauses and p.samples and p.seconds > 0 for p in r.phases), "each phase paused and sampled")
    check(r.phases[0].lanes["files"]["ops"] > 3 and r.phases[1].lanes["sftp"]["up"] > 0, "both lanes worked")
    both = {n: dict(c) for n, c in r.phases[2].lanes.items()}
    check(both.get("files", {}).get("ops", 0) > 3 and both.get("sftp", {}).get("ups", 0) > 0,
          f"both lanes at once at level 2: {both}")
    check(b.fail_most < 10 and b.turned_away == 0, f"{b.fail_most} failed connections counted by the board")
    check(not any(tt.TOP in p for p in b.files) and not b.sessions, "nothing left on the board")
    check("against level 1" in text and "largest free block" in text and text.startswith("# Torture run on fake: PASS"),
          "the report")
    with open(os.path.join(out, "samples.csv")) as f:
        check(len(f.readlines()) > 3, "samples.csv")


def all_lanes():
    """More lanes than sessions: they take turns, and one mix comes up twice."""
    def busy(b, r):
        since = {}

        def now():
            return {n: dict(c) for n, c in list(r.phase.lanes.items())}

        def enough():
            did = now()
            return all(did.get(n, {}).get(k, 0) > since.get(n, {}).get(k, 0) + more for n, k, more in
                       (("files", "ops", 2), ("sftp", "ups", 0), ("typing", "typed", 0), ("core1", "scripts", 0),
                        ("cron", "cron_runs", 0), ("cron", "shown", 0)) if n in r.mix)
        real = r.pause

        def pause(phase, mix):
            r.mix = mix
            real(phase, mix)
        r.pause = pause
        when_paused(r, lambda: (since.clear(), since.update(now())), enough, each="mix")
    code, r, b, text, _ = run("all", args=["--level", "2", "--minutes", "5"], during=busy)
    check(code == 0, f"all lanes: {code}, {r.hard}, {r.couldnt}, {r.failures[:3]}")
    did = {n: dict(c) for n, c in r.phases[0].lanes.items()}
    check(set(did) == {"files", "sftp", "typing", "core1", "cron"}, f"every lane had its turn: {sorted(did)}")
    mixes = [x["mix"] for x in r.phases[0].pauses]
    check(len(set(mixes)) == 5 and len(mixes) > 5, f"five mixes, one of them twice: {mixes}")
    check(b.most_users == 2 and b.fail_most < 10, f"{b.most_users} users' sessions, {b.fail_most} failed")
    found = dict(r.limits)
    check(found["cron entries of claude"] == "4" and "Detached shells" not in found, f"limits: {found}")
    check(not b.cron and b.kept == [None, None] and not b.sessions and not any(tt.TOP in p for p in b.files),
          f"nothing left on the board: {b.cron} {b.kept}")
    check("| edit |" in text and "Lua scripts" in text and "scheduled runs" in text, "the report has the new lanes")


def lanes_alone():
    """Level 1 of the new lanes, with a user's own cron entries on the board: they stay."""
    theirs = {1: {"user": "claude", "every": "6h", "what": "sh /home/claude/backup.sh", "last": None, "at": None},
              3: {"user": "jmartinez", "every": "1m", "what": "echo torture >> /home/jmartinez/mine.txt", "last": None, "at": None}}

    def before(b, r):
        b.cron.update({n: dict(e) for n, e in theirs.items()})
        b.files.update({"/home": None, "/home/jmartinez": None})
        b.polls = 844000

        def enough():
            did = {n: dict(c) for n, c in list(r.phase.lanes.items())}
            lane, key = {"typing alone": ("typing", "typed"), "core1 alone": ("core1", "scripts"),
                         "cron alone": ("cron", "cron_runs")}[r.phase.name]
            return did.get(lane, {}).get(key, 0) > 1
        when_paused(r, lambda: None, enough, each=True)
    code, r, b, text, _ = run("alone", args=["--level", "1", "--only", "typing,core1,cron"], during=before)
    check(code == 0, f"the new lanes alone: {code}, {r.hard}, {r.couldnt}, {r.failures[:3]}")
    check({n: e["what"] for n, e in b.cron.items()} == {n: e["what"] for n, e in theirs.items()},
          f"the users' own entries stay: {b.cron}")
    check("left alone" in dict(r.limits)["cron entries of claude"], "the report says so")
    check("844 ms: sshd 843.9, wifi 0.1; the card 422.0 in 12 calls" in text, "a test image's longest pass")


def cron_writes_wrong():
    def later(b, r):
        when_paused(r, lambda: setattr(b, "cron_wrong", "echo bad"), lambda: False)
    code, r, b, text, _ = run("cron-bad", args=["--level", "2", "--only", "cron", "--minutes", "5"], during=later)
    check(code == 1 and r.hard and r.hard.check == "contents", f"a wrong run of cron's: {code} {r.hard} {r.couldnt}")
    check(not b.cron and any("/torture/" in p for p in b.files), f"after a hard failure no entry runs on, the files stay: {b.cron}")
    check("still on the board: `cron del" not in text, "and the report names none")


def one_limit(name, only, fault, want, minutes="5"):
    """A fault that is recorded, the run going on: the verdict is FAIL, and only of that kind."""
    def later(b, r):
        when_paused(r, lambda: fault(b), lambda: r.failures)
    code, r, b, _, _ = run(name, args=["--level", "2", "--only", only, "--minutes", minutes], during=later)
    kinds = {k for k, _, _ in r.failures}
    check(code == 1 and not r.hard and not r.couldnt and kinds - {"refused: core1"} == want, f"{name}: {code} {kinds} {r.hard} {r.couldnt}")
    check(not b.cron and not any(tt.TOP in p for p in b.files), f"{name}: cleaned up")


def edit_wrong():
    def later(b, r):
        when_paused(r, lambda: setattr(b, "edit_wrong", True), lambda: False)
    code, r, _, _, _ = run("edit-bad", args=["--level", "2", "--only", "typing"], during=later)
    check(code == 1 and r.hard and r.hard.check == "contents", f"what edit saved: {code} {r.hard} {r.couldnt}")


def level_three():
    """What waits for level 3: detached shells taken up again, and tries past a limit."""
    def later(b, r):
        r.a.level, r.plan = [3], lambda: [(3, "x", ["detached", "core1", "cron", "core1"], 4, 300)]

        def enough():
            d = {n: dict(c) for n, c in list(r.phase.lanes.items())}
            past = {(k[0], k[1]) for k in list(r.phase.refusals)}
            return d.get("detached", {}).get("detached", 0) > 1 and {("core1", "core1"), ("cron", "cron")} <= past
        when_paused(r, lambda: None, enough)
    code, r, b, _, _ = run("three", {"sessions": 5}, during=later)
    check(code == 0 and all(k[2] for k in r.phase.refusals), f"level 3's parts: {code} {r.hard} {r.couldnt} {r.failures[:3]} {r.phase.refusals}")
    check(r.phase.lanes["detached"]["detached"] > 1 and b.kept == [None, None] and not b.cron, "all taken up again")
    check(dict(r.limits)["Detached shells"] == 2, f"the detached shells' limit: {r.limits}")

    def gone(b, r):
        r.a.level, r.plan = [3], lambda: [(3, "x", ["detached"], 1, 300)]
        when_paused(r, lambda: setattr(b, "nodrop", True), lambda: r.failures)
    code, r, _, _, _ = run("three-gone", during=gone)
    check(code == 1 and {k for k, _, _ in r.failures} == {"a detached shell with jobs is gone"},
          f"a detached shell that is gone: {code} {r.failures[:2]} {r.hard} {r.couldnt}")


def detached_search():
    """What the search for the detached shells' limit leaves when it ends early."""
    def lost(b, r):
        r.a.level = [3]

        def check_slot():
            if b.kept[0]:
                r.slot_lost = True
                raise tt.CouldntRun("slot: held by 'Bob'")
        r.check_slot = check_slot
    code, r, b, _, _ = run("search-slot", during=lost)
    check(code == 2 and b.kept[0] and any(tt.TOP in p for p in b.files), f"the slot lost: no line more: {code} {r.couldnt} {b.kept}")

    def broken(b, r):
        r.a.level = [3]
        real = r.attached

        def attached():
            if b.kept[0] and not b.log[-1].endswith("asked"):
                b.log.append("2026-12-24T12:00:09.000Z notice x: asked")
                raise tt.CouldntRun("no answer")
            return real()
        r.attached = attached
    code, r, b, _, _ = run("search-broken", during=broken)
    check(code == 2 and b.kept == [None, None], f"the first dropped shell is ended all the same: {code} {r.couldnt} {b.kept}")


def cron_cases():
    def level2(name, fault, until):
        def later(b, r):
            when_paused(r, lambda: fault(b), lambda: until(b, r))
        return run(name, args=["--level", "2", "--only", "cron", "--minutes", "5"], during=later)
    code, r, b, _, _ = level2("cron-use", lambda b: setattr(b, "in_use", 6), lambda b, r: not b.in_use)
    check(code == 0 and not b.in_use, f"an entry's file in use is no wrong file: {code} {r.hard} {r.failures[:2]}")

    def full(b, r):
        when_paused(r, lambda: setattr(b, "cron_most", 0), lambda: any(k[1] == "cron" for k in list(r.phase.refusals)))
    code, r, b, _, _ = run("cron-full", args=["--level", "2", "--only", "cron", "--minutes", "5"], during=full)
    check(code == 0 and not b.cron, f"a table others filled: {code} {r.hard} {r.failures[:2]}")

    def theirs(text):
        def before(b, r):
            real = r.target.shell

            def shell(user):
                sh = real(user)
                sh.others = text
                return sh
            r.target.shell = shell
        return before
    note = ("9 every 1h limit=2 on sh /home/jmartinez/mine.sh\n    next: 2026-12-24 13:00 UTC; last: 2026-12-24 12:00 UTC, "
            "refused after 0 s\n    refused: not enough memory\n")
    code, r, b, _, _ = run("cron-note", args=["--level", "2", "--only", "cron"], during=theirs(note))
    check(code == 0 and not b.cron, f"the note on somebody's own entry: {code} {r.hard} {r.couldnt} {r.failures[:2]}")
    old = "9 every 1m limit=2 on echo line1 >> /home/jmartinez/torture/s0/line1.txt\n    next: 2026-12-24 12:01 UTC\n"
    code, r, b, _, _ = run("cron-old", args=["--level", "2", "--only", "cron"], during=theirs(old))
    check(code == 2 and "earlier run" in (r.couldnt or ""), f"an earlier run's entry: {code} {r.couldnt}")


def left_program():
    """A run frozen with a full-screen program open: it is ended before the connection is."""
    for keys, program in (("x", "edit"), ("", "more"), ("", "watch")):
        b = Board(FastClock(90))
        t = tt.Typist(Tty(b, "alice"))
        t.start(f"{program} /home/alice/f", lambda: True)
        if keys:
            t.write(keys)
        t.close()
        check(not b.left_open, f"{program} ended")
    t = tt.Typist(Tty(b, "alice"))
    t.start("more /home/alice/f", lambda: True)
    t.close(ours=False)
    check(b.left_open == ["more"], "nothing typed on a board that isn't ours any more")


def anothers_detached():
    def before(b, r):
        sh = Shell(b, "alice")
        sh.bg[1] = None
        sh.drop()
        r.a.level.append(3)                 # only level 3 looks
    code, r, b, _, _ = run("their-shell", args=["--no-reboot", "--only", "files", "--level", "2"], during=before)
    check(code == 0 and "some already" in dict(r.limits)["Detached shells"] and b.kept[0].user == "alice",
          f"another's detached shell stays: {code} {r.couldnt} {dict(r.limits)}")


def five_sessions():
    code, r, b, _, _ = run("five", {"sessions": 5, "jobs_board": 9, "jobs_shell": 4, "filters": 6}, ["--level", "2"])
    found = dict(r.limits)
    check(code == 0 and r.phases[0].workers == 4 and b.most_users == 4, f"five sessions, four workers: {code} {r.failures[:2]} {r.hard}")
    check((found["Background jobs of a shell"], found["Background jobs on the board"], found["Filters in a line"])
          == (4, 9, 6), f"raised limits: {found}")


def places_of_their_own():
    """Shells and SFTP each with places of their own (a Pico Plus 2 W's 4 and 2): both are found, and
    level 2 fills both."""
    code, r, b, _, _ = run("places", {"sessions": 6, "sftp": 2, "jobs_board": 12}, ["--level", "2"])
    found = dict(r.limits)
    check(code == 0 and r.phases[0].workers == 5 and b.most_users == 5 and b.most_sftp == 2,
          f"six places, five workers: {code} {b.most_users} {b.most_sftp} {r.failures[:2]} {r.hard} {r.couldnt}")
    check((found["SSH sessions"], found["SSH sessions users may hold"], found["... of them shells"],
           found["... of them SFTP"]) == (6, 5, 3, 2), f"limits: {found}")
    check(b.fail_most <= 1, f"no refusal counted as a failed login (the look after the reboot is one): {b.fail_most}")
    casts = [r.cast(["files", "sftp", "typing", "core1", "cron"], 5, i) for i in range(4)]
    check(all(c.count("sftp") == 2 and len(set(c)) == 4 for c in casts), f"casts: {casts}")


def corrupt():
    def later(b, r):
        when_paused(r, lambda: setattr(b, "corrupt_after", 1), lambda: False)
    code, r, b, text, out = run("corrupt", args=["--only", "sftp"], during=later)
    check(code == 1 and r.hard and r.hard.check == "contents", f"a wrong file: {code} {r.hard} {r.couldnt}")
    check(os.path.exists(os.path.join(out, "failure", "mem.txt")), "the board's state saved")
    check(any(tt.TOP in p for p in b.files), "the board left as it is after a hard failure")
    check("hard failure, contents" in text, "the report names it")


def memory(psram, half, want):
    def later(b, r):
        b.half = half
        when_paused(r, lambda: setattr(b, "nomem", 1), lambda: r.phase.refusals)
    name = f"nomem-{psram}-{half}"
    code, r, b, text, _ = run(name, {"psram": psram}, ["--only", "files", "--level", "2"], later)
    kinds = {k for k, _, _ in r.failures}
    check(code == (1 if want else 0) and not r.hard and not r.couldnt and kinds == want,
          f"{name}: {code} {kinds} {r.hard} {r.couldnt}")
    counted = {k: n for k, n in r.phases[-1].refusals.items() if k[1] != "busy"}    # the tries on purpose
    check(not any(k[1] == "busy" for k in r.phases[-1].refusals), "no tries past a limit at level 2")
    check(counted == {("files", "memory", not psram): 1}, f"{name}: the refusal counted: {counted}")
    check(r.phases[-1].seconds > 45, f"{name}: the run went on: {r.phases[-1].seconds}")


def reset():
    def later(b, r):
        when_paused(r, lambda: setattr(b, "boot", b.clock.now()), lambda: False)
    code, r, _, _, _ = run("reset", args=["--only", "files", "--level", "2"], during=later)
    check(code == 1 and r.hard and r.hard.check == "reset", f"a restart: {code} {r.hard} {r.couldnt}")


def locked_out():
    def later(b, r):
        def go():
            b.log.append("2026-12-24T12:05:00.000Z notice ssh: SSH: too many connections from 10.0.0.2 "
                         "without a login; refusing it until it has been quiet for 60 s")
        when_paused(r, go, lambda: False)
    code, r, _, text, _ = run("locked", args=["--only", "files", "--level", "2"], during=later)
    check(code == 2 and "refuses an address" in (r.couldnt or ""), f"refused by the rule: {code} {r.hard} {r.couldnt}")
    check("couldn't run" in text.splitlines()[0], "no verdict on the board")


def leak():
    def later(b, r):
        when_paused(r, lambda: setattr(b, "leak", 5000))
    _, r, _, text, _ = run("leak", args=["--only", "files", "--level", "2"], during=later)
    p = r.phases[0].pauses
    check(p[0]["held_more"] == 0 and p[-1]["held_more"] == 5000 and p[-1]["block_less"] == 5000,
          f"held at the pauses: {[x['held_more'] for x in p]}")
    check("| 5000 | 5000 |" in text, "the report has the pause's figures")


def interrupted():
    def later(b, r):
        when_paused(r, lambda: setattr(r, "interrupted", True))
    code, r, b, _, _ = run("ctrlc", {"sessions": 6}, ["--level", "2"], later)
    check(code == 2 and r.interrupted and not b.cron and not any(tt.TOP in p for p in b.files),
          f"Ctrl-C cleans up: {code} {b.cron}")


def trees(b):
    return {p for p in b.files if re.search(r"/torture/w\d+$", p)}


def interrupted_then_corrupt():
    def later(b, r):
        def go():
            b.corrupt_after = 1
            end = time.monotonic() + 90
            while b.corrupt_after > 0 and time.monotonic() < end:
                time.sleep(0.001)
            r.interrupted = True
        when_paused(r, go)
    code, r, b, _, _ = run("ctrlc-bad", args=["--level", "2", "--minutes", "5"], during=later)
    check(code == 1 and r.hard and r.hard.check == "contents" and trees(b),
          f"a wrong file found after Ctrl-C is a failure, and stays: {code} {r.hard} {r.couldnt}")


def hard_leaves_all():
    """After a reset, no worker checks, cleans or sends anything more."""
    def later(b, r):
        when_paused(r, lambda: setattr(b, "boot", b.clock.now()), lambda: False)
    code, r, b, _, out = run("hard", {"sessions": 5}, ["--level", "2", "--minutes", "5"], later)
    check(code == 1 and len(trees(b)) == 4, f"every worker's tree left: {code} {sorted(trees(b))}")
    check(os.path.exists(os.path.join(out, "failure", "tail-400-auth.log.txt")), "the log files saved")


def quiet_after_failure():
    """A failure with a script on core 1, a shell detached and a program open: all of it ended."""
    def later(b, r):
        r.a.level, r.plan = [3], lambda: [(3, "x", ["typing", "core1", "cron", "files"], 4, 300)]

        def fault():
            b.core1 = ["alice", "/home/jmartinez/torture/seed/spin.lua", [], b.clock.now() + 1e6, True]
            sh = Shell(b, "claude")
            sh.line("tail -f /home/claude/torture/made-by-torture &")
            sh.drop()
            b.boot = b.clock.now()
        when_paused(r, fault, lambda: False)
    code, r, b, text, _ = run("quiet", {"sessions": 7}, during=later)
    check(code == 1 and r.hard and b.core1 is None and b.kept == [None, None] and not b.cron and not b.left_open,
          f"nothing runs on after a failure: {code} {r.hard} {b.core1} {b.kept} {b.cron} {b.left_open} {r.notes}")
    check(any(tt.TOP in p for p in b.files), "the files stay")
    check("nothing of it runs there" in text, "the report says so")

    def theirs(b, r):
        def fault():
            b.core1 = ["bob", "/home/bob/sims/torture/run.lua", [], b.clock.now() + 1e6, True]
            b.boot = b.clock.now()
        when_paused(r, fault, lambda: False)
    code, r, b, _, _ = run("quiet-theirs", args=["--level", "2", "--only", "files"], during=theirs)
    check(code == 1 and r.hard and b.core1, f"somebody else's script goes on: {code} {r.hard} {b.core1}")


def slot_lost():
    lost = []

    def later(b, r):
        when_paused(r, lambda: lost.append(1))
    code, r, b, _, _ = run("slot", {"sessions": 5}, ["--level", "2", "--minutes", "5"], later,
                           slot=lambda: ("held by 'Bob'", True) if lost else (None, True))
    check(code == 2 and r.slot_lost and len(trees(b)) == 4, f"slot lost, nothing deleted: {code} {r.couldnt} {trees(b)}")


def no_such_user():
    code, r, b, text, _ = run("nouser", during=lambda b, r: setattr(b, "unknown", ("claude",)))
    check(code == 2 and "no such user" in (r.couldnt or "") and "couldn't run" in text.splitlines()[0],
          f"a user the board doesn't have: {code} {r.hard} {r.couldnt}")
    check(r.fails.failed <= 10, f"{r.fails.failed} failed logins")


def most_failed():
    code, r, b, _, _ = run("most", args=["--max-failed", "3"], during=lambda b, r: setattr(b, "unknown", ("claude",)))
    check(code == 2 and r.fails.failed == 3 and "--max-failed" in r.couldnt, f"stops itself: {r.fails.failed} {r.couldnt}")


def anothers_login():
    """Another session of this workstation takes the place a worker needs: no fault of the board's."""
    def later(b, r):
        def go():
            end = time.monotonic() + 90
            for u in ("x", "y"):
                while u not in b.sessions and not r.stop.is_set() and time.monotonic() < end:
                    with contextlib.suppress(tt.LoginRefused), b.lock:
                        if sum(v != "root" for v in b.sessions) < b.places - 1:
                            b.admit(u)
                    time.sleep(0.0005)
        when_paused(r, go, lambda: False)
    code, r, _, _, _ = run("theirs-too", args=["--only", "sftp", "--level", "2", "--minutes", "5"], during=later)
    check(code == 2 and not r.hard and "logged in: " in (r.couldnt or ""), f"the place taken: {code} {r.hard} {r.couldnt}")


def login_during_the_search():
    code, r, _, _, _ = run("early", {"sessions": 5}, during=lambda b, r: b.sessions.append("alice"))
    check(code == 2 and "another login" in (r.couldnt or "") and not r.failures, f"another's login: {code} {r.couldnt} {r.failures}")


def hung_login():
    """An sftp whose ssh hangs before the login: given up with everything it started."""
    d = os.path.join(TMP, "hang")
    os.makedirs(d)
    with open(os.path.join(d, "sftp"), "w") as f:
        f.write("#!/bin/sh\nsleep 60 &\nwait\n")
    os.chmod(os.path.join(d, "sftp"), 0o755)
    real, popen = tt.SftpSession._mark, tt.subprocess.Popen
    tt.SftpSession._mark = lambda s, t: real(s, 0.5)
    tt.subprocess.Popen = lambda a, **k: popen([os.path.join(d, "sftp")], **k)
    t0 = time.monotonic()
    try:
        tt.SftpSession("h", "claude", [])
        check(False, "a hung login went through")
    except tt.LoginRefused:
        check(time.monotonic() - t0 < 20, f"a hung login took {time.monotonic() - t0:.0f} s to give up")
    finally:
        tt.SftpSession._mark, tt.subprocess.Popen = real, popen


def ctrl_c_twice():
    r = tt.Run(tt.parse_args(["run", "--who", "T"]), "fake", Target(Board(FastClock(90))), TMP, clock=FastClock(90))

    class Stuck:
        over = threading.Event()

        def is_alive(self):
            check(False, "the second Ctrl-C waits for a worker")
            return False
    r.minute = lambda: (_ for _ in ()).throw(KeyboardInterrupt)
    keep, tt.LANES["stuck"] = dict(tt.LANES), lambda *a: Stuck()
    Stuck.start = lambda self: None
    r.sample = lambda p: None
    try:
        r.run_phase(2, "x", ["stuck"], 1, 60)
        check(False, "the second Ctrl-C ends the phase")
    except KeyboardInterrupt:
        check(r.abandoned and r.frozen.is_set(), "abandoned")
    finally:
        del tt.LANES["stuck"]
        check(keep == tt.LANES, "lanes")
        r.close()


def real_words():
    """Target's own clients, played by scripts that say what OpenSSH's say."""
    bin_ = os.path.join(TMP, "bin")
    os.makedirs(bin_)
    said = {"denied": "claude@h: Permission denied (publickey).",
            "all": "Received disconnect from 10.0.0.9 port 22:2: Too many connections: all 3 SSH sessions "
                   "are in use, try again later\nDisconnected from 10.0.0.9 port 22",
            "gone": "Connection closed by 10.0.0.9 port 22"}
    for c in ("ssh", "sftp", "scp"):
        with open(os.path.join(bin_, c), "w") as f:
            f.write("#!/bin/sh\nfor a; do case $a in -q) echo 'Connection closed' >&2; exit 255;; esac; done\n"
                    f"printf '%s\\n' \"$SAY\" >&2\n[ {c} = ssh ] || echo '{'scp: ' if c == 'scp' else ''}Connection closed' >&2\n"
                    "exit 255\n")
        os.chmod(os.path.join(bin_, c), 0o755)
    old = os.environ["PATH"]
    t = tt.Target("h")
    try:
        os.environ["PATH"] = bin_ + ":" + old
        for kind, text in said.items():
            os.environ["SAY"] = text
            for what, call in (("ssh", lambda: t.shell("claude")), ("sftp", lambda: t.sftp("claude")),
                               ("scp", lambda: t.scp("claude", "/dev/null", "/x", True))):
                try:
                    call()
                    check(False, f"{what}, {kind}: went through")
                except tt.LoginRefused as e:
                    check(e.kind == kind, f"{what}, {kind}: read as {e.kind}: {e}")
        os.environ["SAY"] = "scp: /home/claude/x: Permission denied"
        with open(os.path.join(bin_, "scp"), "w") as f:
            f.write("#!/bin/sh\necho \"$SAY\" >&2; exit 1\n")
        for text, want in (("Authenticated to h using x.\nscp: Connection closed", boardio.Error),
                           ("scp: Connection closed", tt.LoginRefused)):
            os.environ["SAY"] = text
            try:
                t.scp("claude", "/dev/null", "/x", True)
                check(False, "scp's lost connection went through")
            except (boardio.Error, tt.LoginRefused) as e:
                check(isinstance(e, want), f"{text!r}: {type(e).__name__}")
        os.environ["SAY"] = "scp: /home/claude/x: Permission denied"
        check("Permission denied" in t.scp("claude", "/dev/null", "/x", True)[1], "a file's refusal is no login's")
    finally:
        os.environ["PATH"] = old
        os.environ.pop("SAY", None)


def not_ours():
    def before(b, r):
        b.files["/home/claude/torture"] = None
        b.files["/home/claude/torture/thesis.txt"] = b"years of work"
    code, r, b, _, _ = run("theirs", during=before)
    check(code == 2 and b.files.get("/home/claude/torture/thesis.txt") == b"years of work",
          f"a directory of that name that isn't this tool's stays: {code} {r.couldnt}")


# --- the count of failed connections: the first thing that must hold (§4.2) ---------------------------

def never_locks_out():
    """Eight threads whose logins all fail, until there were 24: the board's own count stays far
    under 30, so nobody else at this address is refused."""
    clock = FastClock(150)
    board, count = Board(clock, sessions=1), tl.FailCount(clock)    # a user is always refused
    tried = [0]

    def storm():
        while tried[0] < 24 and count.begin(lambda: tried[0] >= 24):
            try:
                board.admit("claude")
            except tt.LoginRefused:
                tried[0] += 1
            finally:
                count.end(True)
    crew = [threading.Thread(target=storm) for _ in range(8)]
    for t in crew:
        t.start()
    for t in crew:
        t.join()
    check(tried[0] >= 24, f"the storm did try: {tried[0]}")
    check(board.fail_most < 10 and count.most < 10 and board.turned_away == 0,
          f"failed connections in 60 s: the board counted {board.fail_most}, the harness {count.most}")


# --- a shell's lines, with the bytes the board sends -----------------------------------------------------

class Wire(tt.Lines):
    """A shell whose board sends these pieces: one for each read, the first ones before the line."""

    def __init__(self, early, late):
        self.buf, self.last_prompt = "", None
        self.early, self.late, self.sent = list(early), list(late), ""

    def write(self, text):
        self.sent += text

    def _read(self, timeout):
        todo = self.late if self.sent else self.early
        if not todo:
            return False
        self.buf += todo.pop(0)
        return True


def lines():
    p, wall = "alice@sos> ", "[wall 12:00 UTC bob/2] torture-wall-7\r\n"
    gone = "\r\x1b[K"
    for what, early, late, out, heard in (
            ("a plain line", [], ["mem\r\nheap: 1\r\n", p], "heap: 1", 0),
            ("a message before it", [gone + wall + p], ["mem\r\nheap: 1\r\n" + p], "heap: 1", 1),
            ("a message as it is typed", [], ["me", gone + wall + p + "me", "m\r\n", "heap: 1\r\n" + p], "heap: 1", 1),
            ("a prompt drawn before the line's echo", [], [gone + wall + p, "mem\r\nheap: 1\r\n" + p], "heap: 1", 1),
            ("a message between two lines of output", [], ["mem\r\nheap: 1\r\n", wall, "psram: 2\r\n" + p], "heap: 1\npsram: 2", 1),
            ("a message after the prompt", [], ["mem\r\nheap: 1\r\n" + p, gone + wall + p], "heap: 1", 1),
            ("a line that prints nothing", [], ["mem\r\n" + p], "", 0)):
        w = Wire(early, late)
        r = tt.Run(tt.parse_args(["run", "--who", "T"]), "fake", None, tempfile.mkdtemp(dir=TMP), clock=FastClock(90))
        r.listen("x")
        got = r.hear("x", w, w.run("mem", 5), 0)
        seen = r.ears["x"].seen
        check(got == out and w.last_prompt == p, f"{what}: {got!r}")
        check(("torture-wall-7" in seen) == bool(heard), f"{what}: heard {seen}")
        r.close()
    long = "[wall 12:00 UTC bob/2] " + "x" * 56 + "\n  " + "y" * 77 + "\n  zz\n"
    check(tl.take_walls("a\n" + long + "  b 1\n") == ("a\n  b 1\n", ["x" * 56 + "y" * 77 + "zz"]), "a message of three rows")
    check(tl.take_walls("[wall 12:00 UTC bob/2] hi\n  b 1\n") == ("  b 1\n", ["hi"]), "a short one before an indented line")
    w = Wire([], [p, "attach d1\r\n", p, gone + "attached to d1 (detached 0m ago)\r\n", gone + p, gone + "[1] running: x\r\n" + p])
    check(tt.Shell.attach(w, "d1").splitlines() == ["attached to d1 (detached 0m ago)", "[1] running: x"], "attach")
    w = Wire([], ["attach d1\r\nattach: it has gone in the meantime\r\n" + p])
    check(tt.Shell.attach(w, "d1").startswith("attach: it has gone"), "attach, too late")
    w = Wire([], ["mem\r\nheap"])
    try:
        w.run("mem", 0.05)
        check(False, "no prompt")
    except boardio.Error as e:
        check("no prompt" in str(e), str(e))


def dead_keys():
    """A key whose echo never comes is a session lost."""
    t = tt.Typist(Tty(Board(FastClock(90)), "claude"))
    t.LIMIT = 0.2
    check(t.start("edit /home/claude/x", lambda: t.screen.shows("line 1/1 col 1 ")) is None, "edit starts")
    t.key("a", lambda: t.screen.text() == "a", "a")
    t.tty.key = lambda k: None
    try:
        t.key("b", lambda: t.screen.text() == "ab", "the key 'b'")
        check(False, "a dead key went through")
    except boardio.Error as e:
        check("the key 'b'" in str(e), str(e))


# --- the parts ------------------------------------------------------------------------------------------

def parts():
    clock = FastClock(1000)
    m = tl.parse_mem("heap:  88208 in use, 120000 top, 380000 total\n       largest free block 250000 (260000 above the top)\n"
                     "psram: 4096 in use, 8388608 total, largest request it surely meets 4194304; 2 bulk requests went to SRAM\n"
                     "              sram    psram\n  ssh/tls    1234        0, 5678 peak\n  lua           0     2048, 4096 peak\n"
                     "  other      9999\nlwip:  100 in use, 200 peak, 300 total (x)\nstack: 4376 peak of 16384 bytes\n")
    check(m["heap_free"] == 291792 and m["psram_fallbacks"] == 2 and m["features"]["lua"] == (0, 2048, 4096)
          and m["features"]["ssh/tls"] == (1234, 0, 5678) and m["stack_peak"] == 4376 and m["lwip_peak"] == 200, f"mem: {m}")
    m = tl.parse_mem("heap:  1 in use, 2 top, 3 total\n       largest free block 1 (1 above the top)\n  lua            7, 9 peak\n")
    check("psram_used" not in m and m["features"] == {"lua": (7, 0, 9)}, f"mem without PSRAM: {m}")
    check(tl.parse_mem("mem: unknown command") is None, "no mem")
    check(tl.refusal("tar: busy: gzip is running in another shell") == "busy" and
          tl.refusal("busy: tar is running in job 2") == "busy" and
          tl.refusal("tar: not enough memory: needs 9 KB") == "memory" and
          tl.refusal("cp: the card is full") == "full" and tl.refusal("copied 5 bytes") is None, "refusals")
    check(tl.JOBS_RE.search("sha256sum: too many background jobs (6 on the board)").group(2) == "6", "jobs refusal")
    p = tl.Phase(2, "x", 2)
    for free, block, shell, sftp in ((129, 34, "fits;", "several pieces"), (300, 200, "fits;", "in all) fits."),
                                     (60, 20, "several pieces", "doesn't fit")):
        p.samples = [{"heap_free": free * 1024, "heap_largest": block * 1024}]
        a, b = tl.room_words(p).split("With those two, ")[1].split("; ")
        check(shell in a + ";" and sftp in b, f"room at {free} KB, block {block}: {a}; {b}")
    # a figure from too few isn't compared, and the harness's own log lines are set apart
    one, two = tl.Phase(1, "a", 1), tl.Phase(2, "b", 2)
    for ph, ops, arch in ((one, 20, 3), (two, 40, 19)):
        ph.seconds = 60.0
        ph.count("files", ops=ops, archives=arch, step_s=60.0)
    facts = dict.fromkeys(("board", "verdict", "reason", "image", "kind", "seed", "mode", "began", "load",
                           "fail_total", "max_failed", "fail_most", "full"), "x")
    facts.update(users=["a"], minutes=2, limits=[], failures=[], phases=[one, two], log_missed=0, notes=[], warnings=[
        "auth.log: err sshd: SSH connection from 10.0.0.1:1 rejected: all 3 sessions in use", "kern.log: err sd: bad"])
    text = tl.report(facts)
    check("| 200 % |" in text and "too few (3 and 19)" in text and "1 new warnings or errors, and 1 of the kind" in text, text)
    check(tl.refusal("lua: a script is already running (one at a time; see 'ps')") == "core1" and
          tl.refusal("lua: not enough free memory to start a script (mem shows it)") == "memory" and
          tl.refusal("a script is running, started by alice, for 3 s") is None, "core 1's refusals")
    check(tl.OWN_DOING_RE.search("daemon.log: warning cron: entry 3 of alice 'lua /home/alice/torture/s0/lua3.lua' "
                                 "refused: a script is already running (one at a time; see 'ps')") and
          not tl.OWN_DOING_RE.search("cron: entry 3 of alice 'lua /home/alice/my.lua' refused: a script is already running"),
          "whose refused script")
    s = tl.Screen()
    for piece in (b"\x1b[?1049h\x1b[?7l\x1b[999;999H\x1b[6", b"n\x1b[?25l\x1b[1;1H\x1b[Khello\x1b[2;1H\x1b[K\x1b[7m st\x1b", b"[m\x1b[1;3H"):
        s.feed(piece)
    check((s.asked, s.alt, s.text(), s.text(2), s.row, s.col) == (1, True, "hello", " st", 1, 3), f"the screen: {vars(s)}")
    s.feed(b"\x1b[1;1H\x1b[Kab\x1b[?1049l")
    check(not s.alt and tl.parse_polls("load: no such word") is None, "the screen given back")
    r = tl.LogReader()
    check(r.new("a", "1\n2\n3", first=True) == [] and r.new("a", "2\n3\n4") == ["4"] and r.new("a", "2\n3\n4") == [], "log lines")
    check(r.new("a", "8\n9") == ["8", "9"] and r.missed == 1, "log lines that went by")
    p = tl.Pool(3)
    check((p.take(2), p.take(5), p.take(2), p.take(2, least=1), p.used) == (2, 1, 0, 1, 4), "the pool")
    k = tt.LoginRefused.read
    check([k(t).kind for t in ("all 3 SSH sessions are in use", "Permission denied (publickey)", "reset")]
          == ["all", "denied", "gone"], "kinds of refusal")
    ls = tt.SftpLane.LS_RE.match("-rw-r--r--    1 1000     1000       307200 Dec 24 12:00 /home/c/torture/w0/b1.bin")
    check(ls and ls.group(2) == "307200" and ls.group(3).endswith("b1.bin"), "sftp's ls -ln")
    # the large-job slot, tried without its token: refused as busy, or a limit that didn't hold
    for board_says, want in (("tar", 0), (None, 1)):
        b = Board(clock)
        b.files.update({"/home/a/torture/seed": None, "/home/a/torture/seed/data.bin": b"x"})
        out = os.path.join(TMP, f"token-{want}")
        os.makedirs(out)
        r = tt.Run(tt.parse_args(["run", "--who", "T", "--users", "a"]), "fake", Target(b), out, clock=clock)
        r.phase = tl.Phase(2, "x", 1)
        w = tt.FileLane(r, r.phase, 0, "a", 0)
        w.session = Shell(b, "a")
        b.big = board_says
        r.big.take()
        r.big.sent()
        clock.sleep(3)
        w.without_token()
        check(len(r.failures) == want and sum(r.phase.refusals.values()) == 1 - want, f"without the token: {r.failures}")
        r.close()


with tempfile.TemporaryDirectory() as TMP, contextlib.redirect_stdout(io.StringIO()) as said:
    tests = [all_lanes, lanes_alone, cron_writes_wrong, edit_wrong, level_three, anothers_detached, detached_search, cron_cases, left_program, lines, dead_keys,
             lambda: one_limit("mute", "cron", lambda b: setattr(b, "mute", True), {"a wall message wasn't shown"}),
             lambda: one_limit("lua-refused", "cron", lambda b: setattr(b, "lua_why", "not allowed"), {"a cron entry's run refused"}),
             lambda: one_limit("short", "core1", lambda b: setattr(b, "lua_kb", 64), {"refused: memory"}),
             lambda: one_limit("unstopped", "core1", lambda b: setattr(b, "nostop", True),
                               {"`kill` didn't end a script in 30 s"}),
             interrupted_then_corrupt, hard_leaves_all, quiet_after_failure, slot_lost, no_such_user, most_failed,
             anothers_login, login_during_the_search, normal, five_sessions, places_of_their_own, corrupt, reset, locked_out, leak, interrupted, not_ours, never_locks_out, parts,
             lambda: memory(True, False, {"refused: memory"}),
             lambda: memory(True, True, {"refused: memory", "a refusal left something half done"}),
             lambda: memory(False, False, set())]

    def guarded(t):
        t0 = time.monotonic()
        try:
            t()
            if "SOS_TEST_TIMES" in os.environ:
                print(f"{getattr(t, '__name__', t)}: {time.monotonic() - t0:.1f} s", file=sys.stderr)
        except Exception as e:
            import traceback
            check(False, f"{getattr(t, '__name__', t)}: {type(e).__name__}: {e}\n{traceback.format_exc()}")
    for t in (real_words, hung_login, ctrl_c_twice):    # they change what the others share
        guarded(t)
    crew = [threading.Thread(target=guarded, args=(t,)) for t in tests]
    for t in crew:
        t.start()
    for t in crew:
        t.join()
lines = said.getvalue().splitlines()
print("\n".join(x for i, x in enumerate(lines) if not re.match(r"\s*\d+ min |limits found", x)))
sys.exit(min(failed, 100))
