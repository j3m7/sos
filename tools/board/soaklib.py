# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# What the long runs on a board share (tools/board/perm-soak.py and torture.py): a model of a
# user's tree on the host and the plans that change it, the readers of the board's answers, the
# logs, and shell and SFTP sessions by user name. Standard library only.

import collections
import csv
import hashlib
import os
import random
import re
import subprocess
import time

import boardio

# How each user's key is given to ssh. A name that isn't here uses ssh's default key.
KEYS = {"root": [], "jmartinez": [],
        "claude": ["-o", "IdentitiesOnly=yes", "-i", "~/.ssh/claude_sos"]}


class Stopped(Exception):
    """Ctrl-C was pressed: the run ends without a failure, and cleans up."""


class SoakFailure(Exception):
    """A check that failed: the soak stops here and leaves the board as it is."""

    def __init__(self, check, detail):
        super().__init__(f"{check}: {detail}")
        self.check, self.detail = check, detail


# --- the refusal classifier -------------------------------------------------------------------

DENIED_RE = re.compile(r"permission denied", re.I)
FULL_RE = re.compile(r"no space|card is full", re.I)
NOEXEC_RE = re.compile(r"not marked to run|permission denied", re.I)


# What a command that went through says (cp: "copied 69 bytes in 18 ms (3 KB/s)"; rm -r: "rm: /d: 1 directory, 0 files deleted"): not an error.
SUCCESS_RE = re.compile(r"^(?:copied \d+ bytes in .*|rm: .*: \d+ (?:directory|directories), \d+ files? deleted)$", re.M)


def classify_shell(out):
    """What a shell line came to, from its output: 'refused' ("permission denied"), 'full' (no
    space: "the card is full"), 'clean' (nothing printed: it went through) or 'other'. A read that
    works prints its file, so only 'refused' passes for a try that must be refused."""
    text = SUCCESS_RE.sub("", out).strip()
    if not text:
        return "clean"
    if DENIED_RE.search(text):
        return "refused"
    if FULL_RE.search(text):
        return "full"
    return "other"


def sftp_denied(stderr):
    """How many of sftp's error lines say "Permission denied" (sftp -b with `-` before each
    command goes on past a failure and prints one error line for each, on stderr)."""
    return sum(1 for line in stderr.splitlines() if DENIED_RE.search(line))


NOTFOUND_RE = re.compile(r"not found|no such file", re.I)


def sftp_strict_refused(stderr, n):
    """(True, "") when each of the n commands of a batch was refused: n "Permission denied" lines
    and no line that says anything else about a missing file. Nothing but those words counts."""
    lines = stderr.splitlines()
    denied = sum(1 for x in lines if DENIED_RE.search(x))
    hidden = [x for x in lines if NOTFOUND_RE.search(x) and not DENIED_RE.search(x)]
    if denied == n and not hidden:          # one line per refused command: no more, no less
        return True, ""
    return False, (f"{max(n - denied, len(hidden))} of {n} sftp commands were not refused with "
                   f"\"Permission denied\"; sftp said: {stderr.strip()[:400]!r}")


def sftp_stat_refused(stderr, paths):
    """(True, "") when each of the paths, each the one path of one command that starts with the
    client's stat (a `get`; an `ls` of a path below a private directory), drew an error line that
    names it and says "Permission denied" or "not found": the board answers a stat inside a
    directory its user may not enter "not found" (found on the first dry run), and nothing is
    read. A path with no line of its own went through, and one whose line says anything else
    isn't a refusal. The paths must differ, and the commands run in a batch of their own."""
    lines = stderr.splitlines()
    for path in paths:
        mine = [x for x in lines if path in x]
        if not mine:
            return False, f"no error for {path}: it went through; sftp said {stderr.strip()[:300]!r}"
        for x in mine:
            if not (DENIED_RE.search(x) or NOTFOUND_RE.search(x)):
                return False, f"{path}: {x.strip()[:200]!r} isn't a refusal"
    return True, ""


# --- the model of a user's tree ---------------------------------------------------------------

Op = collections.namedtuple("Op", "kind via a b data")
WORD_CHARS = "abcdefghijklmnopqrstuvwxyz0123456789"


