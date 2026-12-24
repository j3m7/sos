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

    def __init__(self, clock, sessions=3, psram=True, jobs_board=6, jobs_shell=3, filters=4):
        self.clock, self.places, self.psram = clock, sessions, psram
        self.jobs_board, self.jobs_shell, self.filters = jobs_board, jobs_shell, filters
        self.lock = threading.RLock()
        self.files = {}                     # path -> bytes, or None for a directory
        self.sessions = []                  # the users logged in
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

    # sessions, and the rule about failed connections (server.c)
    def failure(self, all_used):
        now = self.clock.now()
        if self.fail_times and now - self.fail_times[0] > 60:
            self.fail_times = []
        self.fail_times += [now] * (2 if all_used else 1)
        self.fail_most = max(self.fail_most, len(self.fail_times))

    def admit(self, user):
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
            self.sessions.append(user)
            self.most_users = max(self.most_users, sum(u != "root" for u in self.sessions))

    def drop(self, user):
        with self.lock:
            if user in self.sessions:
                self.sessions.remove(user)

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


class Shell:
    def __init__(self, board, user):
        self.b, self.user = board, user
        board.admit(user)
        self.last_prompt = f"{user}@fake{'#' if user == 'root' else '>'} "
        self.bg, self.open = {}, True
        with board.lock:
            board.shells.append(self)

    def close(self):
        if self.open:
            self.open = False
            with self.b.lock:
                self.b.shells.remove(self)
            self.b.drop(self.user)

    def run(self, line, timeout=30.0):
        if not self.open or self.b.refuse_all:
            raise boardio.Error("connection closed")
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
            self.bg[n] = None if line.startswith("tail -f") else self.b.clock.now() + 0.5
        if not line.startswith("tail -f"):
            self.line(line)
        return f"[{n}] {line}"

    def line(self, line):
        b, target, more = self.b, None, False
        for mark in (" >> ", " > "):
            if mark in line:
                line, target = line.split(mark)
                more = mark == " >> "
                break
        stages = line.split(" | ")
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
            data, said = self.command(stages[0].split())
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
                return (" ".join(args).strip('"') + "\n").encode(), ""
            if c == "mkdir":
                f[args[0]] = None
            elif c == "rm":
                if args[-1] not in f:
                    return b"", f"rm: {args[-1]}: no such file or directory"
                b.remove(args[-1])
            elif c == "cat":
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
            elif c == "kill":
                self.bg.pop(int(args[0][1:]), None)
            elif c == "tail":
                name = os.path.basename(args[-1])
                return ("\n".join(b.log[-40:]) if name == "auth.log" else f"tail: {name}: no such file").encode(), ""
            else:
                return getattr(self, "do_" + c.replace("-", "_"), self.unknown)(args), ""
        return b"", ""

    def unknown(self, args):
        return b"unknown command"

    def do_chmod(self, args):
        return b""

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
        return b"core 0:   20 %\npass:    0.4 ms avg, 31 ms max, 100000 passes (last minute); now 0.4 ms avg, 9 ms max"

    def do_health(self, args):
        return b"resets   PASS  fine\nheap     PASS  ok\ncard     PASS  ok"

    def do_sd(self, args):
        return b"card:   SDHC\nerrors: since init 0 failed, 0 retried, 0 timeouts; since boot 0 failed, 0 retried, 0 timeouts"

    def do_wifi(self, args):
        return (b"pools:  packets 1/32 in use (most 9, 0 failures); segments most 8/64 (0 failures); connections "
                b"most 5/12 (0 failures); heap most 9000/30000 (0 failures)")

    def do_who(self, args):
        return "\n".join(self.b.sessions).encode()

    def do_dmesg(self, args):
        return "\n".join(self.b.log[-25:]).encode()

    def do_version(self, args):
        return b"SOS v9.9.9 (0123456789ab)\nfeatures: files"

    def do_reboot(self, args):
        self.b.boot = self.b.clock.now()
        for s in list(self.b.shells):
            s.close()
        raise boardio.Error("connection closed")


class Sftp:
    def __init__(self, board, user):
        self.b, self.user, self.open, self.half = board, user, True, None
        board.admit(user)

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
            with open(self.half[1], "rb") as fh:
                self.b.put(self.half[2], fh.read()[:3000])
        self.close()

    def close(self):
        if self.open:
            self.open = False
            self.b.drop(self.user)


class Target:
    def __init__(self, board):
        self.b = board

    def shell(self, user):
        return Shell(self.b, user)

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
    """what() right after the run's first pause, or each phase's (each), then nothing goes on in the
    run's own thread until until() is true or the run stops. The run leaves the time of a pause out
    of its phase, so what a check needs has happened however slowly this machine runs the threads."""
    real, seen = r.pause, set()

    def pause(phase, mix):
        real(phase, mix)
        key = phase.name if each else ""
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
    code, r, b, text, out = run("normal", during=busy)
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


def five_sessions():
    code, r, b, _, _ = run("five", {"sessions": 5, "jobs_board": 9, "jobs_shell": 4, "filters": 6}, ["--level", "2"])
    found = dict(r.limits)
    check(code == 0 and r.phases[0].workers == 4 and b.most_users == 4, f"five sessions, four workers: {code} {r.failures[:2]} {r.hard}")
    check((found["Background jobs of a shell"], found["Background jobs on the board"], found["Filters in a line"])
          == (4, 9, 6), f"raised limits: {found}")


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
    code, r, b, _, _ = run("ctrlc", args=["--level", "2"], during=later)
    check(code == 2 and r.interrupted and not any(tt.TOP in p for p in b.files), f"Ctrl-C cleans up: {code}")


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
    tests = [interrupted_then_corrupt, hard_leaves_all, slot_lost, no_such_user, most_failed,
             anothers_login, login_during_the_search, normal, five_sessions, corrupt, reset, locked_out, leak, interrupted, not_ours, never_locks_out, parts,
             lambda: memory(True, False, {"refused: memory"}),
             lambda: memory(True, True, {"refused: memory", "a refusal left something half done"}),
             lambda: memory(False, False, set())]

    def guarded(t):
        try:
            t()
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
