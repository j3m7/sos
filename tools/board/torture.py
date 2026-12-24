#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# A load test of a board: several features busy at once, at the limits the board has, with a
# report on how it held up (docs/design/torture-test.md). Built so far, step 1 of its §14: the
# frame, lane 1 (files over a user's shell), lane 2 (SFTP and scp), lane 10 (the monitor, on
# root's session), and levels 1 (each lane alone) and 2 (a worker in every session users may
# have).
#
#   tools/board/torture.py run --who NAME --board dev-3 --quick     # about 20 minutes
#   tools/board/torture.py run --who NAME --board dev-3             # levels 1 and 2, 1 h 40 min
#   tools/board/torture.py run --who NAME --board dev-3 --only sftp
#
# It holds no figure of the board's limits: it finds them at the start, by trying until it is
# refused (§4.2). Its own failed logins stay far under the number at which the board refuses this
# workstation's address (torturelib.FailCount), since every other session connects from it too.
#
# Needs the board's slot (lock.sh take --who NAME ...), root and the --users on the board, each
# with a key here. It reboots the board first (--no-reboot: not), writes only below
# /home/<user>/torture, and removes that at the end. After a hard failure the board is left as it
# is. Ctrl-C ends the run after each worker's step and cleans up; a second one ends it at once.
#
# Leaves a directory under ~/sos-soak/: report.md, timeline.log, samples.csv, pauses.csv,
# console.log (board on USB), and failure/ after a hard failure. Standard library only.
# Exit status: 0 PASS, 1 FAIL, 2 couldn't run (no verdict on the board).

import argparse
import hashlib
import io
import os
import random
import re
import select
import shutil
import signal
import subprocess
import sys
import tempfile
import termios
import threading
import time
import zipfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import boardio  # noqa: E402
from soaklib import (  # noqa: E402
    CsvLog, KEYS, Model, SoakFailure, Stopped, check_listing, classify_shell, home_path, parse_health,
    parse_sd_errors, parse_uptime, plan_one, random_text, sd_grew, sftp_line, shell_line)
from torturelib import (  # noqa: E402
    ALL_IN_USE_RE, Clock, CouldntRun, FILTERS_RE, FailCount, JOBS_RE, KEPT_FOR_ROOT, LOG_PROBLEM_RE,
    LogReader, PENALTY_RE, Phase, Pool, STACK_LIMIT, Timeline, Token, parse_mem, parse_pass,
    parse_pools, pause_row, refusal, report)

TOP = "torture"                         # the run's directory in each user's home
MARK = "made-by-torture"                # the file that says so
LOGS = ("syslog", "kern.log", "auth.log", "daemon.log", "user.log")
MOST_SESSIONS = 24                      # where looking for the session limit gives up
SAMPLE_COLUMNS = ["utc", "level", "phase", "uptime_s", "heap_used", "heap_top", "heap_free", "heap_largest",
                  "psram_used", "psram_free", "psram_largest", "psram_fallbacks", "stack_peak",
                  "pass_ms", "lwip_used", "lwip_peak", "sd_failed", "sd_retried", "sd_timeouts"]
PAUSE_COLUMNS = ["utc", "level", "phase", "label", "mix", "heap_used", "heap_top", "heap_free",
                 "heap_largest", "psram_used", "psram_largest", "held_more", "block_less"]


class Hard(SoakFailure):
    """A hard failure (§9.1): every lane stops, and the board is left as it is."""


class LoginRefused(Exception):
    """A connection that ended before its login. kind: 'denied' (the login was refused), 'all'
    (every session in use: refused before any login, which the board doesn't count) or 'gone'."""

    def __init__(self, kind, text):
        super().__init__(text)
        self.kind = kind

    @classmethod
    def read(cls, text):
        if ALL_IN_USE_RE.search(text):
            return cls("all", ALL_IN_USE_RE.search(text).group(0))
        denied = "Permission denied" in text or "refused for the name" in text      # boardio.Ssh's words
        return cls("denied" if denied else "gone", text.strip()[-300:])


class Refused(Exception):
    """A line the board turned away in words torturelib.refusal() knows."""

    def __init__(self, why, line, out):
        super().__init__(f"{line!r}: {out.strip()[:300]!r}")
        self.why = why


class Unexpected(Exception):
    """An answer the lane didn't expect of the line it sent."""

    def __init__(self, line, out):
        super().__init__(f"{line!r} answered {out.strip()[:300]!r}")


# --- the board ----------------------------------------------------------------------------------

# In place of -q, which hides why a connection was refused.
SAYS_WHY = ["-o", "LogLevel=ERROR"]
# What scp says when its connection failed, not a file.
SCP_NO_LOGIN_RE = re.compile(r"Permission denied \(|^(?:scp: )?(?:kex_|ssh: |lost connection|Received disconnect"
                             r"|Connection (?:closed|reset|timed out|refused))", re.M)