class Model:
    """What a user's tree under /home/<user>/soak should hold: directories and files, by path
    relative to it. Plans are applied to it as they are made: a round that fails ends the run."""

    MAX_FILES, MAX_DIRS, MAX_DEPTH = 24, 8, 3

    def __init__(self):
        self.dirs = set()
        self.files = {}
        self.next_id = 1

    def name(self, prefix):
        n = f"{prefix}{self.next_id}"
        self.next_id += 1
        return n

    def all_dirs(self):
        return [""] + sorted(self.dirs)

    def children(self, d):
        """(dirs, files) directly in directory `d` ("" is the top), as names."""
        pre = d + "/" if d else ""
        dirs = sorted(x[len(pre):] for x in self.dirs if x.startswith(pre) and "/" not in x[len(pre):])
        files = sorted(x[len(pre):] for x in self.files if x.startswith(pre) and "/" not in x[len(pre):])
        return dirs, files

    def empty_dirs(self):
        return [d for d in sorted(self.dirs) if self.children(d) == ([], [])]

    def free_name(self, rng, prefix, ext=""):
        d = rng.choice(self.all_dirs())
        return (d + "/" if d else "") + self.name(prefix) + ext

    def apply(self, op):
        k = op.kind
        if k == "mkdir":
            self.dirs.add(op.a)
        elif k == "write":
            self.files[op.a] = op.data
        elif k == "append":
            self.files[op.a] += op.data
        elif k == "cp":
            self.files[op.b] = self.files[op.a]
        elif k == "mv":
            self.files[op.b] = self.files.pop(op.a)
        elif k == "rm":
            del self.files[op.a]
        elif k == "rmdir":
            self.dirs.remove(op.a)
        elif k == "rmr":
            pre = op.a + "/"
            self.dirs = {d for d in self.dirs if d != op.a and not d.startswith(pre)}
            self.files = {f: v for f, v in self.files.items() if not f.startswith(pre)}
        else:
            raise ValueError(k)


def random_text(rng, limit=100):
    """A line of lower-case words for `echo "..."`: no quote or space trouble, one space apart."""
    words = ["".join(rng.choice(WORD_CHARS) for _ in range(rng.randrange(1, 9)))
             for _ in range(rng.randrange(1, 14))]
    return " ".join(words)[:limit].rstrip()


SHELL_KINDS = ("mkdir", "write", "write", "append", "cp", "mv", "rm", "rmdir", "rmr")
SFTP_KINDS = ("mkdir", "write", "write", "mv", "rm", "rmdir")


def plan_one(rng, model, via):
    """One operation on `model`, by `via` ("shell" or "sftp"), fit to what the model holds."""
    for _ in range(8):
        kind = rng.choice(SHELL_KINDS if via == "shell" else SFTP_KINDS)
        files = sorted(model.files)
        if kind == "mkdir":
            parents = [d for d in model.all_dirs() if d.count("/") + (1 if d else 0) < model.MAX_DEPTH]
            if len(model.dirs) < model.MAX_DIRS and parents:
                p = rng.choice(parents)
                return Op("mkdir", via, (p + "/" if p else "") + model.name("d"), None, None)
        elif kind == "write":
            if files and (len(files) >= model.MAX_FILES or rng.random() < 0.3):
                target = rng.choice(files)
            elif len(files) < model.MAX_FILES:
                target = model.free_name(rng, "f", ".txt")
            else:
                continue
            if via == "shell":
                data = (random_text(rng) + "\n").encode()
            else:
                data = rng.randbytes(rng.randrange(0, 3000))
            return Op("write", via, target, None, data)
        elif kind == "append" and files:
            return Op("append", via, rng.choice(files), None, (random_text(rng) + "\n").encode())
        elif kind == "cp" and files and len(files) < model.MAX_FILES:
            return Op("cp", via, rng.choice(files), model.free_name(rng, "c", ".txt"), None)
        elif kind == "mv" and files:
            return Op("mv", via, rng.choice(files), model.free_name(rng, "m", ".txt"), None)
        elif kind == "rm" and files:
            return Op("rm", via, rng.choice(files), None, None)
        elif kind == "rmdir" and model.empty_dirs():
            return Op("rmdir", via, rng.choice(model.empty_dirs()), None, None)
        elif kind == "rmr" and model.dirs:
            return Op("rmr", via, rng.choice(sorted(model.dirs)), None, None)
    return Op("write", via, model.free_name(rng, "f", ".txt"),
              None, (random_text(rng) + "\n").encode() if via == "shell" else b"x")


