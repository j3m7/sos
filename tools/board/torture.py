#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# A load test of a board: several features busy at once, at the limits the board has, with a
# report on how it held up (docs/design/torture-test.md). Built so far, of its §14: the frame, lane
# 1 (files over a user's shell), 2 (SFTP and scp), 3 (keys typed into edit, more and watch, each
# echo timed), 4 (Lua on core 1), 8 (cron and wall) and 10 (the monitor, on root's session), and
# levels 1 (each lane alone) and 2 (a worker in every session users may have, the lanes in turn).
# Detached shells and tries past a limit are written for level 3, which can't be chosen yet.
# Lanes 4 and 8 need an image with Lua (-DSOS_FEATURE_LUA=ON, off by default): on another, leave them out with --only.
#
#   tools/board/torture.py run --who NAME --board dev-3 --quick     # about 25 minutes
#   tools/board/torture.py run --who NAME --board dev-3             # about 2 hours: ask the user first
#   tools/board/torture.py run --who NAME --board dev-3 --only sftp,core1
#
# It holds no figure of the board's limits: it finds them at the start, by trying until it is
# refused (§4.2). Its own failed logins stay far under the number at which the board refuses this
# workstation's address (torturelib.FailCount), since every other session connects from it too.
#
# Needs the board's slot (lock.sh take --who NAME ...), root and the --users on the board, each
# with a key here. It reboots the board first (--no-reboot: not), writes only below
# /home/<user>/torture, and removes that at the end, with the cron entries it added (never another).
# Only cron itself writes elsewhere: a run of an entry that is refused, as a Lua one is while core 1
# has a script, adds a line to the user's own ~/cron.log.
# After a hard failure the files stay as they are, for a look; nothing of the run goes on running.
# Ctrl-C ends the run after each worker's step and cleans up; a second one ends it at once.
#
# For sizing a board's limits, not a standard test: nothing of it, its own test included, is in the
# host tests, CI or pr-ready.
#
# Leaves a directory under ~/sos-soak/: report.md, timeline.log, samples.csv, pauses.csv,
# console.log (board on USB), and failure/ after a hard failure. Standard library only.
# Exit status: 0 PASS, 1 FAIL, 2 couldn't run (no verdict on the board).

import argparse
import functools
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
    ALL_IN_USE_RE, Clock, CouldntRun, Ear, FILTERS_RE, FailCount, JOBS_RE, KEPT_FOR_ROOT, LOG_PROBLEM_RE,
    LogReader, MISSED_RE, NO_PLACE_RE, PENALTY_RE, Phase, Pool, SHELL_KEPT_FOR_ROOT, STACK_LIMIT, Screen, Timeline, Token,
    parse_mem, parse_pass, parse_polls, parse_pools, pause_row, refusal, report, take_walls)

TOP = "torture"                         # the run's directory in each user's home
MARK = "made-by-torture"                # the file that says so
LOGS = ("kern.log", "auth.log", "daemon.log", "user.log")
MOST_SESSIONS = 24                      # where looking for the session limit gives up
MOST_DETACHED = 16                      # ... and for the detached shells'
SCRIPTS = os.path.join(os.path.dirname(os.path.abspath(__file__)), "torture.d")     # the Lua scripts
SAMPLE_COLUMNS = ["utc", "level", "phase", "uptime_s", "heap_used", "heap_top", "heap_free", "heap_largest",
                  "psram_used", "psram_free", "psram_largest", "psram_fallbacks", "stack_peak",
                  "pass_ms", "lwip_used", "lwip_peak", "sd_failed", "sd_retried", "sd_timeouts"]
PAUSE_COLUMNS = ["utc", "level", "phase", "label", "mix", "heap_used", "heap_top", "heap_free",
                 "heap_largest", "psram_used", "psram_largest", "held_more", "block_less",
                 "longest_pass_ms", "longest_in"]


class Hard(SoakFailure):
    """A hard failure (§9.1): every lane stops, and its files stay on the board."""


class LoginRefused(Exception):
    """A connection that ended before its login. kind: 'denied' (the login was refused), 'all'
    (every session in use: refused before any login, which the board doesn't count), 'place' (logged
    in, but no place for a shell, or for SFTP: not counted either) or 'gone'."""

    def __init__(self, kind, text):
        super().__init__(text)
        self.kind = kind

    @classmethod
    def read(cls, text):
        if ALL_IN_USE_RE.search(text):
            return cls("all", ALL_IN_USE_RE.search(text).group(0))
        if NO_PLACE_RE.search(text):
            return cls("place", NO_PLACE_RE.search(text).group(0))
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


# A shell with no terminal, or one with, clears the row it is on before it prints a message that
# isn't the command's, and draws the prompt and what was typed again below (shell_hide_input()).
ERASED_RE = re.compile(r"[^\n]*\r\x1b\[K")


class Lines:
    """Lines typed at a shell's prompt, and what each answered. Other sessions' messages may come at
    any time, so a line's answer begins after its own echo and ends at the prompt after that; what
    came between two lines is kept in `between`. The class it is mixed into has boardio._Channel's
    buf, write() and _read()."""

    between = before = ""

    def answer(self, line):
        """What followed the line's echo, up to the prompt; None while that hasn't come."""
        text = boardio.clean(ERASED_RE.sub("", self.buf))
        m = re.search(re.escape(line.rstrip()) + r" *\n", text)
        if not m:
            return None
        self.before = text[:m.start()]
        text, prompt = boardio.split_prompt(text[m.end():], self.last_prompt)
        if prompt is None or text and not text.endswith("\n"):
            return None
        self.last_prompt = prompt
        return text.rstrip("\n")

    def expect(self, done, line, timeout):
        """Reads until done() gives something else than None and nothing more comes."""
        end = time.monotonic() + timeout
        while True:
            if done() is not None and not self._read(0.3):
                got = done()
                self.between += self.before         # what came while the line was on its way
                self.buf = self.before = ""
                return got
            if time.monotonic() > end:
                raise boardio.Error(f"no prompt in {timeout:.0f} s after {line!r}; got "
                                    f"{boardio.clean(self.buf)[-200:]!r}")
            if done() is None:
                self._read(min(0.5, timeout))

    def run(self, line, timeout=30.0):
        while self._read(0.05):
            pass
        self.between += boardio.clean(ERASED_RE.sub("", self.buf))
        self.buf = ""
        self.write(line + "\r")
        return self.expect(lambda: self.answer(line), line, timeout)