class SftpSession:
    """One `sftp -b -` that stays open, with markers: `!echo` runs here once the commands before it
    are done."""

    # What sftp prints of its own; any other line is an error.
    QUIET_RE = re.compile(r"^(?:sftp> .*|Uploading .*|Fetching .*|Retrieving .*|Connected to .*|)$")

    def __init__(self, host, user, extra):
        self.p = subprocess.Popen(["sftp", *SAYS_WHY, "-o", "BatchMode=yes", "-o", "ConnectTimeout=10",
                                   *extra, "-b", "-", f"{user}@{host}"], stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, stderr=subprocess.STDOUT, bufsize=0,
                                  start_new_session=True)
        self.n, self.buf = 0, b""
        try:
            self._mark(30)
        except (boardio.Error, OSError):
            self.end_all()                          # it may have ended with its reason still unread
            text = (self.buf + self.p.stdout.read()).decode("utf-8", "replace")
            self.kill()
            raise LoginRefused.read(text) from None

    def _mark(self, timeout):
        self.n += 1
        mark = f"@@torture-{self.n}@@".encode()
        self.p.stdin.write(b"!echo " + mark + b"\n")
        end = time.monotonic() + timeout
        while b"\n" + mark not in b"\n" + self.buf:     # the echoed command holds it too
            left = end - time.monotonic()
            if left <= 0:
                raise boardio.Error(f"sftp: no answer in {timeout:.0f} s: {self.buf[-200:]!r}")
            if select.select([self.p.stdout.fileno()], [], [], left)[0]:
                data = os.read(self.p.stdout.fileno(), 65536)
                if not data:
                    raise boardio.Error(f"sftp ended: {self.buf[-300:]!r}")
                self.buf += data
        text, self.buf = self.buf, b""
        return "\n".join(x for x in text.decode("utf-8", "replace").replace("\r", "\n").splitlines()
                         if not x.startswith("@@torture-") and "!echo @@" not in x)

    def run(self, commands, timeout=600.0):
        """Runs the commands, going on past one that fails; returns (seconds, its lines, those
        that sftp didn't print for a command that worked)."""
        t0 = time.monotonic()
        self.p.stdin.write("".join(f"-{c}\n" for c in commands).encode())
        lines = self._mark(timeout).splitlines()
        return (time.monotonic() - t0, lines,
                [x for x in lines if not self.QUIET_RE.match(x.strip()) and x.strip()])

    def send(self, command):
        """Sends a command without waiting for it."""
        self.p.stdin.write(f"-{command}\n".encode())

    def end_all(self):
        """Kills sftp and the ssh under it, which would go on alone, holding the output's pipe."""
        try:
            os.killpg(self.p.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass

    def kill(self):
        self.end_all()
        self.p.wait()
        self.p.stdin.close()
        self.p.stdout.close()

    def close(self):
        try:
            self.p.stdin.close()
            self.p.wait(timeout=10)
            self.p.stdout.close()
        except (OSError, subprocess.TimeoutExpired):
            self.end_all()
            self.p.wait()


class Target:
    """The board over the network. The host test has a fake with the same methods."""

    def __init__(self, host, console=None):
        self.host, self.console = host, console

    @staticmethod
    def extra(user):
        return [os.path.expanduser(x) for x in KEYS.get(user, [])]

    def shell(self, user):
        s = boardio.Ssh(self.host, user, self.extra(user), new_session=True)
        try:
            s.login()
        except (boardio.Error, OSError) as e:
            text = f"{boardio.clean(s.buf)}\n{e}"
            s.close()
            raise LoginRefused.read(text) from None
        except BaseException:
            s.close()
            raise
        return s

    def sftp(self, user):
        return SftpSession(self.host, user, self.extra(user))

    def scp(self, user, source, dest, up):
        """One scp; returns (seconds, what it said) or raises LoginRefused."""
        there = f"{user}@{self.host}:"
        args = [source, there + dest] if up else [there + source, dest]
        t0 = time.monotonic()
        try:
            p = subprocess.run(["scp", "-o", "LogLevel=VERBOSE", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10",
                                *self.extra(user), *args], capture_output=True, text=True,
                               timeout=600, start_new_session=True)
        except subprocess.TimeoutExpired:
            raise boardio.Error("scp: not done in 600 s") from None
        said = p.stderr.strip()
        # VERBOSE has ssh say when it has logged in: a connection lost after that is the session's.
        if p.returncode and "Authenticated to " in said and SCP_NO_LOGIN_RE.search(said):
            raise boardio.Error(f"scp: the connection was lost after the login: {said[-300:]!r}")
        if p.returncode and (ALL_IN_USE_RE.search(said) or SCP_NO_LOGIN_RE.search(said)):
            raise LoginRefused.read(said)
        return time.monotonic() - t0, "\n".join(
            x for x in said.splitlines() if x.startswith("scp: ")) or (said if p.returncode else "")

    def wait_up(self):
        """Waits for the board's SSH port after a reboot. True: a connection was made to see it
        (it ends without a login, which the board counts)."""
        import smoke
        where = smoke.ssh_address(self.host, "root")
        if where is None:
            time.sleep(40)
            return False
        if smoke.wait_for_sshd(*where, limit=150) is None:
            raise CouldntRun(f"sshd on {self.host} didn't come back after the reboot")
        return True


class ConsoleCapture(threading.Thread):
    """The console's output, to console.log and the timeline, for as long as the run lasts."""

    def __init__(self, port, path, log):
        super().__init__(daemon=True)
        self.port, self.path, self.log, self.over = port, path, log, threading.Event()

    def run(self):
        fd = None
        with open(self.path, "ab") as f:
            while not self.over.is_set():
                try:
                    if fd is None:                  # also after a reboot, when the port comes back
                        fd = os.open(self.port, os.O_RDONLY | os.O_NOCTTY | os.O_NONBLOCK)
                        attrs = termios.tcgetattr(fd)
                        attrs[0] = attrs[1] = attrs[3] = 0          # raw: nothing is echoed back
                        termios.tcsetattr(fd, termios.TCSANOW, attrs)
                    if not select.select([fd], [], [], 0.5)[0]:
                        continue
                    data = os.read(fd, 4096)
                    if not data:
                        raise OSError("gone")
                    f.write(data)
                    f.flush()
                    for line in boardio.clean(data.decode("utf-8", "replace")).splitlines():
                        if line.strip():
                            self.log("console", line)
                except (OSError, termios.error):
                    if fd is not None:
                        os.close(fd)
                        fd = None
                    self.over.wait(2)
        if fd is not None:
            os.close(fd)


# --- the workers ---------------------------------------------------------------------------------

class Worker(threading.Thread):
    """One running copy of a lane: a user, a session, a seed, a directory of its own and a model
    of what it holds. A step leaves the model and the board alike, or says why not."""

    lane = "?"
    VERIFY_EVERY = 15

    def __init__(self, run, phase, number, user, shift):
        super().__init__(daemon=True, name=f"{self.lane}-{number}")
        self.r, self.phase, self.user = run, phase, user
        self.rng = random.Random(f"{run.seed}:{phase.level}:{phase.name}:{shift}:{self.name}")
        self.tree = f"{TOP}/w{number}"              # the model's
        self.scratch = home_path(user, "", f"{TOP}/s{number}")    # a step's own files
        self.seeds = home_path(user, "", f"{TOP}/seed")
        self.made = set()                           # what the scratch directory should hold
        self.model = Model()
        self.over = threading.Event()               # the shift has ended
        self.session = None
        self.tmp = os.path.join(run.tmp, self.name)
        os.makedirs(self.tmp, exist_ok=True)

    def path(self, rel=""):
        return home_path(self.user, rel, self.tree)

    def log(self, text):
        self.r.log(self.name, text)

    def count(self, **what):
        """Work done while every worker was at it: a shift's last checks end one by one, and count
        neither here nor in the phase's seconds."""
        if not self.over.is_set():
            self.phase.count(self.lane, **what)

    # the frame of every lane
    def run(self):
        r = self.r
        try:
            self.open()
            self.fresh()
            n = 0
            while not self.over.is_set() and not r.stopping():
                if not r.gate.pass_through(self):
                    break
                t0 = r.clock.now()
                n += 1
                try:
                    if n % self.VERIFY_EVERY == 0:
                        self.verify()
                    else:
                        self.step()
                except Refused as e:
                    self.turned_away(e)
                except Unexpected as e:
                    r.limit("unexpected answer", self.name, str(e))
                    left = self.left_behind()
                    if left:
                        r.limit("an unexpected answer left something half done", self.name, left)
                    self.recover()
                self.count(step_s=r.clock.now() - t0, steps=1)
            self.verify()
            self.leave()
        except Stopped:
            pass
        except CouldntRun as e:
            r.end(couldnt=str(e))
        except Hard as e:
            r.end(hard=e)
        except (Refused, Unexpected) as e:
            r.end(hard=Hard("recovery", f"{self.name}: {e}"))
        except (boardio.Error, OSError, subprocess.SubprocessError) as e:
            if not r.frozen.is_set():
                r.end(hard=Hard("session", f"{self.name} ({self.user}): {type(e).__name__}: {e}"))
        except Exception as e:          # a fault of the harness says nothing about the board
            r.end(couldnt=f"{self.name}: {type(e).__name__}: {e}")
            r.trace(self.name)
        finally:
            r.gate.leave(self)
            if self.session:
                self.session.close()
                self.session = None

    def turned_away(self, e):
        """A refusal the step didn't ask for. In these levels every one is a failure to record on
        a board with PSRAM (decision 3); without PSRAM, "not enough memory" is counted (§10)."""
        self.log(f"refused ({e.why}): {e}")
        expected = e.why == "memory" and not self.r.psram
        self.phase.refused(self.lane, e.why, expected)
        if not expected:
            self.r.limit(f"refused: {e.why}", self.name, str(e))
        left = self.left_behind()
        if left:
            self.r.limit("a refusal left something half done", self.name, f"{e}: {left}")
        self.recover()

    def recover(self):
        """Everything of this worker's gone and begun again, after a step that didn't end."""
        self.made.clear()
        self.model = Model()
        self.fresh()

    def match(self, problems, what):
        if problems:
            raise Hard("contents", f"{self.name} ({self.user}), {what}: " + "; ".join(problems[:8]))


class FileLane(Worker):
    """Lane 1: files, filters, scripts, background jobs and archives, from a user's shell."""

    lane = "files"
    BIG_TOTAL, BIG_ONE = 8 << 20, 3 << 20

    def open(self):
        self.session = self.r.connect(self.user, self.r.target.shell)

    def line(self, line, ok=None, timeout=180.0):
        self.r.going()
        out = self.session.run(line, timeout=timeout)
        self.log(f"$ {line} -> {out.strip()[:160]!r}")
        why = refusal(out)
        if why:
            raise Refused(why, line, out)
        if ok is not None and not ok(out):
            raise Unexpected(line, out)
        return out

    @staticmethod
    def clean(out):
        return classify_shell(out) == "clean"

    def fresh(self):
        self.line(f"rm -r {self.path()}", timeout=600)        # not there the first time
        self.line(f"rm -r {self.scratch}", timeout=600)
        self.line(f"mkdir {self.path()}", self.clean)
        self.line(f"mkdir {self.scratch}", self.clean)

    def leave(self):
        self.line(f"rm -r {self.path()}", self.clean, 600)
        self.line(f"rm -r {self.scratch}", self.clean, 600)

    def listing(self):
        return check_listing(self.model, self.user, {
            d: self.line(f"ls -lA {self.path(d)}") for d in self.model.all_dirs()})

    def left_behind(self):
        """What a refused line changed all the same: "" when nothing."""
        problems = self.listing()
        names = set(re.findall(r"(\S+)\s*$", self.line(f"ls -lA {self.scratch}"), re.M))
        extra = sorted(names - self.made)
        return "; ".join(problems[:4] + [f"{n} left in the scratch directory" for n in extra[:4]])

    def sums(self, want, where):
        """The board's SHA-256 of files against {path: contents}: a sum that differs is a hard
        failure; one that isn't there is an unexpected answer."""
        paths = sorted(want)
        for i in range(0, len(paths), 3):
            some = paths[i:i + 3]
            line = "sha256sum " + " ".join(some)
            out = self.line(line, timeout=600)
            got = {m.group(2): m.group(1) for m in re.finditer(r"^([0-9a-f]{64})  (\S+)", out, re.M)}
            self.match([f"{p}: contents differ" for p in some if p in got and
                        got[p] != hashlib.sha256(want[p]).hexdigest()], where)
            if set(got) != set(some):
                raise Unexpected(line, out)

    def verify(self):
        self.match(self.listing(), "ls -l")
        self.sums({self.path(f): v for f, v in self.model.files.items()}, "its tree")
        self.count(verified=1)

    def step(self):
        what = self.rng.choices((self.basic, self.grow, self.filters, self.script, self.jobs,
                                 self.archive), (10, 3, 3, 1, 2, 3))[0]
        what()
        if self.made:
            self.line(f"rm -r {self.scratch}", self.clean, 600)
            self.made.clear()
            self.line(f"mkdir {self.scratch}", self.clean)

    def basic(self):
        op = plan_one(self.rng, self.model, "shell")
        self.line(shell_line(self.user, op, self.tree), self.clean, 300)
        self.model.apply(op)
        self.count(ops=1)

    def grow(self):
        """A file of up to a few MB from the seed text and one the tree has; the biggest goes when
        the tree holds enough."""
        files = self.model.files
        if sum(map(len, files.values())) > self.BIG_TOTAL:
            big = max(sorted(files), key=lambda f: len(files[f]))
            self.line(f"rm {self.path(big)}", self.clean)
            del files[big]
            self.count(ops=1)
            return
        parts = [(f"{self.seeds}/text.txt", self.r.seed_text)] * self.rng.randrange(1, 4)
        have = [f for f in sorted(files) if files[f]]
        if have:
            f = self.rng.choice(have)
            parts.append((self.path(f), files[f]))
        data = b"".join(d for _, d in parts)
        if len(data) > self.BIG_ONE:
            parts, data = parts[:1], parts[0][1]
        name = self.model.free_name(self.rng, "g", ".txt")
        self.line(f"cat {' '.join(p for p, _ in parts)} > {self.path(name)}", self.clean, 600)
        files[name] = data
        self.count(ops=1)

    def source(self, most=BIG_ONE):
        """(path, contents) of a file with something in it: the tree's, or the seed text."""
        have = [f for f in sorted(self.model.files) if 0 < len(self.model.files[f]) <= most]
        if have:
            f = self.rng.choice(have)
            return self.path(f), self.model.files[f]
        return f"{self.seeds}/text.txt", self.r.seed_text

    def filters(self):
        """A line with as many filters as the board takes, and its counts against the same done
        here."""
        path, data = self.source()
        lines, stages = data.splitlines(keepends=True), []
        for _ in range(self.r.filters - 1):
            kind = self.rng.choice(("grep", "grep -v", "head", "tail"))
            if kind.startswith("grep"):
                ch = self.rng.choice("aeiou0")
                lines = [x for x in lines if (ch.encode() in x) == (kind == "grep")]
                stages.append(f"{kind} {ch}")
            else:
                n = self.rng.randrange(5, 25)
                lines = lines[:n] if kind == "head" else lines[-n:]
                stages.append(f"{kind} {n}")
        text = b"".join(lines)
        want = (text.count(b"\n"), len(text.split()), len(text))
        line = f"cat {path} | " + " | ".join(stages + ["wc"])
        out = self.line(line, timeout=600)
        m = re.search(r"^\s*(\d+)\s+(\d+)\s+(\d+)\s*$", out, re.M)
        if not m:
            raise Unexpected(line, out)
        got = tuple(map(int, m.groups()))
        self.match([] if got == want else [f"{line!r} counted {got}, not {want}"], "filters")
        self.count(ops=1)

    def write_script(self, name, lines):
        path = f"{self.scratch}/{name}"
        for i, x in enumerate(lines):
            self.made.add(name)
            self.line(f'echo "{x}" {">>" if i else ">"} {path}', self.clean)
        self.line(f"chmod +x {path}", self.clean)
        return path

    def script(self):
        word = "".join(self.rng.choice("abcdefgh") for _ in range(8))
        inner = self.write_script("in.sh", [f"echo inner-{word}"])
        outer = self.write_script("out.sh", [f"sh {inner}", f"echo outer-{word}"])
        self.line(f"sh {outer}", lambda out: out.split() == [f"inner-{word}", f"outer-{word}"])
        self.count(ops=1)

    def jobs(self):
        """Checksums in the background, as many as the shell and the board have room for. A
        shell's first job always goes through, whatever the others hold (§4)."""
        got = self.r.jobs.take(self.r.jobs_shell, least=1)
        try:
            want = []
            for i in range(got):
                path, data = self.source()
                name = f"j{i}.txt"
                self.made.add(name)
                self.line(f"sha256sum {path} > {self.scratch}/{name} &",
                          lambda out: re.search(r"^\[\d+\] ", out, re.M))
                want.append((name, path, data))
            end = self.r.clock.now() + 600
            while not re.search(r"^no background jobs", self.line("jobs"), re.M):
                if self.r.clock.now() > end:
                    raise Hard("session", f"{self.name}: background jobs still there after 600 s")
                self.r.clock.sleep(0.5)
        finally:
            self.r.jobs.give(got)
        for name, path, data in want:
            line = f"cat {self.scratch}/{name}"
            out = self.line(line)
            m = re.search(r"^([0-9a-f]{64})  ", out, re.M)
            if not m:
                raise Unexpected(line, out)
            self.match([] if m.group(1) == hashlib.sha256(data).hexdigest() else
                       [f"{path}: a background job's sum differs"], "jobs")
        self.count(ops=len(want), jobs=len(want))

    # archives: the board has one slot for them all (§4.1)
    def big(self, line, ok=None):
        """A line that takes the large-job slot, whose token this worker holds. Another worker's
        try without the token may have the slot for a moment: one more go then."""
        token = self.r.big
        token.sent()
        try:
            return self.line(line, ok, 1200)
        except Refused as e:
            if e.why != "busy":
                raise
            token.busy_since = None         # nobody's line has the slot for sure now
            self.log("busy with the token held: once more")
            self.r.clock.sleep(3)
            token.sent()
            return self.line(line, ok, 1200)
        finally:
            token.busy_since = None

    def archive(self):
        token = self.r.big
        if not token.take():
            if self.phase.level >= 3 and token.held_for() > 1.0:     # §7: no tries past a limit below
                self.without_token()
            else:
                self.basic()
            return
        try:
            self.rng.choice((self.tar, self.gzip, self.gunzip, self.unzip))()
        finally:
            token.give()
        self.count(archives=1)

    def without_token(self):
        """The large-job slot while another worker's line surely has it: refused as busy (§5.2)."""
        token, line = self.r.big, f"gzip -c {self.seeds}/data.bin | wc"
        since = token.busy_since
        try:
            self.line(line)
        except Refused as e:
            if e.why != "busy":
                raise
            self.phase.refused(self.lane, "busy", True)
            return
        if since is not None and token.busy_since == since and token.held_for() > 2.0:
            self.r.limit("a second large job went through", self.name, line)

    def tar(self):
        z = self.rng.random() < 0.5
        name = "a.tar.gz" if z else "a.tar"
        self.made.add(name)
        home = home_path(self.user, "", TOP)
        done = (lambda out: re.search(r"\d+ files?, \d+ director", out))
        self.big(f"tar c{'z' if z else ''}f {self.scratch}/{name} -C {home} {self.tree.split('/')[1]}", done)
        self.made.add("x")
        self.line(f"mkdir {self.scratch}/x", self.clean)
        self.big(f"tar xf {self.scratch}/{name} -C {self.scratch}/x", done)
        files = sorted(self.model.files)
        some = self.rng.sample(files, min(6, len(files)))
        self.sums({f"{self.scratch}/x/{self.tree.split('/')[1]}/{f}": self.model.files[f]
                   for f in some}, "what tar gave back")

    def gzip(self):
        path, data = self.source()
        self.made.add("g.gz")
        self.big(f"gzip -c {path} > {self.scratch}/g.gz")
        line = f"zcat {self.scratch}/g.gz | sha256sum"
        out = self.big(line)
        m = re.search(r"^([0-9a-f]{64})  -", out, re.M)
        if not m:
            raise Unexpected(line, out)
        self.match([] if m.group(1) == hashlib.sha256(data).hexdigest() else
                   [f"{path}: gzip and zcat gave other contents"], "gzip")

    def gunzip(self):
        path, data = self.source()
        self.made.update(("h", "h.gz"))
        self.line(f"cp {path} {self.scratch}/h", self.clean, 600)
        self.big(f"gzip {self.scratch}/h", lambda out: "bytes from" in out)
        self.big(f"gunzip {self.scratch}/h.gz", lambda out: " bytes in " in out)
        self.sums({f"{self.scratch}/h": data}, "what gunzip gave back")

    def unzip(self):
        self.made.add("x")
        self.line(f"mkdir {self.scratch}/x", self.clean)
        self.big(f"unzip {self.seeds}/tree.zip -d {self.scratch}/x")
        self.sums({f"{self.scratch}/x/{n}": d for n, d in self.r.seed_zip.items()}, "what unzip gave")


class SftpLane(Worker):
    """Lane 2: bulk transfers, each read back and compared; scp; now and then a client killed part
    way through an upload."""

    lane = "sftp"
    VERIFY_EVERY = 12
    TOTAL = 8 << 20
    LS_RE = re.compile(r"^([-d])\S{9,10}\s+\S+\s+\S+\s+\S+\s+(\d+)\s+\w{3}\s+\d+\s+\S+\s+(.+?)\s*$")

    def open(self):
        self.session = self.r.connect(self.user, self.r.target.sftp)

    def do(self, commands, timeout=900.0, ok=True):
        """Runs sftp commands; returns (seconds, all its lines). ok: any error is unexpected."""
        self.r.going()
        secs, lines, errors = self.session.run(commands, timeout)
        self.log(f"sftp {' | '.join(commands)} -> {errors[:3]}")
        if ok and errors:
            line, said = " | ".join(commands), "\n".join(errors)
            if refusal(said):               # the board's SFTP server says most of them as "Failure"
                raise Refused(refusal(said), line, said)
            raise Unexpected(line, said)
        return secs, lines

    def fresh(self):
        self.clear()
        self.do([f"mkdir {self.path()}"])

    def clear(self):
        """The tree gone, by listing it: sftp has no `rm -r`."""
        def walk(d):
            for isdir, _, name in self.entries(d, False):
                if isdir:
                    walk(f"{d}/{name}")
                else:
                    self.do([f"rm {d}/{name}"], ok=False)
            self.do([f"rmdir {d}"], ok=False)
        walk(self.path())

    def leave(self):
        self.clear()

    def entries(self, path, ok=True):
        """[(is a directory, size, name)] of a directory."""
        _, lines = self.do([f"ls -ln {path}"], ok=False)
        found, other = [], []
        for x in lines:
            m = self.LS_RE.match(x.strip())
            if m:
                found.append((m.group(1) == "d", int(m.group(2)), m.group(3).rsplit("/", 1)[-1]))
            elif x.strip() and not x.startswith("sftp>"):
                other.append(x)
        if ok and other:
            raise Unexpected(f"ls -ln {path}", "\n".join(other))
        return [e for e in found if e[2] not in (".", "..")]

    def listing(self):
        problems = []
        for d in self.model.all_dirs():
            dirs, files = self.model.children(d)
            pre = d + "/" if d else ""
            want = {(True, None, n) for n in dirs} | \
                   {(False, len(self.model.files[pre + n]), n) for n in files}
            got = {(isdir, None if isdir else size, n) for isdir, size, n in self.entries(self.path(d))}
            problems += [f"{pre}{n}: the model has {'a directory' if i else f'{s} bytes'}, the board not"
                         for i, s, n in sorted(want - got, key=str)]
            problems += [f"{pre}{n}: on the board ({'a directory' if i else f'{s} bytes'}), not in the model"
                         for i, s, n in sorted(got - want, key=str)]
        return problems

    def left_behind(self):
        return "; ".join(self.listing()[:4])

    def fetch_and_compare(self, names):
        back = os.path.join(self.tmp, "back")
        for f in names:
            if os.path.exists(back):
                os.unlink(back)
            secs, _ = self.do([f"get {self.path(f)} {back}"])
            with open(back, "rb") as fh:
                got = fh.read()
            want = self.model.files[f]
            self.match([] if hashlib.sha256(got).digest() == hashlib.sha256(want).digest() else
                       [f"{f}: {len(got)} bytes came back, other than the {len(want)} sent"], "get")
            self.count(down=len(got), down_s=secs, downs=1)

    def verify(self):
        self.match(self.listing(), "ls")
        self.fetch_and_compare(sorted(self.model.files))
        self.count(verified=1)

    def step(self):
        self.rng.choices((self.transfer, self.operation, self.scp, self.killed), (6, 5, 2, 1))[0]()

    def local(self, data):
        path = os.path.join(self.tmp, "up")
        with open(path, "wb") as f:
            f.write(data)
        return path

    def data(self):
        return self.rng.randbytes(self.rng.randrange(200 << 10, self.r.big_kb << 10))

    def room(self):
        """The oldest big file goes while the tree holds enough."""
        files = self.model.files
        while sum(map(len, files.values())) > self.TOTAL:
            big = next(f for f in files if len(files[f]) > 100 << 10)
            self.do([f"rm {self.path(big)}"])
            del files[big]

    def transfer(self):
        self.room()
        name, data = self.model.free_name(self.rng, "b", ".bin"), self.data()
        secs, _ = self.do([f"put {self.local(data)} {self.path(name)}"])
        self.model.files[name] = data
        self.count(up=len(data), up_s=secs, ups=1, ops=1)
        self.fetch_and_compare([name])

    def operation(self):
        op = plan_one(self.rng, self.model, "sftp")
        local = self.local(op.data) if op.kind == "write" else None
        self.do([sftp_line(self.user, op, local, self.tree)])
        self.model.apply(op)
        self.count(ops=1)

    def scp(self):
        """One file up and back by scp, in the place of this worker's session."""
        self.room()
        name, data = self.model.free_name(self.rng, "s", ".bin"), self.data()
        back = os.path.join(self.tmp, "back")
        self.session.close()
        self.session = None
        scp = self.r.target.scp
        for args in ((self.local(data), self.path(name), True), (self.path(name), back, False)):
            secs, said = self.r.connect(self.user, lambda u, a=args: scp(u, *a))
            self.log(f"scp {args[0]} {args[1]} -> {said!r}")
            if said:
                self.open()
                raise Unexpected(f"scp {args[0]} {args[1]}", said)
            if args[2]:
                self.model.files[name] = data
        self.open()
        with open(back, "rb") as f:
            self.match([] if f.read() == data else [f"{name}: scp gave back other contents"], "scp")
        self.count(ops=2, scp=2)

    def killed(self):
        """The client killed in the middle of an upload. What the board kept of the file may be
        any beginning of it; everything else must be as it was."""
        name, data = self.model.free_name(self.rng, "k", ".bin"), self.data()
        self.session.send(f"put {self.local(data)} {self.path(name)}")
        self.r.clock.sleep(self.rng.uniform(0.2, 1.5))
        self.session.kill()
        self.session = None
        self.log(f"client killed while sending {name}")
        self.open()
        here, base = os.path.split(name)
        for n in range(10):             # the board may take a moment to see the client gone
            self.r.clock.sleep(1.0 + n)
            left = [(size, f) for isdir, size, f in self.entries(self.path(here))
                    if not isdir and f.startswith(base)]
            self.match([f"{f}: {size} bytes, more than the {len(data)} sent"
                        for size, f in left if size > len(data)], "a killed upload")
            if not left:
                break
            for _, f in left:
                self.do([f"rm {self.path((here + '/' if here else '') + f)}"], ok=False)
        self.match(self.listing(), "after a killed upload")
        self.count(killed=1)


LANES = {"files": FileLane, "sftp": SftpLane}


# --- the pauses' gate, and the monitor ------------------------------------------------------------

class Gate:
    """Where the workers stop between two steps while the run pauses."""

    def __init__(self, run):
        self.r, self.lock = run, threading.Lock()
        self.active, self.parked, self.shut = set(), set(), False

    def enter(self, w):
        with self.lock:
            self.active.add(w)

    def leave(self, w):
        with self.lock:
            self.active.discard(w)
            self.parked.discard(w)

    def pass_through(self, w):
        """False: the run is ending."""
        while not self.r.stopping():
            with self.lock:
                if not self.shut:
                    self.parked.discard(w)
                    return True
                self.parked.add(w)
            self.r.clock.sleep(0.2)
        return False

    def close(self):
        """Shuts the gate and waits until every worker is at it; False if the run stopped first."""
        self.shut = True
        while not self.r.stopping():
            with self.lock:
                if self.parked >= self.active:
                    return True
            self.r.clock.sleep(0.2)
        return False


class Monitor:
    """Lane 10: root's session, held for the whole run, and what it reads (§8.1)."""

    def __init__(self, run):
        self.r, self.lock = run, threading.RLock()
        self.sh = None
        self.logs, self.unread = LogReader(), []
        self.base = self.health = None
        self.up = 0

    def open(self):
        self.sh = self.r.connect("root", self.r.target.shell)
        if not boardio.is_root_prompt(self.sh.last_prompt):
            raise CouldntRun("the root login's prompt isn't a root shell's")

    def ask(self, line, timeout=90.0):
        with self.lock:
            out = self.sh.run(line, timeout=timeout)
        self.r.log("monitor", f"# {line}" + ("" if line != "mem" else " -> " + " ".join(out.split())[:900]))
        return out

    def look(self, first=False):
        """Reads the logs' ends; what is new waits in `unread` for the next reading."""
        with self.lock:
            lines = []
            for name in LOGS:
                out = self.ask(f"tail 40 /sys/log/{name}")
                if not re.match(r"tail: ", out):
                    lines += [f"{name}: {x}" for x in self.logs.new(name, out, first)]
            self.unread += lines
        for x in lines:
            if PENALTY_RE.search(x):
                raise CouldntRun(f"the board refuses an address for its failed logins: {x}")

    def new_log_lines(self):
        self.look()
        with self.lock:
            lines, self.unread = self.unread, []
        return lines

    def baseline(self):
        up, mem = parse_uptime(self.ask("uptime")), parse_mem(self.ask("mem"))
        rows, sd = parse_health(self.ask("health")), self.ask("sd info")
        errors = parse_sd_errors(sd)
        if up is None or mem is None or not rows or errors is None:
            raise CouldntRun("couldn't read the board: "
                             f"uptime {up}, mem {'read' if mem else 'not read'}, {len(rows)} health rows, "
                             f"card errors {errors} (is a card mounted?)")
        self.up, self.base, self.health = up, {"mem": mem, "sd": errors, "ro": "read-only" in sd}, rows
        self.fallbacks = mem.get("psram_fallbacks", 0)
        self.look(first=True)
        return mem

    def read(self, everything=True):
        """One reading. A hard failure of §9.1 is raised; a limit of §9.2 is recorded."""
        r, s = self.r, {}
        up = parse_uptime(self.ask("uptime"))
        if up is None:
            raise Hard("session", "`uptime` gave no uptime")
        if up < self.up:
            raise Hard("reset", f"the board restarted: up {self.up} s before, {up} s now")
        self.up = s["uptime_s"] = up
        mem = parse_mem(self.ask("mem"))
        if mem is None:
            raise Hard("session", "`mem` gave no figures")
        s.update(mem)
        if mem.get("psram_fallbacks", 0) > self.fallbacks:
            r.limit("a large request went from PSRAM to the heap", "monitor",
                    f"{self.fallbacks} before, {mem['psram_fallbacks']} now")
            self.fallbacks = mem["psram_fallbacks"]
        if mem.get("stack_peak", 0) > STACK_LIMIT:
            r.limit("core 0's stack over 6 KB", "monitor", f"{mem['stack_peak']} bytes since boot", once=True)
        if not everything:
            return s
        s["pass_ms"] = parse_pass(self.ask("load"))
        s["pools"] = parse_pools(self.ask("wifi stats"))
        sd = self.ask("sd info")
        errors = parse_sd_errors(sd)
        if errors is None or ("read-only" in sd and not self.base["ro"]):
            raise Hard("card", f"sd info: {' '.join(sd.split())[:300]}")
        grew = sd_grew(self.base["sd"], errors)
        if grew:
            raise Hard("card", "the card's error counters grew: " + ", ".join(grew))
        s["sd_failed"], s["sd_retried"], s["sd_timeouts"] = errors
        rows = parse_health(self.ask("health"))
        for name, status in sorted(rows.items()):
            if status == "FAIL" and self.health.get(name) != "FAIL":
                if name == "heap" and not r.psram:
                    r.phase.refused("monitor", "health: heap FAIL", True)
                    continue
                raise Hard("health", f"{name} FAIL")
            if status == "WARN" and self.health.get(name) != "WARN":
                self.health[name] = "WARN"
                r.note(f"health: {name} went to WARN")
        lines = self.new_log_lines()
        for x in lines:
            if LOG_PROBLEM_RE.match(x.split(": ", 1)[1]):
                r.warnings.append(x)
                r.log("monitor", f"new in the log: {x}")
        return s

    def penalty(self):
        """Ends the run if the board says it refuses an address for its failed logins: the
        harness's own failure (§9.1)."""
        self.look()

    def save(self, where, restarted):
        """What the board says after a hard failure, before anything restarts it again. A board
        that restarted by itself is waited for: `uptime` then has its crash report."""
        os.makedirs(where, exist_ok=True)
        lines = ["uptime", "mem", "health", "sd info", "wifi stats", "load", "who", "dmesg"]
        lines += [f"tail 400 /sys/log/{name}" for name in LOGS]
        fresh = False
        for line in lines:
            try:
                text = self.ask(line, 30)
            except (boardio.Error, OSError) as e:
                try:
                    if fresh:
                        raise CouldntRun("a new session broke as well")
                    fresh = True                    # root's session may be what broke
                    self.sh.close()
                    if restarted or self.r.hard.check == "session":
                        self.r.wait_up()
                    self.sh = self.r.connect("root", self.r.target.shell, tries=3, saving=True)
                    text = self.ask(line, 30)
                except (boardio.Error, OSError, LoginRefused, Hard, Stopped, CouldntRun) as again:
                    self.r.note(f"after the failure, `{line}` and what follows couldn't be read: {e}; {again}")
                    return
            with open(os.path.join(where, line.replace("/sys/log/", "").replace(" ", "-") + ".txt"), "w") as f:
                f.write(text + "\n")


# --- the run -----------------------------------------------------------------------------------------

class Run:
    def __init__(self, args, name, target, out, clock=None, slot=None):
        self.a, self.board, self.target, self.out = args, name, target, out
        self.clock = clock or Clock()
        self.slot = slot or (lambda: (None, True))
        self.seed, self.users = args.seed, args.users
        self.tmp = tempfile.mkdtemp(prefix="torture-")
        self.log = Timeline(os.path.join(out, "timeline.log"))
        self.samples = CsvLog(os.path.join(out, "samples.csv"), SAMPLE_COLUMNS)
        self.pauses = CsvLog(os.path.join(out, "pauses.csv"), PAUSE_COLUMNS)
        self.stop = threading.Event()       # the run ends
        self.frozen = threading.Event()     # ... at once: no worker sends another line
        self.slot_lost = self.abandoned = False
        self.full = 0                       # connections refused with every session in use
        self.lock = threading.Lock()
        self.hard = self.couldnt = None
        self.interrupted = False
        self.fails = FailCount(self.clock)
        self.gate, self.monitor = Gate(self), Monitor(self)
        self.big = Token(self.clock, "large job")
        self.phases, self.phase, self.first_pause = [], None, {}
        self.failures, self.seen, self.warnings, self.notes, self.limits = [], set(), [], [], []
        self.image = self.kind = "?"
        self.psram = False
        self.sessions = self.jobs_shell = self.filters = 1
        self.jobs = Pool(1)
        self.big_kb = 1500 if args.quick else 4000
        self.began, self.t0 = time.strftime("%Y-%m-%d %H:%M %Z"), self.clock.now()
        rng = random.Random(f"{self.seed}:seeds")
        text = []
        while sum(map(len, text)) < 200 << 10:
            text.append(random_text(rng) + "\n")
        self.seed_text = "".join(text).encode()
        self.seed_data = rng.randbytes(150 << 10)
        self.seed_zip = {"one.txt": self.seed_text[:60000], "two.bin": rng.randbytes(40000),
                         "three.txt": b"three\n"}

    # what ends the run, and what it records
    def end(self, hard=None, couldnt=None):
        """Ends the run at once. The first reason is the run's, but wrong contents are the board's
        failure whatever else went wrong, unless the slot was lost: then it is another's board."""
        with self.lock:
            if self.hard is None and hard and (self.couldnt is None or
                                               hard.check == "contents" and not self.slot_lost):
                self.hard = hard
            elif self.hard is None and self.couldnt is None:
                self.couldnt = couldnt
            self.frozen.set()
            self.stop.set()
        self.log("run", f"stop: {hard or couldnt}")

    def stopping(self):
        """The run is ending. A first Ctrl-C only sets `interrupted`: a signal handler takes no
        locks."""
        return self.interrupted or self.stop.is_set()

    def going(self):
        """Before every line a worker sends: none after a hard failure or a lost slot."""
        if self.frozen.is_set():
            raise Stopped()

    def trace(self, who):
        import traceback
        self.log(who, traceback.format_exc())

    def stopped(self):
        if self.stopping():
            raise Stopped()

    def limit(self, what, who, text, once=False):
        """A limit of §9.2: recorded, and the verdict is FAIL; the run goes on."""
        with self.lock:
            if once and what in self.seen:
                return
            self.seen.add(what)
            self.failures.append((what, who, text))
        self.log(who, f"FAIL {what}: {text}")

    def note(self, text):
        with self.lock:
            if text not in self.notes:
                self.notes.append(text)
        self.log("run", f"note: {text}")

    def connect(self, user, opener, tries=5, saving=False):
        """opener(user), within the count of failed connections. The board may take a moment to
        free the place of a session that just ended, so a refusal is tried again."""
        last = None
        for n in range(tries):
            if n:
                self.clock.sleep(2.0 * n)
            try:
                return self.once(user, opener, saving)
            except LoginRefused as e:
                last = e
                if e.kind == "gone" and self.monitor.base and not saving:
                    self.monitor.penalty()
                    self.note(f"a connection ended before its login, with no reason given: {user}: {e}")
        text = f"{user}: no session after {tries} tries ({last.kind}): {last}"
        if self.monitor.base is None or last.kind != "gone":
            # Refused in the board's own words: another session of this workstation may hold the place.
            who = "" if self.monitor.base is None or saving else "; logged in: " + self.monitor.ask("who")
            raise CouldntRun(text + who)
        raise Hard("session", text)

    def once(self, user, opener, saving=False):
        """One try at a connection, counted if it ends without a login; ends the run at the most
        such connections a run may have (--max-failed)."""
        if not saving:
            self.going()
        if not self.fails.begin((lambda: False) if saving else self.frozen.is_set):
            raise Stopped()
        failed = True
        try:
            got = opener(user)
            failed = False
            return got
        except boardio.Error:                   # lost after its login (scp)
            failed = False
            raise
        except LoginRefused as e:
            failed = e.kind != "all"            # the board doesn't count that one
            if not failed:
                self.full += 1
            self.log("run", f"{user}: connection refused ({e.kind}): {e}")
            raise
        finally:
            self.fails.end(failed)
            if failed and self.fails.failed >= self.a.max_failed and not saving:
                raise CouldntRun(f"{self.fails.failed} connections ended without a login: the most "
                                 "this run may have (--max-failed)")

    def check_slot(self):
        """The slot is still ours, asked at most once a minute."""
        now = self.clock.now()
        if now - self.last_slot < 60:
            return
        self.last_slot = now
        why, answered = self.slot()
        self.slot_silent = 0 if why is None else self.slot_silent + 1
        if why and (answered or self.slot_silent >= 4):
            self.slot_lost = True
            raise CouldntRun(f"slot: {why}")

    # the start
    def prepare(self):
        """Fresh directories, and the files the lanes read, for each user."""
        for u in self.users:
            self.stopped()
            self.check_slot()
            home = home_path(u, "", TOP)
            sh = self.connect(u, self.target.shell)
            try:
                there = sh.run(f"ls -A {home}")
                if not re.search(r"no such|not found", there, re.I) and MARK not in there:
                    raise CouldntRun(f"{home} is on the board and isn't this tool's: move it away")
                sh.run(f"rm -r {home}", timeout=600)
                for line in (f"mkdir {home}", f'echo "tools/board/torture.py" > {home}/{MARK}',
                             f"mkdir {home}/seed"):
                    out = sh.run(line)
                    if classify_shell(out) != "clean":
                        raise CouldntRun(f"{u}: {line!r}: {out.strip()[:200]!r}")
            finally:
                sh.close()
            z = io.BytesIO()
            with zipfile.ZipFile(z, "w", zipfile.ZIP_DEFLATED) as f:
                for n, d in self.seed_zip.items():
                    f.writestr(n, d)
            lines = []
            for n, d in (("text.txt", self.seed_text), ("data.bin", self.seed_data), ("tree.zip", z.getvalue())):
                with open(os.path.join(self.tmp, n), "wb") as f:
                    f.write(d)
                lines.append(f"put {self.tmp}/{n} {home}/seed/{n}")
            s = self.connect(u, self.target.sftp)
            try:
                errors = s.run(lines)[2]
            finally:
                s.close()
            if errors:
                raise CouldntRun(f"{u}: the seed files: {errors[:3]}")

    def reboot(self):
        self.check_slot()
        sh = self.connect("root", self.target.shell)
        try:
            out = sh.run("reboot", timeout=15)
            raise CouldntRun(f"`reboot` answered {out.strip()[:200]!r}")
        except (boardio.Error, OSError):
            pass                                    # the connection went with the board
        finally:
            sh.close()
        self.clock.sleep(8)
        self.wait_up()

    def wait_up(self):
        """Until the board's SSH port answers; seeing that costs a failed connection."""
        self.fails.begin()
        failed = True
        try:
            failed = self.target.wait_up()
        finally:
            self.fails.end(failed)
        self.clock.sleep(5)

    def find_limits(self):
        """§4.2: sessions of each kind opened until the board refuses one, then the jobs and the
        filters. The try past the users' share comes before the monitor logs in: root's session
        would make it one past them all."""
        held, share = [], None
        try:
            while share is None and len(held) < MOST_SESSIONS:
                u = self.users[len(held) % len(self.users)]
                self.stopped()
                self.check_slot()
                try:
                    held.append(self.once(u, self.target.shell))
                except LoginRefused as e:
                    if e.kind == "gone":
                        raise CouldntRun(f"looking for the session limit: {e}") from None
                    share = len(held)
                    if e.kind == "all":
                        self.limit("no session was kept for root", "limits", str(e))
            if not share:
                raise CouldntRun("no user could log in" if not held else
                                 f"no session limit found in {MOST_SESSIONS} logins")
            self.sessions = share
            self.monitor.open()
            there = [x for x in self.monitor.ask("who").splitlines()
                     if x.strip() and "console" not in x and "(detached" not in x]
            if len(there) > share + 1:
                raise CouldntRun("another login is on the board, so its limits can't be found: " + "; ".join(there))
            if KEPT_FOR_ROOT not in self.monitor.ask("dmesg"):
                self.limit("the user past the share was refused in other words", "limits",
                           f"the log hasn't {KEPT_FOR_ROOT!r}")
            try:
                self.once(self.users[0], self.target.shell).close()
                self.limit("a session past them all went through", "limits", f"{share} users' and root's held")
                every = "more than " + str(share + 1)
            except LoginRefused as e:
                m = ALL_IN_USE_RE.search(str(e))
                every = int(m.group(1)) if m else "?"
                if every != share + 1:
                    self.limit("the session past them all was refused in other words", "limits", str(e))
            self.limits += [("SSH sessions", every), ("SSH sessions users may hold", share)]
            self.find_jobs([(s, self.users[i % len(self.users)]) for i, s in enumerate(held)] +
                           [(self.monitor.sh, self.users[0])])
            self.find_filters(held[0])
        finally:
            for s in held:
                s.close()
        self.limits.append(("Detached shells, web server, TLS, cron", "not looked for yet (steps 2 and 3)"))
        self.clock.sleep(2)

    def find_jobs(self, shells):
        """`tail -f` in the background ([(shell, whose file)], root's shell too). The first shell
        until it is refused: a shell's own limit. Then the others, one in each first, since a
        shell's first goes through whatever the board holds: so the board's limit shows only at a
        second one."""
        counts, own, board = [0] * len(shells), None, None

        def one_more(i):
            """Which limit refused another job in shell i: 'shell', 'board', or None."""
            sh, user = shells[i]
            out = sh.run(f"tail -f {home_path(user, MARK, TOP)} &")
            m = JOBS_RE.search(out)
            if m:
                return "shell" if m.group(1) else "board"
            if not re.search(r"^\[\d+\] ", out, re.M):
                raise CouldntRun(f"looking for the job limit: {out.strip()[:200]!r}")
            counts[i] += 1
            return None
        try:
            open_shells = list(range(len(shells)))
            why = None
            while why is None and counts[0] < 64:
                why = one_more(0)
            own = counts[0]
            if why == "board":
                board = own
            open_shells.remove(0)
            while board is None and open_shells:
                for i in list(open_shells):
                    why = one_more(i)
                    if why == "board":
                        board = sum(counts)
                        break
                    if why == "shell":
                        open_shells.remove(i)
            self.jobs_shell = own
            self.jobs = Pool(board if board is not None else sum(counts))
            self.limits += [("Background jobs of a shell", own),
                            ("Background jobs on the board", board if board is not None else
                             f"at least {sum(counts)}: every shell was full first")]
        finally:
            for i, (sh, _) in enumerate(shells):
                for n in range(1, counts[i] + 1):
                    sh.run(f"kill %{n}")

    def find_filters(self, sh):
        for n in range(1, 40):
            out = sh.run("echo x" + " | grep x" * n)
            if FILTERS_RE.search(out):
                self.filters = n - 1
                break
            if out.strip() != "x":
                raise CouldntRun(f"looking for the filter limit: {out.strip()[:200]!r}")
        else:
            self.filters = 39
        self.limits.append(("Filters in a line", self.filters))

    # the phases
    def plan(self):
        """[(level, name, lanes, workers, seconds)] of what this run does."""
        a = self.a
        lanes = [n for n in LANES if not a.only or n in a.only]
        one, two = (180, 600) if a.quick else (900, 3600)
        if a.minutes:
            one = two = a.minutes * 60
        phases = []
        if 1 in a.level:
            phases += [(1, f"{n} alone", [n], 1, one) for n in lanes]
        if 2 in a.level:
            phases.append((2, "a worker in every session", lanes, self.sessions, two))
        return phases

    def run_phase(self, level, name, lanes, workers, seconds):
        phase = self.phase = Phase(level, name, workers)
        self.phases.append(phase)
        self.log("run", f"level {level}: {name}, {workers} workers, {seconds} s")
        every = 180 if self.a.quick else 1800
        shift_s = 300 if self.a.quick else 600
        end, shift = self.clock.now() + seconds, 0
        next_pause = self.clock.now() + min(60, seconds / 4)
        rng = random.Random(f"{self.seed}:{level}:{name}")
        ended = threading.Event()
        sampler = threading.Thread(target=self.sample_loop, args=(phase, ended), daemon=True)
        sampler.start()
        crew = []
        try:
            while self.clock.now() < end and not self.stopping():
                # Every lane has a worker when there are enough; who does what changes each shift.
                cast = [lanes[i % len(lanes)] for i in range(workers)]
                rng.shuffle(cast)
                crew = [LANES[l](self, phase, i, self.users[(i + shift) % len(self.users)], shift)
                        for i, l in enumerate(cast)]
                mix = " + ".join(f"{cast.count(l)} {l}" for l in lanes if l in cast)
                for w in crew:
                    self.gate.enter(w)
                    w.start()
                over = min(end, self.clock.now() + shift_s)
                while self.clock.now() < over and not self.stopping():
                    t = self.clock.now()
                    self.clock.sleep(1.0)
                    self.minute()
                    phase.seconds += self.clock.now() - t
                    if self.clock.now() >= next_pause:
                        t = self.clock.now()
                        self.pause(phase, mix)
                        lost = self.clock.now() - t
                        end, over = end + lost, over + lost
                        next_pause = self.clock.now() + every
                if self.clock.now() >= end:
                    t = self.clock.now()
                    self.pause(phase, mix)
                    end += self.clock.now() - t
                    shift_ends = True
                else:
                    shift_ends = False
                self.dismiss(crew)          # with a last check of each worker's files
                shift += 1
                if shift_ends:
                    break
        except KeyboardInterrupt:           # the second Ctrl-C: nothing is waited for
            self.abandoned = True
            self.frozen.set()
            raise
        finally:
            ended.set()
            if not self.abandoned:
                self.dismiss(crew)
                while sampler.is_alive():
                    sampler.join(0.1)

    def dismiss(self, crew):
        """Each worker ends its step, checks its files and leaves."""
        for w in crew:
            w.over.set()
        for w in crew:
            while w.is_alive():
                w.join(0.1)
                if not self.frozen.is_set():
                    self.minute()
        if crew and not self.stopping():
            self.clock.sleep(1)                     # the board frees their places

    def sample_loop(self, phase, ended):
        while not ended.is_set() and not self.stopping():
            if not self.gate.shut:
                self.guard(lambda: self.sample(phase))
            end = self.clock.now() + 30
            while self.clock.now() < end and not ended.is_set() and not self.stopping():
                self.clock.sleep(0.5)

    def guard(self, what):
        """what(), with what goes wrong in it as the end of the run."""
        try:
            what()
        except Stopped:
            pass
        except Hard as e:
            self.end(hard=e)
        except CouldntRun as e:
            self.end(couldnt=str(e))
        except (boardio.Error, OSError) as e:
            if self.monitor.base is None:           # before the load began
                self.end(couldnt=f"{type(e).__name__}: {e}")
                return
            self.end(hard=Hard("session", f"root's: {type(e).__name__}: {e}"))
        except Exception as e:
            self.end(couldnt=f"monitor: {type(e).__name__}: {e}")
            self.trace("monitor")

    def sample(self, phase):
        s = self.monitor.read()
        phase.samples.append(s)
        self.samples.row({"utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
                          "level": phase.level, "phase": phase.name, **s})

    def pause(self, phase, mix):
        """Every lane stopped where it is, its session open, and memory against the first such
        pause (§8.2)."""
        def steps():
            t = self.clock.now()
            closed = self.gate.close()
            phase.seconds += self.clock.now() - t       # the workers were ending their steps
            if not closed:
                return
            self.clock.sleep(5 if self.a.quick else 15)
            s = self.monitor.read(everything=False)
            first = self.first_pause.setdefault((phase.level, mix), s)
            s.update(pause_row(first, s), mix=mix, label=f"{len(phase.pauses) + 1}")
            phase.pauses.append(s)
            self.pauses.row({"utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
                             "level": phase.level, "phase": phase.name, **s})
            self.log("run", f"pause {s['label']} ({mix}): {s['heap_used']} in use, largest block "
                            f"{s['heap_largest']}, {s['held_more']:+d} held")
        if not self.stopping():
            self.guard(steps)
        self.gate.shut = False

    last_minute = slot_silent = 0
    last_slot = -1e9

    def minute(self):
        """Once a minute: the slot is still ours, and a line on the screen."""
        try:
            self.check_slot()
        except CouldntRun as e:
            self.end(couldnt=str(e))
            return
        now = self.clock.now()
        if now - self.last_minute < 60:
            return
        self.last_minute = now
        p = self.phase
        s = p.samples[-1] if p.samples else {}
        rates = ", ".join(f"{lane} {label} {every:.0f} {unit}" for lane, label, unit, _, every, _ in p.rates())
        print(f"{(now - self.t0) / 60:4.0f} min  level {p.level} {p.name}: {rates or 'starting'}; heap "
              f"{s.get('heap_used', '-')} in use, largest block {s.get('heap_largest', '-')}"
              + (f", PSRAM {s['psram_used']}" if "psram_used" in s else "")
              + f", longest pass {s.get('pass_ms', '-')} ms; {sum(p.refusals.values())} refused, "
              f"{len(self.failures)} failures", flush=True)

    # the whole
    def go(self):
        """Runs it all; returns the exit status."""
        def steps():
            if self.a.reboot:
                self.reboot()
            self.prepare()
            self.find_limits()
            self.monitor.baseline()
            text = self.monitor.ask("version")
            self.image = text.splitlines()[0] if text else "?"
            if "build: " in text:
                self.image += " (" + re.search(r"build: (.*)", text).group(1) + ")"
            self.psram = "psram_used" in self.monitor.base["mem"]
            self.kind = "with PSRAM (Pico Plus 2 W)" if self.psram else "without PSRAM (Pico 2 W)"
            print("limits found: " + "; ".join(f"{k}: {v}" for k, v in self.limits), flush=True)
            for p in self.plan():
                self.stopped()
                self.run_phase(*p)
        try:
            self.guard(steps)
            if self.hard:
                self.monitor.save(os.path.join(self.out, "failure"), self.hard.check == "reset")
            else:
                self.cleanup()
        except KeyboardInterrupt:
            self.interrupted = True
            self.note("ended at once: nothing was cleaned up on the board")
        finally:
            self.close()
        verdict, code = self.verdict()
        with open(os.path.join(self.out, "report.md"), "w") as f:
            f.write(report(self.facts(verdict)))
        return code

    def verdict(self):
        if self.hard:
            return "FAIL", 1
        if self.couldnt:
            return "couldn't run", 2
        if self.failures:
            return "FAIL", 1
        if self.interrupted:
            return "stopped early, nothing failed until then", 2
        return "PASS", 0

    def facts(self, verdict):
        reason = (f"Stopped by a hard failure, {self.hard}. The board was left as it was." if self.hard else
                  f"No verdict on the board: {self.couldnt}" if self.couldnt else "")
        load = ", ".join(f"{x:.0f}" for x in os.getloadavg())
        return {"board": self.board, "verdict": verdict, "reason": reason, "image": self.image,
                "kind": self.kind, "seed": self.seed, "mode": "quick" if self.a.quick else "default",
                "users": self.users, "began": self.began, "minutes": (self.clock.now() - self.t0) / 60,
                "load": load, "limits": self.limits, "fail_total": self.fails.failed, "max_failed": self.a.max_failed,
                "fail_most": self.fails.most, "full": self.full, "failures": self.failures, "phases": self.phases,
                "warnings": self.warnings, "log_missed": self.monitor.logs.missed, "notes": self.notes}

    def cleanup(self):
        """The run's directories gone. Its workers have left: root's session does it."""
        self.last_slot = -1e9
        try:
            self.check_slot()
        except CouldntRun:
            pass
        if self.slot_lost or self.slot_silent:
            self.note("the slot isn't surely ours: nothing was cleaned up on the board")
            return
        if not self.monitor.sh:
            self.note("root's session was never open: what was made on the board is still there")
            return
        try:
            for u in self.users:
                home = home_path(u, "", TOP)
                self.monitor.ask(f"rm -r {home}", 600)
                there = self.monitor.ask(f"ls -A {home}")
                self.log("run", f"{home} after its removal: {there.strip()[:100]!r}")
                if not re.search(r"no such|not found", there, re.I):
                    self.note(f"{home} couldn't be removed: {there.strip()[:200]!r}")
        except (boardio.Error, OSError) as e:
            self.note(f"cleanup: {e}")

    def close(self):
        if self.monitor.sh:
            self.monitor.sh.close()
        self.samples.close()
        self.pauses.close()
        self.log.close()
        shutil.rmtree(self.tmp, ignore_errors=True)


def parse_args(argv=None):
    ap = argparse.ArgumentParser(description="Load test of a board: several features busy at once.")
    sub = ap.add_subparsers(dest="command", required=True)
    r = sub.add_parser("run", help="run it on a board whose slot you hold")
    r.add_argument("--who", required=True, help="your name in the board slot (tools/board/lock.sh)")
    r.add_argument("--board", help="the board's name in boards.conf (default: its one shared board)")
    r.add_argument("--host", help="the board's SSH address (default: its `host` in boards.conf)")
    r.add_argument("--quick", action="store_true", help="about 20 minutes: a few at each level")
    r.add_argument("--level", type=int, action="append", choices=(1, 2), help="only this level "
                   "(repeatable; 3 and 4 aren't built yet)")
    r.add_argument("--only", type=lambda s: s.split(","), help="only these lanes: " + ",".join(LANES))
    r.add_argument("--minutes", type=float, help="this long for each part of a level")
    r.add_argument("--users", type=lambda s: s.split(","), default=["jmartinez", "claude"],
                   help="users on the board, two or more (default jmartinez,claude)")
    r.add_argument("--seed", default="torture", help="another seed than the fixed one")
    r.add_argument("--out", help="the run's directory (default ~/sos-soak/torture-<board>-<time>)")
    r.add_argument("--max-failed", type=int, default=10, metavar="N", help="end the run at this many "
                   "connections that ended without a login (default 10)")
    r.add_argument("--no-reboot", dest="reboot", action="store_false", help="don't restart the board first")
    a = ap.parse_args(argv)
    a.level = a.level or [1, 2]
    bad = [x for x in a.only or [] if x not in LANES]
    if bad:
        ap.error(f"no lane {', '.join(bad)}: {', '.join(LANES)}")
    if "root" in a.users or len(set(a.users)) != len(a.users):
        ap.error("--users: ordinary users, each once; root's session is the monitor's")
    return a


def main(argv=None):
    a = parse_args(argv)
    board, host, why = boardio.pick_target(a.board, a.host)
    why = why or boardio.slot_holder_check(a.who, board["name"], timeout=20)
    if why:
        print(f"torture: {why}", file=sys.stderr)
        return 2
    out = a.out or os.path.expanduser(f"~/sos-soak/torture-{board['name']}-{time.strftime('%Y%m%d-%H%M')}")
    if os.path.exists(os.path.join(out, "timeline.log")):
        print(f"torture: {out} holds a run already", file=sys.stderr)
        return 2
    os.makedirs(out, exist_ok=True)
    run = Run(a, board["name"], Target(host), out,
              slot=lambda: boardio.slot_holder_answer(a.who, board["name"], timeout=20))

    def on_sigint(*_):
        if run.interrupted:
            raise KeyboardInterrupt
        run.interrupted = True
        os.write(2, b"torture: ending after each worker's step (Ctrl-C again: at once)\n")
    signal.signal(signal.SIGINT, on_sigint)
    port, console = boardio.console_port(board), None
    if port and os.path.exists(port):
        console = ConsoleCapture(port, os.path.join(out, "console.log"), run.log)
        console.start()
    else:
        run.note("the board isn't on this machine's USB: no console capture")
    print(f"torture on {board['name']} ({host}), seed {a.seed}, out {out}", flush=True)
    code = run.go()
    if console:
        console.over.set()
        console.join(3)
        size = os.path.getsize(os.path.join(out, "console.log"))
        with open(os.path.join(out, "report.md"), "a") as f:
            f.write(f"\nThe console's capture: {size} bytes. A locked console may hold back what it would print, "
                    "so little there is no proof that nothing happened.\n")
    with open(os.path.join(out, "report.md")) as f:
        print(f.readline().lstrip("# ").rstrip())
    for what, who, text in run.failures[:10]:
        print(f"  {what} ({who}): {text[:200]}")
    if run.hard or run.couldnt:
        print(f"  {run.hard or run.couldnt}")
    print(f"  {out}/report.md")
    return code


if __name__ == "__main__":
    sys.exit(main())