def plan_ops(rng, model, n):
    """n operations, each applied to `model` as it is planned. The same rng state and model give
    the same list: a seed makes a run."""
    ops = []
    for _ in range(n):
        op = plan_one(rng, model, rng.choice(("shell", "sftp")))
        model.apply(op)
        ops.append(op)
    return ops


def round_rng(seed, rnd, user):
    return random.Random(f"{seed}:{rnd}:{user}")


def home_path(user, rel="", tree="soak"):
    """A path in a tree the scripts keep in a user's home: /home/<user>/<tree>/<rel>."""
    base = f"/home/{user}/{tree}"
    return base + "/" + rel if rel else base


def shell_line(user, op, tree="soak"):
    p = lambda rel: home_path(user, rel, tree)       # noqa: E731
    k = op.kind
    if k == "mkdir":
        return f"mkdir {p(op.a)}"
    if k in ("write", "append"):
        return f'echo "{op.data.decode().rstrip(chr(10))}" {">" if k == "write" else ">>"} {p(op.a)}'
    if k == "cp":
        return f"cp {p(op.a)} {p(op.b)}"
    if k == "mv":
        return f"mv {p(op.a)} {p(op.b)}"
    if k in ("rm", "rmdir"):
        return f"rm {p(op.a)}"
    if k == "rmr":
        return f"rm -r {p(op.a)}"
    raise ValueError(k)


def sftp_line(user, op, local, tree="soak"):
    """The sftp batch line for `op` (local: the file `put` sends)."""
    p = lambda rel: home_path(user, rel, tree)       # noqa: E731
    k = op.kind
    return {"mkdir": f"mkdir {p(op.a)}", "write": f"put {local} {p(op.a)}",
            "mv": f"rename {p(op.a)} {p(op.b)}", "rm": f"rm {p(op.a)}",
            "rmdir": f"rmdir {p(op.a)}"}[k]


# --- reading the board's answers --------------------------------------------------------------

# "-rw-r--r-- alice alice 120 Dec 19 10:02 UTC notes", or the year in place of the time.
LS_RE = re.compile(r"^([-d][-rwxt]{9}) +(\S+) +\S+ +(\d+) [A-Z][a-z]{2} [ \d]\d (?:\d\d:\d\d| \d{4}) \S+ +(.+?)\s*$")


def parse_ls_l(out):
    """`ls -l` of a directory as {name: (is_dir, mode, owner, size)}; lines that aren't entries
    are ignored. Returns (entries, unparsed lines)."""
    entries, rest = {}, []
    for line in out.splitlines():
        if not line.strip():
            continue
        m = LS_RE.match(line.strip())
        if not m:
            rest.append(line)
            continue
        entries[m.group(4)] = (m.group(1)[0] == "d", m.group(1), m.group(2), int(m.group(3)))
    return entries, rest


def check_listing(model, user, listings, ignore=()):
    """Problems (a list of text) between the model and the board's `ls -l` per directory
    (listings: {relative dir: output}); names in `ignore` may be in the top directory."""
    problems = []
    for d in model.all_dirs():
        if d not in listings:
            problems.append(f"{d or '.'}: not listed")
            continue
        entries, rest = parse_ls_l(listings[d])
        for line in rest:
            problems.append(f"{d or '.'}: unreadable ls line {line!r}")
        dirs, files = model.children(d)
        want = {n: True for n in dirs} | {n: False for n in files}
        got = {n: v for n, v in entries.items() if n not in (".", "..") and not (d == "" and n in ignore)}
        for n in sorted(set(want) - set(got)):
            problems.append(f"{d + '/' if d else ''}{n}: missing on the board")
        for n in sorted(set(got) - set(want)):
            problems.append(f"{d + '/' if d else ''}{n}: on the board, not in the model")
        for n in sorted(set(want) & set(got)):
            isdir, _, owner, size = got[n]
            full = (d + "/" if d else "") + n
            if isdir != want[n]:
                problems.append(f"{full}: directory/file mismatch")
            if owner != user:
                problems.append(f"{full}: owner {owner}, not {user}")
            if not isdir and size != len(model.files[full]):
                problems.append(f"{full}: {size} bytes, the model has {len(model.files[full])}")
    return problems


def sum_lines(model, user, tree="soak"):
    """The `sha256sum` lines for the model's files: each with at most 4 paths (a line has a limit)."""
    paths = [home_path(user, f, tree) for f in sorted(model.files)]
    return ["sha256sum " + " ".join(paths[i:i + 4]) for i in range(0, len(paths), 4)]