class Shell(Lines, boardio.Ssh):
    """A user's shell over `ssh -T`."""

    def attach(self, label, timeout=30.0):
        """`attach d<n>`: this connection goes on in the detached shell, whose own prompt ends the
        answer. The one `attach` was typed at may be drawn first, and is erased."""
        line = f"attach {label}"

        def done():
            text = self.answer(line)
            return text if text and re.search(r"^attach(?:ed to|:) ", text, re.M) else None
        self.between += boardio.clean(self.buf)
        self.buf = ""
        self.write(line + "\r")
        return self.expect(done, line, timeout)

    def drop(self):
        """The connection gone with no goodbye: the client killed."""
        try:
            os.killpg(self.proc.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        self.proc.wait()
        self.proc.stdin.close()
        self.proc.stdout.close()


class Tty:
    """The bytes of `ssh -tt` on a terminal of our own, past the login."""

    ROWS, COLS = 24, 160                            # wide, so that no line typed at the prompt wraps

    def __init__(self, host, user, extra):
        self.fd, theirs = os.openpty()
        termios.tcsetwinsize(theirs, (self.ROWS, self.COLS))
        self.p = subprocess.Popen(["ssh", "-tt", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10", *extra,
                                   f"{user}@{host}"], stdin=theirs, stdout=theirs, stderr=theirs,
                                  start_new_session=True)
        os.close(theirs)
        seen, end = b"", time.monotonic() + 30
        try:
            while not boardio.ends_with_prompt(text := boardio.clean(seen.decode("utf-8", "replace"))):
                if time.monotonic() > end:
                    raise boardio.Error("no prompt in 30 s")
                seen += self.read(0.5)
            while more := self.read(1.0):           # the greeting may go on after a first prompt
                seen += more
        except boardio.Error as e:
            self.close(at_prompt=False)
            raise LoginRefused.read(f"{text}\n{e}") from None
        self.last_prompt = boardio.split_prompt(boardio.clean(seen.decode("utf-8", "replace")))[1]

    def read(self, timeout):
        """What came, b"" when nothing did in `timeout` seconds."""
        if not select.select([self.fd], [], [], timeout)[0]:
            return b""
        try:
            data = os.read(self.fd, 65536)
        except OSError:                             # EIO: ssh has ended
            data = b""
        if not data:
            raise boardio.Error("connection closed")
        return data

    def write(self, data):
        os.write(self.fd, data)

    def close(self, at_prompt=True):
        try:
            if at_prompt:
                self.write(b"logout\r")
                self.p.wait(timeout=5)
        except (OSError, subprocess.TimeoutExpired):
            pass
        if self.p.poll() is None:
            os.killpg(self.p.pid, signal.SIGKILL)
            self.p.wait()
        if self.fd is not None:
            os.close(self.fd)
            self.fd = None


class Typist(Lines):
    """A person at a terminal (a Tty): lines at the prompt, and keys into full-screen programs, each
    timed until the screen shows what it did. In real time: that is what a person waits."""

    LIMIT = 60.0                                    # seconds a key may take before the session is lost

    def __init__(self, tty):
        self.tty, self.screen, self.buf = tty, Screen(), ""
        self.last_prompt = tty.last_prompt

    def write(self, text):
        self.tty.write(text.encode())

    def _read(self, timeout):
        data = self.tty.read(timeout)
        self.screen.feed(data)
        self.buf += data.decode("utf-8", "replace")
        while self.screen.asked:                    # a full-screen program asks its terminal's size
            self.screen.asked -= 1
            self.write(f"\x1b[{Tty.ROWS};{Tty.COLS}R")
        return bool(data)

    def until(self, done, what, line=None):
        """Reads until the screen is as done() wants it. With `line`, which started the program:
        returns what the shell said when the prompt came back instead, else None."""
        end = time.monotonic() + self.LIMIT
        while not done():
            if line and not self.screen.alt:
                said = self.answer(line)
                if said is not None:
                    return said
            if time.monotonic() > end:
                rows = sorted(self.screen.rows.items(), reverse=True)       # the last row says most
                raise boardio.Error(f"{what}: not on the screen after {self.LIMIT:.0f} s, from the last row up: "
                                    f"{[(n, x.strip()[:120]) for n, x in rows]}"[:900])
            self._read(0.5)
        return None

    def start(self, line, done):
        """Starts a full-screen program: None once its screen is as done() wants it, or what the
        shell said if it didn't start."""
        while self._read(0.05):
            pass
        self.between += boardio.clean(ERASED_RE.sub("", self.buf))
        self.buf = ""
        self.write(line + "\r")
        said = self.until(lambda: self.screen.alt and done(), line, line)
        if said is not None:
            self.expect(lambda: self.answer(line), line, 30)
        return said

    def key(self, key, done, what):
        """Types one key; returns the ms until done()."""
        t0 = time.monotonic()
        self.write(key)
        self.until(done, what)
        return (time.monotonic() - t0) * 1000

    def leave(self, key):
        """The key that ends the program; then the prompt is back."""
        def done():
            text = boardio.clean(ERASED_RE.sub("", self.buf.rsplit("\x1b[?1049l", 1)[-1]))
            return True if not self.screen.alt and boardio.ends_with_prompt(text) else None
        self.write(key)
        self.expect(done, key, 30)

    def close(self, ours=True):
        """ours: the board's slot is still the run's. A program left open is ended first, as the
        board would keep the shell for it, detached, for good."""
        if ours and self.screen.alt:
            try:
                for keys in ("\x11", "\x11", "q"):   # edit: out, whatever was typed; more and watch: q
                    self.write(keys)
                    end = time.monotonic() + 2
                    while self.screen.alt and time.monotonic() < end:
                        self._read(0.2)
                    if not self.screen.alt:
                        break
            except (boardio.Error, OSError):
                pass
        self.tty.close(at_prompt=ours and not self.screen.alt)


class SftpSession:
    """One `sftp -b -` that stays open, with markers: `!echo` runs here once the commands before it
    are done."""

    # What sftp prints of its own; any other line is an error.
    QUIET_RE = re.compile(r"^(?:sftp> .*|Changing mode on .*|Uploading .*|Fetching .*|Retrieving .*|Connected to .*|)$")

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
        s = Shell(self.host, user, self.extra(user), new_session=True)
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

    def tty(self, user):
        return Tty(self.host, user, self.extra(user))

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
        if p.returncode and NO_PLACE_RE.search(said):
            raise LoginRefused.read(said)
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
            self.hang_up()

    def hang_up(self):
        self.r.deaf(self.name)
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


class ShellLane(Worker):
    """What the lanes that type at a user's prompt share: a line and its answer, the tree and the
    scratch directory, and small file operations."""

    def open(self):
        self.session = self.r.connect(self.user, self.r.target.shell)
        self.r.listen(self.name)

    def line(self, line, ok=None, timeout=180.0, allow=()):
        """A line's answer. A refusal is raised, unless `allow` has its reason: one the line is there
        to bring about."""
        self.r.going()
        began = self.r.clock.now()
        out = self.r.hear(self.name, self.session, self.session.run(line, timeout=timeout), began)
        self.log(f"$ {line} -> {out.strip()[:160]!r}")
        why = refusal(out)
        if why and why not in allow:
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

    def tidy(self):
        """An empty scratch directory, for the next step."""
        if self.made:
            self.line(f"rm -r {self.scratch}", self.clean, 600)
            self.made.clear()
            self.line(f"mkdir {self.scratch}", self.clean)

    def basic(self):
        op = plan_one(self.rng, self.model, "shell")
        self.line(shell_line(self.user, op, self.tree), self.clean, 300)
        self.model.apply(op)
        self.count(ops=1)

    def write_script(self, name, lines):
        path = f"{self.scratch}/{name}"
        for i, x in enumerate(lines):
            self.made.add(name)
            self.line(f'echo "{x}" {">>" if i else ">"} {path}', self.clean)
        self.line(f"chmod +x {path}", self.clean)
        return path

    def jobs_done(self):
        """Waits until this shell has no background job left."""
        end = self.r.clock.now() + 600
        while not re.search(r"^no background jobs", self.line("jobs"), re.M):
            if self.r.clock.now() > end:
                raise Hard("session", f"{self.name}: background jobs still there after 600 s")
            self.r.clock.sleep(0.5)


class FileLane(ShellLane):
    """Lane 1: files, filters, scripts, background jobs and archives, from a user's shell."""

    lane = "files"
    BIG_TOTAL, BIG_ONE = 8 << 20, 3 << 20

    def step(self):
        what = self.rng.choices((self.basic, self.grow, self.filters, self.script, self.jobs,
                                 self.archive), (10, 3, 3, 1, 2, 3))[0]
        what()
        self.tidy()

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
            self.jobs_done()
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
            self.rng.choice([self.gzip, self.gunzip] + [getattr(self, n) for n in ("tar", "unzip")
                                                        if n in self.r.programs])()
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


class TypingLane(ShellLane):
    """Lane 3: a person's keys, into `edit`, `more` and `watch`, each timed until the screen shows
    what it did (src/edit/)."""

    lane = "typing"
    VERIFY_EVERY = 8

    def open(self):
        # No Ear: a full-screen program holds messages back, and keeps the last 16 (§9.3).
        self.session = Typist(self.r.connect(self.user, self.r.target.tty))

    def hang_up(self):
        if self.session:
            self.session.close(ours=not self.r.slot_lost)
            self.session = None
        super().hang_up()

    def step(self):
        self.rng.choices((self.edit, self.more, self.watch), (2 * ("edit" in self.r.programs), 1, "watch" in self.r.programs))[0]()

    def begin(self, line, done):
        self.r.going()
        said = self.session.start(line, done)
        self.log(f"$ {line} -> {'its screen' if said is None else repr(said[:160])}")
        if said is not None:
            if refusal(said):
                raise Refused(refusal(said), line, said)
            raise Unexpected(line, said)

    def key(self, program, key, done):
        self.r.clock.sleep(self.rng.uniform(0.08, 0.25))
        self.r.going()
        ms = self.session.key(key, done, f"{program}: the key {key!r}")
        if not self.over.is_set():
            self.phase.echo(program, ms)

    def edit(self):
        """A new file of a few lines, saved, and its contents checked."""
        name, screen = self.model.free_name(self.rng, "t", ".txt"), self.session.screen
        self.begin(f"edit {self.path(name)}", lambda: screen.shows(r"line 1/1 col 1 "))
        lines = [random_text(self.rng, 60) for _ in range(self.rng.randrange(1, 4))]
        top = 1

        def at(row, text):
            """The cursor after this text, which is all its row shows."""
            return lambda: (screen.row, screen.col, screen.text()) == (row, len(text) + 1, text)
        for i, line in enumerate(lines):
            if i:
                self.key("edit", "\r", at(top + i, ""))
            for n in range(1, len(line) + 1):
                self.key("edit", line[n - 1], at(top + i, line[:n]))
                if self.rng.random() < 0.05:        # a slip, taken back
                    self.key("edit", "#", at(top + i, line[:n] + "#"))
                    self.key("edit", "\x7f", at(top + i, line[:n]))
        data = "\n".join(lines).encode()
        self.key("edit, saving", "\x13", lambda: screen.shows(rf"^saved, {len(data)} bytes"))
        self.session.leave("\x11")
        self.model.files[name] = data
        self.sums({self.path(name): data}, "what edit saved")
        self.count(ops=1, typed=1)

    def more(self):
        """Down and up in a file of some hundred KB, by the line numbers the bottom row gives."""
        path, screen, where = f"{self.seeds}/text.txt", self.session.screen, r" lines (\d+)-\d+"

        def line():
            m = screen.shows(where)
            return int(m.group(1)) if m else 0
        # Its bottom row begins with a hint, and says the lines from the first key on.
        self.begin(f"more {path}", lambda: "q quits" in screen.text(Tty.ROWS) or line() == 1)
        for _ in range(self.rng.randrange(15, 30)):
            now = line() or 1
            key = self.rng.choice("jjk  b" if now > 2 * Tty.ROWS else "j ")
            self.key("more", key, {"j": lambda: line() == now + 1, "k": lambda: line() == now - 1,
                                   " ": lambda: line() > now, "b": lambda: 0 < line() < now}[key])
        self.session.leave("q")
        self.count(typed=1)

    def watch(self):
        """`watch mem`, and its interval made longer and shorter: the top row says it."""
        screen, tenths = self.session.screen, 20

        def every(n):
            return lambda: screen.text(1).startswith(f"Every {n // 10}.{n % 10} s: mem")
        self.begin("watch -n 2 mem", every(tenths))
        for _ in range(self.rng.randrange(6, 14)):
            up = tenths <= 10 or self.rng.random() < 0.5
            tenths += 5 if up else -5
            self.key("watch", "+" if up else "-", every(tenths))
            self.r.clock.sleep(self.rng.uniform(0.2, 1.0))
        self.session.leave("q")
        self.count(typed=1)


class Core1Lane(ShellLane):
    """Lane 4: Lua scripts, one at a time as the board has it (tools/board/torture.d/): in the
    foreground and with `lua -b`, one that fills its own memory limit, one stopped part way."""

    lane = "core1"
    VERIFY_EVERY = 10

    def step(self):
        token = self.r.core1
        if not token.take():
            if self.phase.level >= 3 and self.r.spins:      # §7: no tries past a limit below
                self.without_token()
            else:
                self.basic()
            return
        try:
            self.rng.choices((self.algebra, self.fill, self.follow, self.timers, self.stopped),
                             (3, 2, 2, 1, 2))[0]()
        finally:
            token.give()
        self.count(scripts=1)
        self.tidy()

    def lua(self, line, ok=None, timeout=300.0, allow=()):
        """A line that starts a script. A cron entry's script may have core 1 for a moment, or at
        level 3 another worker's try without the token: then once more, until it is free."""
        end = self.r.clock.now() + 120
        while True:
            self.r.core1.sent()
            try:
                return self.line(line, ok, timeout, allow)
            except Refused as e:
                if e.why != "core1" or not (self.r.cron_lua() or self.phase.level >= 3) or self.r.clock.now() > end:
                    raise
                self.phase.refused(self.lane, "core1", True)
                self.r.clock.sleep(2)

    def without_token(self):
        """A second script while another worker's surely runs: refused (§5.2)."""
        line, spins = "lua -e 'print(1)'", self.r.spins
        out = self.line(line, allow=("core1",))
        if refusal(out) == "core1":
            self.phase.refused(self.lane, "core1", True)
        elif spins and self.r.spins == spins:       # the same one, not stopped yet
            self.r.limit("a second script went through", self.name, f"{line}: {out.strip()[:100]!r}")

    def ended(self, script, limit):
        """Waits until core 1 runs this script no more; False if it still does after `limit` s."""
        end = self.r.clock.now() + limit
        while f"/{script}" in self.line("ps"):
            if self.r.clock.now() > end:
                return False
            self.r.clock.sleep(1)
        return True

    def algebra(self):
        n, rounds = self.rng.randrange(20, 60), self.rng.randrange(3, 10)
        self.lua(f"lua {self.seeds}/la.lua {n} {rounds}", lambda out: f"la ok {n} {rounds}" in out.splitlines())

    def fill(self):
        """"not enough memory" is what this one is for, once it has most of its limit. Sooner, it is
        the board that is short."""
        limit = 256 if self.r.psram else 64
        line = f"lua -m {limit}K {self.seeds}/fill.lua"
        out = self.lua(line, allow=("memory",))
        held = [int(x) for x in re.findall(r"^held (\d+)$", out, re.M)]
        if not re.search(r"^lua: not enough memory\s*\Z", out, re.M):
            raise Refused("memory", line, out) if refusal(out) else Unexpected(line, out)
        if not held or held[-1] < limit // 2:
            raise Refused("memory", line, f"with {held[-1] if held else 0} of its {limit} KB: {out[-100:]}")

    def append(self, text, path):
        """Adds a line to a file a script may be looking at just then, which refuses the write."""
        line = f'echo "{text}" >> {path}'
        for _ in range(10):
            if "in use by another command" not in self.line(line, lambda out: "in use" in out or self.clean(out)):
                return
            self.r.clock.sleep(0.2)
        raise Unexpected(line, "in use ten times")

    def follow(self):
        """A file read by a script in the background while this shell appends to it."""
        source, result, last = f"{self.scratch}/in.txt", f"{self.scratch}/out.txt", f"end-{self.rng.randrange(10 ** 6)}"
        self.made.update(("in.txt", "out.txt"))
        lines = [random_text(self.rng) for _ in range(self.rng.randrange(8, 20))] + [last]
        self.line(f'echo "{lines[0]}" > {source}', self.clean)
        self.lua(f"lua -b {self.seeds}/follow.lua {source} {result} {last}",
                 lambda out: "runs in the background" in out)
        for x in lines[1:]:
            self.append(x, source)
        if not self.ended("follow.lua", 170):
            self.r.limit("a script didn't end in time", self.name, "follow.lua")
            self.stop("follow.lua")
        line, data = f"cat {result}", "".join(x + "\n" for x in lines).encode()
        out = self.line(line)
        if not re.match(r"[0-9a-f]{64} \d+\s*$", out):
            raise Unexpected(line, out)
        self.match([] if out.split() == [hashlib.sha256(data).hexdigest(), str(len(data))] else
                   [f"a script read other than the {len(data)} bytes appended: {out.strip()}"], "io.open")

    def timers(self):
        n = self.rng.randrange(10, 40)
        self.lua(f"lua {self.seeds}/timers.lua {n}", lambda out: f"ticks {n}" in out.splitlines())

    def stop(self, script):
        m = re.search(rf"^ *(\d+)  .*/{re.escape(script)}(?: |$)", self.line("ps"), re.M)
        if not m:
            raise Unexpected("ps", f"{script} isn't listed")
        self.line(f"kill {m[1]}", lambda out: re.search(rf"^stopping {m[1]} \S*/{re.escape(script)}(?: |$)", out, re.M))
        if not self.ended(script, 30):
            self.r.limit("`kill` didn't end a script in 30 s", self.name, script)

    def stopped(self):
        self.lua(f"lua -b {self.seeds}/spin.lua", lambda out: "runs in the background" in out)
        self.line("ps", lambda out: re.search(
            rf"^ *\d+  {self.user} +- +runs .*/spin\.lua$", out, re.M))
        self.r.spins = self.r.next_word("spin")     # surely on core 1, until it is asked to stop
        self.r.clock.sleep(self.rng.uniform(1, 5))
        self.r.spins = None
        self.stop("spin.lua")


class Entry:
    """A cron entry of ours: its line, and the file and the line that each run of it adds."""

    def __init__(self, kind, what, path, adds, at):
        self.kind, self.what, self.path, self.adds, self.at = kind, what, path, adds, at
        self.runs, self.told, self.turned_away = 0, None, 0


class CronLane(ShellLane):
    """Lane 8: entries that run every minute (a line, a script, a Lua script), some taken out and
    others put in, and `wall` to the other sessions."""

    lane = "cron"
    VERIFY_EVERY = 6
    KINDS = ("line", "script", "lua")
    LOG = "/home/{}/cron.log"

    def __init__(self, *args):
        super().__init__(*args)
        self.entries, self.n, self.places, self.told = {}, 0, 0, []

    def cron(self, line="cron"):
        """A `cron` line. Its listing may hold any refusal's words, as a note on an entry's last run."""
        return self.line(line, allow=ANY_REFUSAL)

    def fresh(self):
        self.drop_entries()
        super().fresh()
        free = self.r.cron[self.user]
        self.places = free.take(free.size if self.phase.level >= 3 else len(self.KINDS))
        for i in range(self.places):
            self.add(self.KINDS[i % len(self.KINDS)])

    def add(self, kind):
        self.n += 1
        name = f"{kind}{self.n}"
        path = f"{self.scratch}/{name}.txt"
        if kind == "line":
            what, adds = f"echo {name} >> {path}", name
        elif kind == "script":
            text = f"{self.seeds}/text.txt"
            what = "sh " + self.write_script(f"{name}.sh", [f"sha256sum {text} >> {path}"])
            adds = f"{hashlib.sha256(self.r.seed_text).hexdigest()}  {text}"
        else:
            script = f"{self.scratch}/{name}.lua"
            self.made.add(f"{name}.lua")
            self.line(f"cp {self.seeds}/tick.lua {script}", self.clean)
            self.line(f"chmod +x {script}", self.clean)
            what, path, adds = f"lua {script}", f"{script}.txt", "tick"
        self.made.add(os.path.basename(path))
        line = f"cron add every 1m limit=2 -- '{what}'"
        self.r.cron_sent(self.user, what)
        out = self.line(line)
        m = re.search(r"^cron: entry (\d+) added: next run ", out, re.M)
        if not m:
            self.r.cron_sent(self.user, what, answered=True)
            if CRON_FULL_RE.search(out):            # others have added some since the start
                self.phase.refused(self.lane, "cron", True)
                self.r.note("cron's table filled up with entries that aren't the run's")
                return
            raise Unexpected(line, out)
        self.entries[int(m.group(1))] = Entry(kind, what, path, adds, self.r.clock.now())
        self.r.cron_added(self.user, int(m.group(1)), what)

    def delete(self, numbers):
        """Entries of ours gone, and the task that runs with them, which may still write."""
        self.r.cron_delete(self.user, numbers, self.cron)
        for n in numbers:
            self.entries.pop(n, None)
        end = self.r.clock.now() + 150              # an entry's limit=2, and a little
        while not re.search(r"^running: nothing$", self.cron("cron status"), re.M):
            if self.r.clock.now() > end:            # another's task, then
                return
            self.r.clock.sleep(1)

    def drop_entries(self):
        if self.entries:
            self.delete(list(self.entries))
        if self.places:
            self.r.cron[self.user].give(self.places)
            self.places = 0

    def leave(self):
        self.heard()
        self.drop_entries()
        super().leave()

    def step(self):
        level3 = self.phase.level >= 3
        self.rng.choices((self.wall, self.look, self.swap, self.one_more), (3, 2, 2, level3))[0]()
        self.heard()
        end = self.r.clock.now() + self.rng.uniform(3, 8)
        while self.r.clock.now() < end and not self.over.is_set() and not self.r.stopping():
            self.r.clock.sleep(0.5)

    def swap(self):
        if not self.entries:
            return
        self.look()                                 # its last runs are counted first
        self.verify_entries()
        n = self.rng.choice(sorted(self.entries))
        e = self.entries[n]
        self.delete([n])
        stem = os.path.basename(e.path).split(".")[0]
        for name in sorted(x for x in self.made if x.split(".")[0] == stem):
            self.line(f"rm {self.scratch}/{name}")  # an entry that never ran has written nothing
            self.made.discard(name)
        self.add(self.rng.choice(self.KINDS))
        self.count(ops=1)

    def one_more(self):
        """An entry past the user's share, when this worker holds all of it."""
        if self.places < self.r.cron[self.user].size:
            return
        line = f"cron add every 1m limit=2 -- 'echo more >> {self.scratch}/more.txt'"
        out = self.line(line)
        m = re.search(r"^cron: entry (\d+) added", out, re.M)
        if m:
            self.r.cron_added(self.user, int(m.group(1)), line.split("'")[1])
            self.r.limit("a cron entry past the user's share went through", self.name, out.strip()[:100])
            self.delete([int(m.group(1))])
            self.line(f"rm {self.scratch}/more.txt")
        elif CRON_FULL_RE.search(out):
            self.phase.refused(self.lane, "cron", True)
        else:
            raise Unexpected(line, out)

    def look(self):
        """`cron`'s own word on each entry's last run."""
        line = "cron"
        out = self.cron()
        for n, e in self.entries.items():
            m = re.search(rf"^{n} .* on {re.escape(e.what)}\n    (?:running now; )?next: [^;\n]*(?:; last: (.*), "
                          r"(ok|failed|stopped|refused) after .*)?$", out, re.M)
            if not m:
                raise Unexpected(line, f"entry {n}, {e.what!r}: {out}")
            if m.group(1) == e.told or m.group(2) in (None, "ok"):
                continue
            e.told = m.group(1)
            why = self.why_refused(n) if m.group(2) == "refused" else ""
            e.turned_away += m.group(2) == "refused"    # recorded here: "never ran" would say it again
            if e.kind == "lua" and "a script is already running" in why:
                self.phase.refused(self.lane, "core1", True)
            else:
                self.r.limit(f"a cron entry's run {m.group(2)}", self.name,
                             f"{e.what}: {m.group(0)[-120:]} {why}".rstrip())

    def why_refused(self, n):
        """What the user's cron.log says of the last run of entry n that was refused."""
        said = self.line(f"tail 40 {self.LOG.format(self.user)}", allow=ANY_REFUSAL)
        return (re.findall(rf"cron {n}: refused: (.*)$", said, re.M) or ["no reason in cron.log"])[-1]

    def verify(self):
        super().verify()
        self.look()
        self.verify_entries()

    def verify_entries(self):
        """Each entry's file has its line once for each run, whole, and no more runs than minutes."""
        for n, e in list(self.entries.items()):
            line = f"cat {e.path}"
            in_use = tries = 0
            while True:
                out = self.line(line)
                if IN_USE in out:                   # a run has it open: nothing to read yet
                    in_use += 1
                    if in_use == 20:
                        break
                else:
                    lines = [] if re.search(r"no such|not found", out, re.I) else out.splitlines()
                    wrong = [x for x in lines if x != e.adds]
                    tries += 1
                    if not wrong or tries == 2:
                        break
                self.r.clock.sleep(3)               # or caught in the middle of a run, once
            if in_use == 20:
                self.r.note(f"{e.path} was in use for a minute: not looked at then")
                continue
            self.match([f"{e.path}: {x[:80]!r}" for x in wrong], "what cron's runs wrote")
            minutes = (self.r.clock.now() - e.at) / 60
            if len(lines) > minutes + 2:
                self.r.limit("a cron entry ran more than once a minute", self.name, f"{e.what}: {len(lines)} in {minutes:.1f}")
            if not lines and minutes > 4 and not e.turned_away and self.r.cron_on:
                status = self.cron("cron status")
                if "waiting for its turn" not in status:
                    self.r.limit("a cron entry never ran", self.name, f"{e.what}: {minutes:.0f} minutes; {status[:200]}")
            self.count(cron_runs=len(lines) - e.runs)
            e.runs = len(lines)

    def wall(self):
        """A message to every other shell. The harness's own at a prompt must show it."""
        text = self.r.next_word("wall")
        ears = self.r.all_ears(self.name)
        line = f"wall {text}"
        out = self.line(line)
        if re.search(r"unknown command", out, re.I):
            self.r.note("this image has no `wall`")
            return
        if not re.search(r"^sent to \d+ shells?$", out, re.M):
            raise Unexpected(line, out)
        self.told.append((text, self.r.clock.now(), ears))
        self.count(walls=1)

    def heard(self):
        """Whether each message was shown at each prompt that has answered a line sent well after."""
        for text, at, ears in list(self.told):
            for name, ear in list(ears.items()):
                if text in ear.seen:
                    self.count(shown=1)
                elif ear.asked > at + 10:
                    self.r.limit("a wall message wasn't shown", name, f"{text} from {self.name}; {ear.missed} missed")
                elif not ear.closed:
                    continue
                del ears[name]
            if not ears:
                self.told.remove((text, at, ears))


class DetachLane(ShellLane):
    """Shells left with their jobs running, the connection dropped, and taken up again (§5.1). For
    level 3 (§7): no level that can be chosen has it yet."""

    lane = "detached"
    VERIFY_EVERY = 8

    def step(self):
        if not self.r.detached.take(1):
            self.basic()
            return
        try:
            self.leave_and_return()
        finally:
            self.r.detached.give(1)
        self.tidy()
        self.count(detached=1, ops=1)

    def leave_and_return(self):
        r, text = self.r, f"{self.seeds}/text.txt"
        got = r.jobs.take(r.jobs_shell, least=1)
        try:
            names = []
            for i in range(got):
                self.made.add(f"o{i}.txt")
                few, many = 6, self.rng.randrange(6, 12)    # long enough to be running at the return
                some = self.write_script(f"some{i}.sh", [f"sha256sum {text} >> {self.scratch}/o{i}.txt"] * few)
                script, rounds = self.write_script(f"long{i}.sh", [f"sh {some}"] * many), few * many
                self.line(f"sh {script} &", lambda out: re.search(r"^\[\d+\] ", out, re.M))
                names.append((f"o{i}.txt", rounds))
            r.deaf(self.name)
            self.session.drop()
            self.session = None
            r.clock.sleep(self.rng.uniform(1, 6))
            self.open()
            label = self.own()
            if not label:
                r.limit("a detached shell with jobs is gone", self.name, script)
                self.recover()
                return
            r.going()
            out = r.hear(self.name, self.session, self.session.attach(label), r.clock.now())
            self.log(f"$ attach {label} -> {out.strip()[:160]!r}")
            if not re.search(rf"^attached to {label} \(detached \S+ ago\)$", out, re.M):
                raise Unexpected(f"attach {label}", out)
            self.jobs_done()
        finally:
            r.jobs.give(got)
        want = f"{hashlib.sha256(r.seed_text).hexdigest()}  {text}"
        for name, rounds in names:
            lines = self.line(f"cat {self.scratch}/{name}").splitlines()
            self.match([] if lines == [want] * rounds else
                       [f"{name}: {len(lines)} lines, not the same one {rounds} times"], "a detached shell's jobs")

    def own(self):
        """The label of the shell this worker left: several may be the user's, and each shows the
        line it was given last. The board may take a moment to see the client gone."""
        for n in range(8):
            for m in re.finditer(r"^(d\d+) +(.*?) +\d\S* ago, ", self.line("attach"), re.M):
                if f"{self.scratch}/" in m.group(2):
                    return m.group(1)
            self.r.clock.sleep(1 + n)
        return None


LANES = {"files": FileLane, "sftp": SftpLane, "typing": TypingLane, "core1": Core1Lane, "cron": CronLane,
         "detached": DetachLane}
LEVEL3 = ("detached",)                          # lanes of level 3 alone (§7)
ANY_REFUSAL = ("busy", "core1", "memory", "full", "jobs")
IN_USE = "in use by another command"            # src/fs/fs.c, FS_BUSY
CRON_FULL_RE = re.compile(r"^cron: (?:you have (\d+) entries, the most a user has|the table is full)", re.M)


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
        self.r.listen("monitor")
        if not boardio.is_root_prompt(self.sh.last_prompt):
            raise CouldntRun("the root login's prompt isn't a root shell's")

    def ask(self, line, timeout=90.0):
        with self.lock:
            began = self.r.clock.now()
            out = self.r.hear("monitor", self.sh, self.sh.run(line, timeout=timeout), began)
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

    def polls(self):
        """Where the longest pass since the last such reading went: a test image's `load polls`,
        None on a release image. Printing it is a long pass of its own, so the count starts again."""
        p = parse_polls(self.ask("load polls")) if self.r.polls else None
        if p:
            self.ask("load polls reset")
        return p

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

@functools.lru_cache
def seed_files(seed):
    """What the lanes read: (text, data, an archive's {name: contents})."""
    rng = random.Random(f"{seed}:seeds")
    text, size = [], 0
    while size < 200 << 10:
        text.append(random_text(rng) + "\n")
        size += len(text[-1])
    text = "".join(text).encode()
    data = rng.randbytes(150 << 10)
    return text, data, {"one.txt": text[:60000], "two.bin": rng.randbytes(40000), "three.txt": b"three\n"}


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
        self.big, self.core1 = Token(self.clock, "large job"), Token(self.clock, "core 1")
        self.detached = Pool(0)
        self.cron = {u: Pool(0) for u in self.users}
        self.cron_ours, self.cron_on, self.cron_lua_at = {}, False, float("-inf")
        self.cron_asked, self.quieted = set(), False
        self.spins = None                   # names a script that surely has core 1 now
        self.polls = False                  # a test image, with `load polls`
        self.ears, self.words = {}, 0
        self.phases, self.phase, self.first_pause = [], None, {}
        self.failures, self.seen, self.warnings, self.notes, self.limits = [], set(), [], [], []
        self.image = self.kind = "?"
        self.psram = False
        self.sessions = self.jobs_shell = self.filters = 1
        self.sftp_places = None             # places of SFTP's own that users may hold, beside sessions
        self.jobs = Pool(1)
        self.scripts = {}
        for n in sorted(os.listdir(SCRIPTS)):
            with open(os.path.join(SCRIPTS, n), "rb") as f:
                self.scripts[n] = f.read()
        self.big_kb = 1500 if args.quick else 4000
        self.began, self.t0 = time.strftime("%Y-%m-%d %H:%M %Z"), self.clock.now()
        self.seed_text, self.seed_data, self.seed_zip = seed_files(self.seed)
        self.programs = set()                   # of tar, unzip, edit and watch, those on the card: prepare()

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

    # messages between the sessions
    def listen(self, name):
        """The session of this name is at a prompt from here on."""
        with self.lock:
            self.ears[name] = Ear()

    def deaf(self, name):
        with self.lock:
            ear = self.ears.pop(name, None)
        if ear:
            ear.closed = True

    def hear(self, name, sh, out, began):
        """A line's answer without the messages from other sessions, which are noted. began: when
        the line was sent."""
        before, sh.between = getattr(sh, "between", ""), ""
        with self.lock:
            ear = self.ears.get(name)
        if ear:
            for text in (before, out):
                ear.seen.update(take_walls(text)[1])
                ear.missed += sum(int(m.group(1)) for m in MISSED_RE.finditer(text))
            ear.asked = began
        return MISSED_RE.sub("", take_walls(out)[0]).rstrip("\n")

    def all_ears(self, but):
        with self.lock:
            return {n: e for n, e in self.ears.items() if n != but}

    def next_word(self, kind):
        with self.lock:
            self.words += 1
            return f"torture-{kind}-{self.words}"

    # the cron entries of ours: only these are ever deleted
    def cron_sent(self, user, what, answered=False):
        """An entry that may be on the board: its line is sent, and its number not known yet."""
        with self.lock:
            (self.cron_asked.discard if answered else self.cron_asked.add)((user, what))

    def cron_added(self, user, n, what):
        with self.lock:
            self.cron_ours[(user, n)] = what
            self.cron_asked.discard((user, what))
        self.log("run", f"cron entry {n} of {user}: {what}")

    def cron_lua(self):
        """An entry of ours may have a script on core 1."""
        with self.lock:
            return any(w.startswith("lua ") for w in self.cron_ours.values()) or \
                self.clock.now() < self.cron_lua_at + 30

    def cron_delete(self, user, numbers, ask):
        """Deletes entries of ours by their number, each only while the list shows our line at it:
        a number is given out again. ask: a line in the user's shell, or in root's."""
        listing = ask("cron")
        for n in numbers:
            what = self.cron_ours.get((user, n))
            if what is None:
                continue
            if re.search(rf"^{n} .* (?:on|off) {re.escape(what)}$", listing, re.M):
                out = ask(f"cron del {n}")
                if not re.search(rf"^cron: entry {n} deleted", out, re.M):
                    raise Unexpected(f"cron del {n}", out)
            with self.lock:
                del self.cron_ours[(user, n)]
                if what.startswith("lua "):
                    self.cron_lua_at = self.clock.now()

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
            failed = e.kind not in ("all", "place")     # the board doesn't count those
            if e.kind == "all":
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
                # Programs from their packages: a Pico 2 W runs none, and the lanes then do without.
                self.programs = {n for n in ("tar", "unzip", "edit", "watch")
                                 if re.search(rf"^{n}: /\S+ \(native(?!, not)", sh.run(f"which {n}"), re.M)}
                if u == self.users[0] and len(self.programs) < 4:
                    self.note("without " + ", ".join(sorted({"tar", "unzip", "edit", "watch"} - self.programs)) + ": not on the card")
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
            for n, d in (("text.txt", self.seed_text), ("data.bin", self.seed_data), ("tree.zip", z.getvalue()),
                         *self.scripts.items()):
                with open(os.path.join(self.tmp, n), "wb") as f:
                    f.write(d)
                lines.append(f"put {self.tmp}/{n} {home}/seed/{n}")
            lines += [f"chmod 755 {home}/seed/{n}" for n in self.scripts]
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
        """§4.2: sessions of each kind opened until the board refuses one, then the jobs, the
        filters, the cron entries and the detached shells. The try past the users' share comes before the monitor logs in: root's session
        would make it one past them all."""
        held, files, share, own = [], [], None, False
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
                    own = e.kind == "place"         # the shells' places are used up, not SFTP's
            if not share:
                raise CouldntRun("no user could log in" if not held else
                                 f"no session limit found in {MOST_SESSIONS} logins")
            self.sessions = shells = share
            if own:                             # with a shell fewer: else the login itself is refused, as
                held.pop().close()              # the users' share of the sessions would be used up
                self.clock.sleep(2)
                share += self.find_sftp_places(files)
                u = self.users[len(held) % len(self.users)]
                held.append(self.connect(u, self.target.shell))
            self.monitor.open()
            there = [x for x in self.monitor.ask("who").splitlines()
                     if x.strip() and "console" not in x and "(detached" not in x]
            if len(there) > share + 1:
                raise CouldntRun("another login is on the board, so its limits can't be found: " + "; ".join(there))
            words = SHELL_KEPT_FOR_ROOT if own else KEPT_FOR_ROOT
            if words not in self.monitor.ask("dmesg"):
                self.limit("the user past the share was refused in other words", "limits",
                           f"the log hasn't {words!r}")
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
            if own:
                self.limits += [("... of them shells", shells), ("... of them SFTP", self.sftp_places)]
            for s in files:
                s.close()
            files = []
            self.find_jobs([(s, self.users[i % len(self.users)]) for i, s in enumerate(held)] +
                           [(self.monitor.sh, self.users[0])])
            self.find_filters(held[0])
            for i, u in enumerate(self.users[:len(held)]):
                self.find_cron(u, held[i])
            if max(self.a.level) >= 3:              # nothing below level 3 needs it, and it takes
                self.find_detached(held)            # every place other users' dropped shells have
        finally:
            for s in held + files:
                s.close()
        self.limits.append(("Web server, TLS", "not looked for yet (steps 2 and 3)"))
        self.clock.sleep(2)

    def find_sftp_places(self, files):
        """SFTP sessions opened, into `files`, until the board has no place for another one."""
        while len(files) < MOST_SESSIONS:
            self.stopped()
            self.check_slot()
            try:
                files.append(self.once(self.users[len(files) % len(self.users)], self.target.sftp))
            except LoginRefused as e:
                if e.kind != "place":
                    raise CouldntRun(f"looking for SFTP's limit: {e}") from None
                self.sftp_places = len(files)
                return len(files)
        raise CouldntRun(f"no SFTP limit found in {MOST_SESSIONS} logins")

    def cast(self, deck, workers, shift):
        """The lane of each worker in a shift. Every lane has a worker when there are enough; who does
        what changes each shift. Where SFTP has places of its own, its lane fills those and the
        others take turns in the shells'."""
        rest = [n for n in deck if n != "sftp"]
        if self.sftp_places is None or workers == 1 or not rest:
            return [deck[(shift * workers + i) % len(deck)] for i in range(workers)]
        files = min(self.sftp_places, workers - 1) if "sftp" in deck else 0
        shells = workers - files
        return ["sftp"] * files + [rest[(shift * shells + i) % len(rest)] for i in range(shells)]

    def mixes(self, deck, workers):
        """How many shifts until the first cast comes again."""
        first, n = sorted(self.cast(deck, workers, 0)), 1
        while sorted(self.cast(deck, workers, n)) != first:
            n += 1
        return n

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

    def find_cron(self, user, sh):
        """Entries added in the user's shell until one is refused, and deleted again. On a schedule
        that is due only at a midnight."""
        there = sh.run("cron")
        if not re.search(r"^cron: no entries|^\d+ .*\n    ", there, re.M):
            self.limits.append((f"cron entries of {user}", f"not looked for: {there.strip()[:80]!r}"))
            return
        old = re.findall(rf"^(\d+) .*{re.escape(home_path(user, '', TOP).rstrip('/'))}/", there, re.M)
        if old:
            raise CouldntRun(f"cron entries of an earlier run are still there: as {user}, look at `cron` and "
                             f"delete {', '.join(old)}")
        others = len(re.findall(r"^\d+ ", there, re.M))
        added, what = [], f"echo torture >> {home_path(user, 'cron.txt', TOP)}"
        try:
            while True:
                self.stopped()
                self.cron_sent(user, what)
                out = sh.run(f"cron add every 366d limit=2 -- '{what}'")
                m = re.search(r"^cron: entry (\d+) added: ", out, re.M)
                if not m:
                    self.cron_sent(user, what, answered=True)
                    break
                added.append(int(m.group(1)))
                self.cron_added(user, added[-1], what)
        finally:
            self.cron_delete(user, added, sh.run)
        if not CRON_FULL_RE.search(out):
            raise CouldntRun(f"looking for the cron limit: {out.strip()[:200]!r}")
        self.cron[user] = Pool(len(added))
        self.limits.append((f"cron entries of {user}", f"{len(added)}" + (
            f" more, beside {others} there already, left alone" if others else "")))
        status = sh.run("cron status")
        self.cron_on = bool(re.search(r"^cron: on$", status, re.M))
        if not self.cron_on:
            self.note(f"cron runs nothing: {status.splitlines()[0] if status else 'no answer'}")

    def attached(self):
        """([the sessions' lines], [the detached shells' lines]) of root's `who`."""
        lines = [x for x in self.monitor.ask("who").splitlines() if x.strip()]
        gone = [x for x in lines if "(detached" in x]
        return [x for x in lines if "console" not in x and x not in gone], gone

    def find_detached(self, held):
        """Shells dropped with a job running in each until the board keeps one no more (§4.2): one
        with nothing to do would give its place up. held: the users' shells, in their order; they
        are used up."""
        if self.attached()[1]:
            self.limits.append(("Detached shells", "not looked for: the board has some already"))
            return
        kept, full, dropped = 0, False, 0
        try:
            while not full and kept < MOST_DETACHED:
                self.stopped()
                self.check_slot()
                u = self.users[kept % len(self.users)]
                sh = held.pop(0) if held else self.connect(u, self.target.shell)
                out = sh.run(f"tail -f {home_path(u, MARK, TOP)} &")
                if not re.search(r"^\[\d+\] ", out, re.M):
                    sh.close()
                    raise CouldntRun(f"looking for the detached shells' limit: {out.strip()[:200]!r}")
                before = len(self.attached()[0])
                dropped += 1
                sh.drop()
                end = self.clock.now() + 60
                while True:
                    here, gone = self.attached()
                    if len(here) < before:
                        break
                    if self.clock.now() > end:
                        raise CouldntRun("the board didn't see a dropped connection in 60 s")
                    self.clock.sleep(1)
                full = len(gone) == kept
                kept = len(gone)
            if full:
                said = re.findall(r"sshd: session \d+ not detached \((.*?)\): ended", self.monitor.ask("dmesg"))
                if not said or said[-1] != "no room":
                    self.limit("a shell past the detached ones ended for another reason", "limits", str(said[-1:]))
            self.detached = Pool(kept)
            self.limits.append(("Detached shells", kept if full else f"at least {kept}"))
        finally:
            if dropped and not self.slot_lost and not self.frozen.is_set():
                self.end_detached()

    def end_detached(self):
        """Takes up each detached shell of ours and ends it: its job would go on for good."""
        for u in self.users:
            sh = self.connect(u, self.target.shell, saving=self.frozen.is_set())
            try:
                for _ in range(MOST_DETACHED):
                    m = re.search(r"^(d\d+) +tail -f \S*/torture/", sh.run("attach"), re.M)
                    if not m:
                        break
                    out = sh.attach(m.group(1))
                    if "attached to " not in out:
                        raise CouldntRun(f"attach {m.group(1)}: {out.strip()[:200]!r}")
                    for n in re.findall(r"^\[(\d+)\] ", sh.run("jobs"), re.M):
                        sh.run(f"kill %{n}")
            finally:
                sh.close()
        left = self.attached()[1]
        if left:
            raise CouldntRun("detached shells are left: " + "; ".join(left))

    # the phases
    def plan(self):
        """[(level, name, lanes, workers, seconds)] of what this run does."""
        a = self.a
        lanes = [n for n in LANES if n not in LEVEL3 and (not a.only or n in a.only)]
        one, two = (120, 600) if a.quick else (600, 3600)
        if a.minutes:
            one = two = a.minutes * 60
        phases = []
        if 1 in a.level:
            phases += [(1, f"{n} alone", [n], 1, one) for n in lanes]
        if 2 in a.level:
            n = self.sessions
            if self.sftp_places is not None and "sftp" in lanes:
                n = n + self.sftp_places if len(lanes) > 1 else self.sftp_places
            phases.append((2, "a worker in every session", lanes, n, two))
        return phases

    def run_phase(self, level, name, lanes, workers, seconds):
        phase = self.phase = Phase(level, name, workers)
        self.phases.append(phase)
        self.log("run", f"level {level}: {name}, {workers} workers, {seconds} s")
        every = 180 if self.a.quick else 1800
        shift_s = 300 if self.a.quick else 600
        deck = list(lanes)
        random.Random(f"{self.seed}:{level}:{name}").shuffle(deck)
        # More lanes than sessions: they take turns, the same mixes over and over. All of them come up
        # in a phase and the first once more, each with a pause, so that one mix has two to compare.
        mixes = self.mixes(deck, workers)
        if mixes > 1:
            shift_s = min(shift_s, seconds / (mixes + 1))
        end, shift = self.clock.now() + seconds, 0
        next_pause = self.clock.now() + min(60, seconds / 4)
        if self.polls:
            self.guard(lambda: self.monitor.ask("load polls reset"))
        ended = threading.Event()
        sampler = threading.Thread(target=self.sample_loop, args=(phase, ended), daemon=True)
        sampler.start()
        crew = []
        try:
            while self.clock.now() < end and not self.stopping():
                cast = self.cast(deck, workers, shift)
                if mixes > 1:
                    next_pause = self.clock.now() + min(60, shift_s / 2)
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
                end += max(0.0, self.clock.now() - over)    # every mix has its turn, however long that took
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
            polls = self.monitor.polls()
            if polls:
                worst = max(polls["sections"], key=polls["sections"].get, default="")
                s.update(polls=polls, longest_pass_ms=f"{polls['max_us'] / 1000:.1f}", longest_in=worst)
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
            self.polls = "counting from now" in self.monitor.ask("load polls reset")
            self.kind = "with PSRAM (Pico Plus 2 W)" if self.psram else "without PSRAM (Pico 2 W)"
            print("limits found: " + "; ".join(f"{k}: {v}" for k, v in self.limits), flush=True)
            for p in self.plan():
                self.stopped()
                self.run_phase(*p)
        try:
            self.guard(steps)
            if self.hard:
                self.monitor.save(os.path.join(self.out, "failure"), self.hard.check == "reset")
                self.quiet()
            else:
                self.cleanup()
        except KeyboardInterrupt:
            self.interrupted = True
            self.note("ended at once: nothing was cleaned up on the board")
        finally:
            self.close()
        for u, what in sorted(self.cron_asked):
            self.note(f"a cron entry of {u} may still be on the board, its answer never came: {what}")
        for (u, n), what in sorted(self.cron_ours.items()):
            self.note(f"cron entry {n} of {u} is still on the board: `cron del {n}` as {u} ends it, if `cron` "
                      f"shows it as: {what}")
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
        reason = (f"Stopped by a hard failure, {self.hard}. The run's files are still on the board; " +
                  ("nothing of it runs there." if self.quieted else "something of it may still run there (see the notes).") if self.hard else
                  f"No verdict on the board: {self.couldnt}" if self.couldnt else "")
        load = ", ".join(f"{x:.0f}" for x in os.getloadavg())
        return {"board": self.board, "verdict": verdict, "reason": reason, "image": self.image,
                "kind": self.kind, "seed": self.seed, "mode": "quick" if self.a.quick else "default",
                "users": self.users, "began": self.began, "minutes": (self.clock.now() - self.t0) / 60,
                "load": load, "limits": self.limits, "fail_total": self.fails.failed, "max_failed": self.a.max_failed,
                "fail_most": self.fails.most, "full": self.full, "failures": self.failures, "phases": self.phases,
                "warnings": self.warnings, "log_missed": self.monitor.logs.missed, "notes": self.notes}

    def cron_clear(self):
        """Every cron entry of ours gone, in root's session."""
        for u, what in list(self.cron_asked):   # the connection was lost before the answer
            listing = self.monitor.ask("cron")
            m = re.search(rf"^(\d+) .* user=\S+ .*{re.escape(what)}$", listing, re.M)
            if m:
                self.cron_added(u, int(m.group(1)), what)
            else:
                self.cron_sent(u, what, answered=True)
        for u, n in list(self.cron_ours):
            self.cron_delete(u, [n], self.monitor.ask)

    def quiet(self):
        """After a hard failure, once what the board says of it is saved: ends what would go on
        running there, since the next person's work is measured beside it. The files stay. Open
        programs their workers have ended before. A shell whose connection broke by itself can't be
        told from a person's: it is only noted."""
        self.last_slot = -1e9
        try:
            self.check_slot()
            if self.slot_lost or self.slot_silent or not self.monitor.sh:
                raise CouldntRun("the slot isn't surely ours, or root's session is gone")
            self.cron_clear()
            ours = "|".join(map(re.escape, self.users))
            for n in re.findall(rf"^ *(\d+)  .*  /home/(?:{ours})/{TOP}/", self.monitor.ask("ps"), re.M):
                self.monitor.ask(f"kill {n}")
            if any(re.search(rf"\b{u}\b", x) for u in self.users for x in self.attached()[1]):
                self.end_detached()
            self.quieted = True
        except (boardio.Error, OSError, Unexpected, CouldntRun, LoginRefused, Stopped, Hard) as e:
            self.note(f"after the failure, something of the run may still be running on the board: {e}")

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
            self.cron_clear()
            for u in self.users:
                home = home_path(u, "", TOP)
                self.monitor.ask(f"rm -r {home}", 600)
                there = self.monitor.ask(f"ls -A {home}")
                self.log("run", f"{home} after its removal: {there.strip()[:100]!r}")
                if not re.search(r"no such|not found", there, re.I):
                    self.note(f"{home} couldn't be removed: {there.strip()[:200]!r}")
        except (boardio.Error, OSError, Unexpected) as e:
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
    r.add_argument("--quick", action="store_true", help="about 25 minutes: a few at each level")
    r.add_argument("--level", type=int, action="append", choices=(1, 2), help="only this level "
                   "(repeatable; 3 and 4 aren't built yet)")
    r.add_argument("--only", type=lambda s: s.split(","), help="only these lanes: " + ",".join(
        n for n in LANES if n not in LEVEL3))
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
    known = [n for n in LANES if n not in LEVEL3]
    bad = [x for x in a.only or [] if x not in known]
    if bad:
        ap.error(f"no lane {', '.join(bad)}: {', '.join(known)}")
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