def check_sums(model, user, out, tree="soak"):
    """Problems between the model's sha256 sums and `sha256sum`'s output."""
    got = {}
    problems = []
    for line in out.splitlines():
        m = re.match(r"^([0-9a-f]{64})  (.+)$", line.strip())
        if m:
            got[m.group(2)] = m.group(1)
        elif line.strip():
            problems.append(f"sha256sum said {line.strip()[:120]!r}")
    for f, data in sorted(model.files.items()):
        p = home_path(user, f, tree)
        if p not in got:
            problems.append(f"{f}: no sum")
        elif got[p] != hashlib.sha256(data).hexdigest():
            problems.append(f"{f}: sum differs")
    return problems


def parse_uptime(out):
    """Seconds since boot from `uptime` ("up 0d 01:02:03 (last reset: ...)"), or None."""
    m = re.search(r"^up (\d+)d (\d\d):(\d\d):(\d\d)", out, re.M)
    if not m:
        return None
    d, h, mi, s = map(int, m.groups())
    return ((d * 24 + h) * 60 + mi) * 60 + s


def parse_health(out):
    """`health`'s rows as {check: status}."""
    return {m.group(1): m.group(2) for m in
            re.finditer(r"^(\S+)\s+(PASS|WARN|FAIL|SKIP|INFO)\b", out, re.M)}


def parse_health_details(out):
    """`health`'s rows as {check: the text after the status} (the first line of it)."""
    return {m.group(1): m.group(3).strip() for m in
            re.finditer(r"^(\S+)\s+(PASS|WARN|FAIL|SKIP|INFO)\b(.*)$", out, re.M)}


# The card check's warnings about the TLS roots file (src/core/statecheck.c): about the board's
# configuration against the card that is in, not about the card's health.
ROOTS_WARN_RE = re.compile(r"roots\.pem changed since approval|approved roots\.pem missing|"
                           r"roots\.pem over 64 KB|roots\.pem unreadable")


def health_baseline(rows, details):
    """The rows to compare later ones with: a card WARN about the TLS roots is NOTE there, not WARN,
    so a fault of the card itself still counts as new after it (health_problems())."""
    if rows.get("card") == "WARN" and ROOTS_WARN_RE.search(details.get("card", "")):
        return {**rows, "card": "NOTE"}
    return rows


def health_problems(base_rows, rows, details=None, notes=None):
    """FAIL rows, and WARN rows that weren't WARN in the baseline (health_baseline()). A
    card WARN about the TLS roots (ROOTS_WARN_RE in its `details`) isn't one: it is appended to `notes` instead."""
    bad = [f"{n} FAIL" for n, s in sorted(rows.items()) if s == "FAIL"]
    for n, s in sorted(rows.items()):
        if s != "WARN" or base_rows.get(n) == "WARN":
            continue
        if n == "card" and ROOTS_WARN_RE.search((details or {}).get(n, "")):
            if notes is not None:
                notes.append(f"card WARN {details[n]}")
            continue
        bad.append(f"{n} WARN")
    return bad


SD_ERR_RE = re.compile(r"errors: since init (\d+) failed, (\d+) retried, (\d+) timeouts; "
                       r"since boot (\d+) failed, (\d+) retried, (\d+) timeouts")


def parse_sd_errors(out):
    """A mounted card's error counters since boot from `sd info`: (failed, retried, timeouts), or None.

    `sd info` gives them for a card that isn't mounted, or that a card job has, too: None then, as its
    callers take that for a card they can't use. Only a mounted one's volume line has its free space (a refused
    one's says "not used")."""
    m = SD_ERR_RE.search(out) if re.search(r"^volume: .* MB free", out, re.M) else None
    return tuple(int(x) for x in m.groups()[3:]) if m else None


def sd_free_mb(out):
    m = re.search(r"(\d+) MB free", out)
    return int(m.group(1)) if m else None


def sd_grew(base, now):
    """Which counters of (failed, retried, timeouts) grew over the baseline."""
    names = ("failed", "retried", "timeouts")
    return [f"{n} {b} -> {a}" for n, b, a in zip(names, base, now) if a > b]


DMESG_RE = re.compile(r"^\[ *(\d+)\.(\d+)\] (warning|error): (.*)$", re.M)


def new_log_problems(out, last_ts, allow=()):
    """Warnings and errors in dmesg's text stamped after `last_ts` (seconds, a float) that none
    of the `allow` patterns match: (list of lines, the newest stamp seen of any of them)."""
    bad, newest = [], last_ts
    for m in DMESG_RE.finditer(out):
        ts = float(f"{m.group(1)}.{m.group(2)}")
        if ts <= last_ts:
            continue
        newest = max(newest, ts)
        line = m.group(0)
        if not any(re.search(a, line) for a in allow):
            bad.append(line)
    return bad, newest


# --- the CSV and the log ----------------------------------------------------------------------

class CsvLog:
    """Rows of `columns`, written and flushed at once; the header only on a new file."""

    def __init__(self, path, columns):
        self.columns = list(columns)
        new = not os.path.exists(path) or os.path.getsize(path) == 0
        self.f = open(path, "a", newline="")
        self.w = csv.writer(self.f)
        if new:
            self.w.writerow(self.columns)
            self.f.flush()

    def row(self, values):
        self.w.writerow([values.get(c, "") for c in self.columns])
        self.f.flush()

    def close(self):
        self.f.close()


class Log:
    """soak.log, rolled to soak.log.1 (replacing the one before) past `limit` bytes."""

    def __init__(self, path, echo=False, limit=50 << 20):
        self.path, self.limit = path, limit
        self.f = open(path, "a")
        self.size = os.path.getsize(path)
        self.echo = echo

    def __call__(self, text):
        line = f"{time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime())} {text}"
        if self.size + len(line) + 1 > self.limit:
            self.f.close()
            os.replace(self.path, self.path + ".1")
            self.f = open(self.path, "a")
            self.size = 0
        self.f.write(line + "\n")
        self.size += len(line.encode()) + 1
        self.f.flush()
        if self.echo:
            print("  " + line, flush=True)


# --- the board ---------------------------------------------------------------------------------

class Board:
    """Shell sessions (`ssh -T`, one login for each use) and SFTP batches, as a name."""

    def __init__(self, host, log, tmp, stopping=lambda: False):
        self.host, self.log, self.tmp = host, log, tmp
        self.stopping = stopping            # whether Ctrl-C was pressed
        self.counts = collections.Counter()

    def extra(self, user):
        return [os.path.expanduser(x) for x in KEYS[user]]

    def shell(self, user):
        # A session of its own, so that Ctrl-C reaches this script and not the connection.
        s = boardio.Ssh(self.host, user, self.extra(user), new_session=True)
        try:
            s.login()
        except BaseException:
            s.close()                       # a refused or timed out login leaves no ssh behind
            raise
        self.counts["logins"] += 1
        return Shell(s, user, self.log)

    def sftp(self, user, lines, timeout=600):
        """Runs batch `lines` (each with `-` before it by the caller when it may fail); returns
        (returncode, stderr)."""
        batch = os.path.join(self.tmp, "batch")
        with open(batch, "w") as f:
            f.write("\n".join(lines) + "\n")
        self.log(f"sftp {user}: " + " | ".join(lines))
        p = subprocess.run(["sftp", "-q", "-o", "BatchMode=yes", *self.extra(user), "-b", batch,
                            f"{user}@{self.host}"], capture_output=True, text=True, timeout=timeout,
                           start_new_session=True)
        self.counts["sftp"] += 1
        if p.returncode != 0 and self.stopping():
            raise Stopped()
        if p.stderr.strip():
            self.log(f"sftp {user} stderr: {p.stderr.strip()[:600]}")
        return p.returncode, p.stderr


class Shell:
    def __init__(self, ssh, user, log):
        self.ssh, self.user, self.log = ssh, user, log

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.ssh.close()

    def run(self, line, timeout=30.0):
        out = self.ssh.run(line, timeout=timeout)
        self.log(f"{self.user}$ {line} -> {out.strip()[:200]!r}")
        return out

    def expect_clean(self, line, timeout=30.0):
        out = self.run(line, timeout)
        if classify_shell(out) != "clean":
            raise SoakFailure("shell op", f"{self.user}: {line!r} printed {out.strip()[:300]!r}")
        return out


def check_sums_part(model, user, out, line, tree="soak"):
    """check_sums() for the files one `sha256sum` line named."""
    names = [p for p in line.split()[1:]]
    sub = Model()
    sub.files = {p[len(home_path(user, "", tree)) + 1:]: model.files[p[len(home_path(user, "", tree)) + 1:]] for p in names}
    return check_sums(sub, user, out, tree)
