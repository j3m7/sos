# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# What tools/board/bench.py and its modules (tools/board/bench.d/) share: the clock (a line sent
# to its prompt back), an SFTP session timed between markers, the test data, the record of a
# run, and the comparison and report made from two such records. Python standard library only.

import glob
import hashlib
import importlib.util
import io
import os
import random
import re
import select
import statistics
import subprocess
import sys
import tarfile
import time

import boardio

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
SCHEMA = 1
DIR = "/bench"                      # on the card: made at the start, removed at the end
PROMPT_RE = boardio.PROMPT_RE


class Skip(Exception):
    """A benchmark that can't run here; the reason is recorded, and the run goes on."""


class Failed(boardio.Error):
    """A benchmark that went wrong. `reason` is kept in the result files, so it says what
    happened in the script's own words; `detail` (the board's output) is only printed."""

    def __init__(self, reason, detail=""):
        super().__init__(reason)
        self.reason = reason
        self.detail = detail


def fmt(v):
    return f"{v:,.0f}" if abs(v) >= 100 else f"{v:,.1f}" if abs(v) >= 10 else f"{v:,.2f}"


def duration(seconds):
    """Minutes, to a tenth under ten: what a run or a group took."""
    m = seconds / 60
    return f"{m:.1f} min" if m < 10 else f"{m:.0f} min"


# --- modules ------------------------------------------------------------------------------------
#
# tools/board/bench.d/<group>.py, one per feature area. A module says:
#
#   GROUP = "ssh"                     its name: `--only ssh`, and the first part of its figures
#   ORDER = 30                        where it comes in a run (lowest first)
#   NEEDS_CARD = False                True: the whole group is left out on a board without one
#   USES_DIR = True                   it uses the test files in /bench (uploaded before it runs)
#   FIGURES = [(id, unit, better, title), ...]     better: "higher" or "lower"
#   def run(b): ...                   measures, and reports with b.add(id, samples)
#   def available(b): ...             optional: None, or why this image can't run the group (a
#                                     feature a release doesn't have yet): its figures are then
#                                     skipped with that reason, not failed
#   def finish(b): ...                optional: figures read at the very end of the run
#
# A new feature gets a module, or figures in the module of its area; nothing else changes. A
# figure an older release lacks shows in a comparison as "new".

def load_modules(path=None):
    mods = []
    for p in sorted(glob.glob(os.path.join(path or os.path.join(HERE, "bench.d"), "*.py"))):
        name = os.path.splitext(os.path.basename(p))[0]
        spec = importlib.util.spec_from_file_location(f"bench_{name}", p)
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        for fig in mod.FIGURES:
            if len(fig) != 4 or fig[2] not in ("higher", "lower"):
                raise ValueError(f"{p}: a figure is (id, unit, higher|lower, title): {fig!r}")
        mods.append(mod)
    mods.sort(key=lambda m: m.ORDER)
    seen = {}
    for m in mods:
        for fig in m.FIGURES:
            if fig[0] in seen:
                raise ValueError(f"figure {fig[0]} is in both {seen[fig[0]]} and {m.GROUP}")
            seen[fig[0]] = m.GROUP
    return mods


def catalog(mods):
    """{id: (group, unit, better, title)}, in the order of a run."""
    return {f[0]: (m.GROUP, f[1], f[2], f[3]) for m in mods for f in m.FIGURES}


# --- test data ----------------------------------------------------------------------------------

WORDS = ("alpha bravo charlie delta echo foxtrot golf hotel india juliet kilo lima mike "
         "november oscar papa quebec romeo sierra tango uniform victor whiskey xray yankee "
         "zulu").split()
NEEDLE_EVERY = 50                   # one text line in this many holds the word grep looks for
DATA_FILES = ("rand.bin", "text.txt", "big.tar", "lookup.sh", "write.sh")


def text_file(size):
    """`size` bytes of text lines, the same every time; returns (bytes, lines with needle)."""
    rng = random.Random(2)
    out, n, hits, i = [], 0, 0, 0
    while n < size:
        words = " ".join(rng.choice(WORDS) for _ in range(rng.randint(6, 12)))
        needle = i % NEEDLE_EVERY == 0
        line = f"{i:07d} {words}{' needle' if needle else ''}\n".encode()
        if n + len(line) > size:
            line = b"x" * (size - n - 1) + b"\n"
        elif needle:
            hits += 1
        out.append(line)
        n += len(line)
        i += 1
    return b"".join(out), hits


def dir_tar(files):
    """A tar of big/f0000.txt ... (64 bytes each), the same every time."""
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w", format=tarfile.USTAR_FORMAT) as tar:
        d = tarfile.TarInfo("big")
        d.type, d.mode, d.mtime = tarfile.DIRTYPE, 0o755, 1764892800
        tar.addfile(d)
        for i in range(files):
            data = (f"file {i:04d} " + "." * 64)[:63].encode() + b"\n"
            info = tarfile.TarInfo(f"big/f{i:04d}.txt")
            info.size, info.mode, info.mtime = len(data), 0o644, 1764892800
            tar.addfile(info, io.BytesIO(data))
    return buf.getvalue()


def make_data(tmp, size_kb, text_kb, files, small):
    """The files a run uploads, in tmp; returns what the benchmarks need to know of them."""
    big = random.Random(1).randbytes(size_kb * 1024)
    text, hits = text_file(text_kb * 1024)
    lookups = [f"f{i:04d}.txt" for i in range(max(0, files - 20), files)]
    script_n = 100
    blobs = {
        "rand.bin": big, "text.txt": text, "big.tar": dir_tar(files),
        "lookup.sh": "".join(f"wc {DIR}/big/{n}\n" for n in lookups).encode(),
        "write.sh": "".join(f"echo line {i:03d} of the script > {DIR}/s/f{i:03d}.txt\n"
                            for i in range(script_n)).encode(),
    }
    assert set(blobs) == set(DATA_FILES)
    for name, data in blobs.items():
        with open(os.path.join(tmp, name), "wb") as f:
            f.write(data)
    os.mkdir(os.path.join(tmp, "small"))
    rng = random.Random(3)
    for i in range(small):
        with open(os.path.join(tmp, "small", f"s{i:03d}.bin"), "wb") as f:
            f.write(rng.randbytes(1024))
    return {"big": len(big), "big_sha256": hashlib.sha256(big).hexdigest(),
            "big_sha1": hashlib.sha1(big).hexdigest(),
            "big_sha512": hashlib.sha512(big).hexdigest(),
            "text": len(text), "text_lines": text.count(b"\n"), "text_hits": hits,
            "files": files, "lookups": len(lookups), "script_files": script_n, "small": small}


# --- talking to the board -----------------------------------------------------------------------

def timed(ch, line, timeout=120.0):
    """Sends one line on a boardio channel; returns (seconds until its prompt, output).

    The clock stops at the read that brought the prompt. A prompt followed by more output within
    50 ms wasn't the end (the line editor redrawing the prompt before the echo): it reads on."""
    ch.drain(quiet=0.2, limit=2.0)
    raw = bytearray()
    t0 = time.monotonic()
    ch.write(line + "\r")
    done = None
    while True:
        wait = 0.05 if done else t0 + timeout - time.monotonic()
        if not done and wait <= 0:
            # Stop the job, or it runs on under the benchmarks that follow. Not tried again.
            stopped = True
            try:
                ch.write("\x03")
                ch.wait_for(PROMPT_RE + r"$", 60)
            except (boardio.Error, OSError):
                stopped = False
            raise boardio.Error(f"timeout: {line!r} gave no prompt in {timeout:.0f} s"
                                f"{'; stopped with Ctrl-C' if stopped else ''}")
        if not select.select([ch.fd], [], [], wait)[0]:
            if done:
                break
            continue
        data = os.read(ch.fd, 65536)
        if not data:
            raise boardio.Error(f"{line!r}: connection closed")
        raw += data
        tail = boardio.clean(raw[-64:].decode("utf-8", "replace"))
        done = time.monotonic() if boardio.ends_with_prompt(tail) else None
    text = boardio.clean(raw.decode("utf-8", "replace"))[: -boardio.PROMPT_LEN]
    lines = text.split("\n")
    for i, l in enumerate(lines[:3]):               # the echoed line, as boardio.run() drops it
        if l.rstrip().endswith(line.rstrip()):
            lines = lines[i + 1:]
            break
    return done - t0, "\n".join(lines).rstrip("\n")


class Sftp:
    """One `sftp -b -` session, timed between markers: `!echo` runs on the workstation when
    sftp reaches it, which is when the commands before it are done."""

    def __init__(self, target, program="sftp"):
        self.p = subprocess.Popen([program, "-q", "-o", "BatchMode=yes", "-o",
                                   "ConnectTimeout=10", "-b", "-", target],
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.STDOUT, bufsize=0)
        self.n = 0
        self.buf = b""
        self._mark(30)

    def _mark(self, timeout):
        self.n += 1
        mark = f"@@bench-{self.n}@@".encode()
        self.p.stdin.write(b"!echo " + mark + b"\n")
        end = time.monotonic() + timeout
        fd = self.p.stdout.fileno()
        while True:
            # The echoed command ("sftp> !echo @@...") holds the marker too: wait for the one
            # at the start of a line.
            if b"\n" + mark in b"\n" + self.buf:
                self.buf = b""
                return time.monotonic()
            left = end - time.monotonic()
            if left <= 0:
                raise boardio.Error(f"sftp: no answer after {timeout:.0f} s: {self.buf[-200:]!r}")
            if select.select([fd], [], [], left)[0]:
                data = os.read(fd, 65536)
                if not data:
                    raise boardio.Error(f"sftp ended: {self.buf[-300:].decode('utf-8', 'replace')}")
                self.buf += data

    def run(self, commands, timeout=300):
        """Runs sftp commands; returns the seconds they took together."""
        t0 = self._mark(30)
        self.p.stdin.write("".join(c + "\n" for c in commands).encode())
        return self._mark(timeout) - t0

    def close(self):
        try:
            self.p.stdin.close()
            self.p.wait(timeout=10)
        except (OSError, subprocess.TimeoutExpired):
            self.p.kill()


def ssh_address(target):
    """The address and port ssh connects to for target, or None behind a proxy (smoke.py)."""
    out = subprocess.run(["ssh", "-G", target], capture_output=True, text=True, check=True).stdout
    conf = dict(line.split(" ", 1) for line in out.splitlines() if " " in line)
    if conf.get("proxycommand", "none") != "none" or conf.get("proxyjump", "none") != "none":
        return None
    return conf.get("hostname", target), int(conf.get("port", "22"))


def wc_counts(out):
    """`wc`'s (lines, words, bytes), or None."""
    m = re.search(r"^\s*(\d+)\s+(\d+)\s+(\d+)\b", out, re.M)
    return tuple(int(x) for x in m.groups()) if m else None


def wc_bytes(out):
    c = wc_counts(out)
    return c[2] if c else None


def wc_lines(out):
    c = wc_counts(out)
    return c[0] if c else None


class Bench:
    """A run: the board's sessions, the options, and the figures as they come in."""

    def __init__(self, args, board, host, figures, connect=None):
        self.a = args
        self.board = board
        self.host = host
        self.target = f"{args.user}@{host}" if args.user else host
        self.figures = figures      # catalog()
        self.results = {}           # id -> {"samples": [...], "value": median, ...}
        self.skipped = {}           # id -> why
        self.failed = {}            # id -> why
        self.seconds = {}           # group -> seconds it took
        self.ssh = None
        self.card = not args.no_card
        self.data = None            # make_data()'s facts, once the files are in /bench
        self.tmp = None             # the workstation's copy of them
        self.image = {}
        self.board_label = None     # what the result files call the board (its type)
        self._connect = connect or (lambda: boardio.Ssh(self.host, self.a.user))
        # What names this board or its network, kept out of everything that is written.
        self._names = {}
        self.keep_out("<board>", board.get("serial"), host, self.target, board.get("name"))
        try:
            where = ssh_address(self.target)
            if where:
                self.keep_out("<board>", where[0])
        except (OSError, subprocess.SubprocessError):
            pass

    def keep_out(self, instead, *words):
        """scrub() writes `instead` for each of `words` from now on. They stay in memory."""
        self._names.update({w: instead for w in words if w})

    def scrub(self, text):
        """`text` without the board's serial, name, SSH address (as given and as resolved),
        what a group asked to keep out (keep_out) or any IPv4 address: reasons are kept in the
        result files, which may be published."""
        for w in sorted(self._names, key=len, reverse=True):
            text = re.sub(rf"(?<![\w.-]){re.escape(w)}(?![\w-])", self._names[w], text)
        return re.sub(r"\b\d{1,3}(?:\.\d{1,3}){3}\b", "<address>", text)

    # --- sessions ---

    def open(self):
        self.ssh = self._connect()
        self.ssh.login()

    def close(self):
        if self.ssh:
            self.ssh.close()
            self.ssh = None

    def drop(self):
        """Ends the session without a logout (the board is restarting, or the session is dead)."""
        if self.ssh:
            self.ssh.proc.kill()
            self.ssh.proc.wait()
            self.ssh = None

    def reopen_if_dead(self):
        """After a failure: a new session unless the old one still answers."""
        try:
            if self.ssh and self.ssh.proc.poll() is None and "alive" in self.out("echo alive", 10):
                return
        except (boardio.Error, OSError):
            pass
        self.drop()
        self.open()

    def run(self, line, timeout=120.0):
        return timed(self.ssh, line, timeout)

    def out(self, line, timeout=60.0):
        return timed(self.ssh, line, timeout)[1]

    # A root shell runs a script only from /sys or /var/conf, where only root writes (users.md
    # §8.3), and the bench's files are on the card's ordinary space, put there over SFTP by
    # whoever logged in. So `sh <file>` is tried as it is, which is what an ordinary login runs;
    # a root login is refused that, and then the script is copied to /var/conf for the run (the
    # copy is root's act; it is not timed) and removed after. The first refusal is remembered.
    SCRIPT_REFUSAL = "a root shell runs scripts only from /sys or /var/conf"

    def script(self, path, timeout=120.0):
        """(seconds, output) of `sh <path>`, for either kind of login."""
        staged = f"/var/conf/bench-{os.path.basename(path)}"
        if not getattr(self, "script_in_conf", False):
            secs, out = self.run(f"sh {path}", timeout)
            if self.SCRIPT_REFUSAL not in out:
                return secs, out
            self.script_in_conf = True
        self.out(f"cp {path} {staged}")
        try:
            return self.run(f"sh {staged}", timeout)
        finally:
            self.out(f"rm {staged}")

    def sftp(self):
        return Sftp(self.target, getattr(self.a, "sftp_program", None) or "sftp")

    # --- results ---

    def add(self, bid, samples, note=None, extra=None):
        unit = self.figures[bid][1]
        samples = [round(s, 3) for s in samples]
        r = {"samples": samples, "value": round(statistics.median(samples), 3)}
        if note:
            r["note"] = note
        if extra:
            r["extra"] = extra
        self.results[bid] = r
        self.skipped.pop(bid, None)
        spread = f"  ({fmt(min(samples))} to {fmt(max(samples))}, n={len(samples)})" \
            if len(samples) > 1 else ""
        print(f"  {bid:<22} {fmt(r['value']):>12} {unit:<8}{spread}"
              f"{'  ' + note if note else ''}", flush=True)

    def skip(self, ids, why):
        why = self.scrub(why)
        for bid in ids:
            self.skipped[bid] = why
            print(f"  {bid:<22} {'skipped':>12}  {why}", flush=True)

    def fail(self, ids, why):
        why = self.scrub(why)
        for bid in ids:
            self.failed[bid] = why
            self.results.pop(bid, None)
            print(f"  {bid:<22} {'FAILED':>12}  {why}", flush=True)

    def repeat(self, fn, n=None):
        """fn() n times (--repeat); returns the samples."""
        return [fn() for _ in range(n or self.a.repeat)]

    def rate(self, line, nbytes, check=None, timeout=300.0, before=None):
        """KB/s of `line` over `nbytes`, --repeat times; check(output) names what's wrong."""
        def once():
            if before:
                self.out(before)
            secs, out = self.run(line, timeout)
            why = check(out) if check else None
            if why:
                raise Failed(f"{line.split()[0]}: {why}", out[-300:])
            return nbytes / 1024 / secs
        return self.repeat(once)

    def read_image(self):
        out = self.out("version", 30)
        m = re.search(r"^SOS (.*)$", out, re.M)
        if not m:
            raise boardio.Error(f"no `version`: {out[:200]!r}")
        c = re.search(r"\b([0-9a-f]{12})(-dirty)?\b", m.group(1))
        s = re.search(r"serial [0-9A-F]{16} \(([^),]*)", out)
        self.image = {
            "version": m.group(0), "commit": c.group(0) if c else None,
            "release": m.group(1).split()[0],
            "board_type": s.group(1).strip() if s else None,     # "Pico 2 W", since v0.2.0
            "no_carrier": ", no carrier)" in out,
        }
        return self.image


def run_group(b, mod, fn=None):
    """One module's run() (or fn): what goes wrong is recorded against the group's figures that
    aren't in yet, and the run goes on."""
    ids = [f[0] for f in mod.FIGURES]

    def rest():
        return [i for i in ids if i not in b.results and i not in b.skipped and i not in b.failed]
    t0 = time.monotonic()
    try:
        why = mod.available(b) if fn is None and hasattr(mod, "available") else None
        if why:
            raise Skip(why)
        (fn or mod.run)(b)
    except Skip as e:
        b.skip(rest(), str(e))
    except Failed as e:
        if e.detail:
            print(f"  ({e.reason}: {e.detail!r})", file=sys.stderr, flush=True)
        b.fail(rest(), e.reason)
        b.reopen_if_dead()
    except (boardio.Error, OSError, subprocess.SubprocessError) as e:
        # boardio's errors quote what the board last printed: that part isn't kept.
        text = " ".join(str(e).split())
        print(f"  ({text[:400]})", file=sys.stderr, flush=True)
        b.fail(rest(), re.split(r"; got |: b?['\"]", text)[0][:200])
        b.reopen_if_dead()
    b.seconds[mod.GROUP] = round(b.seconds.get(mod.GROUP, 0) + time.monotonic() - t0, 1)


def upload(b):
    """The run's files into /bench, over SFTP (timed apart, in the sftp group)."""
    b.out(f"rm -r {DIR}", 600)
    out = b.out(f"mkdir {DIR}")
    if re.search(r"^mkdir: ", out, re.M):
        raise boardio.Error(f"mkdir {DIR} failed: is there a card? (--no-card for a board "
                            "without one)")
    s = b.sftp()
    try:
        s.run([f"put {b.tmp}/{n} {DIR}/{n}" for n in DATA_FILES], 900)
    finally:
        s.close()
    out = b.out(f"sha256sum {DIR}/rand.bin", 300)
    if b.data["big_sha256"] not in out:
        raise boardio.Error("the uploaded test file's hash differs")


def document(b, label, started, seconds, groups):
    """The record of a run, as it is written to its JSON file."""
    a = b.a
    return {
        "schema": SCHEMA, "label": label, "started": started, "seconds": round(seconds),
        "board": {"name": b.board_label, "card": b.image.get("card")},
        "image": {"version": b.image["version"], "commit": b.image["commit"]},
        "options": {"repeat": a.repeat, "size_kb": a.size, "text_kb": a.text, "files": a.files,
                    "small": a.small, "messages": a.messages, "quick": a.quick,
                    "groups": groups},
        "group_seconds": b.seconds,
        "results": {bid: {"group": b.figures[bid][0], "unit": b.figures[bid][1],
                          "better": b.figures[bid][2], "title": b.figures[bid][3], **r}
                    for bid, r in b.results.items()},
        "skipped": b.skipped, "failed": b.failed,
    }


# --- compare and report -------------------------------------------------------------------------

def verdict(old, new, threshold):
    """(percent change of the figure, word): "better" or "worse" when the change is over
    `threshold` percent and the samples don't overlap, "noise" when it is over the threshold
    but they do, and "same" otherwise. A side with one sample has nothing to say how much the
    figure moves by itself: the word then ends in "?"."""
    a, c = old["value"], new["value"]
    if a == 0:
        return None, "same" if c == 0 else "n/a"
    pct = (c - a) / abs(a) * 100
    if abs(pct) < threshold:
        return pct, "same"
    overlap = min(new["samples"]) <= max(old["samples"]) and \
        min(old["samples"]) <= max(new["samples"])
    if overlap and (len(old["samples"]) > 1 or len(new["samples"]) > 1):
        return pct, "noise"
    good = (c > a) == (new["better"] == "higher")
    unsure = "?" if min(len(old["samples"]), len(new["samples"])) == 1 else ""
    return pct, ("better" if good else "worse") + unsure


def ordered_ids(docs, figures):
    """The figures of the result files, in the catalog's order, then any it no longer has."""
    have = set()
    for d in docs:
        have |= set(d["results"]) | set(d["skipped"]) | set(d["failed"])
    return [i for i in figures if i in have] + sorted(have - set(figures))


def compare_rows(old, new, figures, threshold):
    """Rows (id, unit, old value, new value, change, word, title) and the count of each word."""
    rows, counts = [], {}
    for bid in ordered_ids([old, new], figures):
        o, n = old["results"].get(bid), new["results"].get(bid)
        if not o and not n:
            continue
        one = o or n
        if not o or not n:
            which = old if not o else new
            why = which["skipped"].get(bid) or which["failed"].get(bid)
            word = (f"only {(new if n else old)['label']}: {why}" if why
                    else "new" if n else "gone")
            counts[word if not why else "one-sided"] = \
                counts.get(word if not why else "one-sided", 0) + 1
            rows.append((bid, one["unit"], fmt(o["value"]) if o else "-",
                         fmt(n["value"]) if n else "-", "", word[:70], one["title"]))
            continue
        pct, word = verdict(o, n, threshold)
        counts[word] = counts.get(word, 0) + 1
        rows.append((bid, n["unit"], fmt(o["value"]), fmt(n["value"]),
                     "" if pct is None else f"{pct:+.1f} %", "" if word == "same" else word,
                     n["title"]))
    return rows, counts


def compare_notes(old, new):
    notes = []
    if old["board"]["name"] != new["board"]["name"]:
        notes.append(f"different boards ({old['board']['name']}; {new['board']['name']}): the "
                     "figures compare the boards and their cards too")
    differ = [k for k in ("repeat", "size_kb", "text_kb", "files", "small", "messages", "quick")
              if old["options"].get(k) != new["options"].get(k)]
    if differ:
        notes.append(f"the runs' options differ ({', '.join(differ)}): figures that depend on "
                     "them don't compare")
    return notes


def compare_text(old, new, figures, threshold, markdown):
    rows, counts = compare_rows(old, new, figures, threshold)
    lo, ln = old["label"], new["label"]
    summary = ", ".join(f"{counts[w]} {w}" for w in
                        ("better", "worse", "better?", "worse?", "noise", "same", "new", "gone",
                         "one-sided") if counts.get(w)) or "nothing to compare"
    rule = (f"a change counts over {threshold:g} % with samples that don't overlap; `noise`: "
            "over it, but they overlap; `?`: a run has one sample of it, so no telling")
    out = []
    if markdown:
        out.append(f"| benchmark | unit | {lo} | {ln} | change | | what |")
        out.append("|---|---|---:|---:|---:|---|---|")
        for bid, unit, ov, nv, pct, word, title in rows:
            word = f"**{word}**" if word in ("better", "worse") else word
            out.append(f"| `{bid}` | {unit} | {ov} | {nv} | {pct} | {word} | {title} |")
        out.append("")
        out.append(f"{lo}: {old['image']['version']}, {old['board']['name']}, {old['started']}. "
                   f"{ln}: {new['image']['version']}, {new['board']['name']}, {new['started']}. "
                   f"{summary} ({rule}).")
        out += [f"\nNote: {n}." for n in compare_notes(old, new)]
    else:
        w0 = max([len(r[0]) for r in rows] + [9])
        w2 = max([len(r[2]) for r in rows] + [len(lo)])
        w3 = max([len(r[3]) for r in rows] + [len(ln)])
        out.append(f"{'benchmark':<{w0}}  {'unit':<7}  {lo:>{w2}}  {ln:>{w3}}  {'change':>9}")
        for bid, unit, ov, nv, pct, word, _ in rows:
            out.append(f"{bid:<{w0}}  {unit:<7}  {ov:>{w2}}  {nv:>{w3}}  {pct:>9}  {word}".rstrip())
        out.append("")
        out.append(f"{lo}: {old['image']['version']}, {old['board']['name']}, {old['started']}")
        out.append(f"{ln}: {new['image']['version']}, {new['board']['name']}, {new['started']}")
        out.append(f"{summary} ({rule})")
        out += [f"note: {n}" for n in compare_notes(old, new)]
    return "\n".join(out)


def report_text(doc, figures):
    """A run as a markdown page: what ran, on what, how long it took, and every figure."""
    o = doc["options"]
    board = doc["board"]
    out = [f"# Benchmarks: {doc['label']}", ""]
    out.append(f"- Image: `{doc['image']['version']}`")
    out.append(f"- Board: {board['name']}"
               + (f"; card: {board['card']}" if board.get("card") else "; no card"))
    out.append(f"- Run: {doc['started']}; it took {duration(doc['seconds'])}")
    out.append(f"- Options: {o['repeat']} samples of each; big file {o['size_kb']} KB, text "
               f"{o['text_kb']} KB, directory of {o['files']} files, {o['small']} small files, "
               f"{o.get('messages', '-')} messages"
               + ("; a `--quick` run: not for comparison" if o.get("quick") else ""))
    out += ["", "## How long each group took", "", "| group | time |", "|---|---:|"]
    for g, s in doc.get("group_seconds", {}).items():
        out.append(f"| {g} | {duration(s)} |")
    out.append(f"| **whole run** (with the upload of the test files and the cleanup) | "
               f"**{duration(doc['seconds'])}** |")
    out += ["", "## Figures", "",
            "The figure is the median of the samples; lowest and highest beside it.", "",
            "| benchmark | unit | figure | lowest | highest | samples | better | what |",
            "|---|---|---:|---:|---:|---:|---|---|"]
    for bid in ordered_ids([doc], figures):
        r = doc["results"].get(bid)
        if not r:
            continue
        s = r["samples"]
        out.append(f"| `{bid}` | {r['unit']} | {fmt(r['value'])} | {fmt(min(s))} | "
                   f"{fmt(max(s))} | {len(s)} | {r['better']} | {r['title']} |")
    for name, what in (("skipped", "Left out"), ("failed", "Failed")):
        if doc[name]:
            out += ["", f"## {what}", ""]
            by_why = {}
            for bid, why in doc[name].items():
                by_why.setdefault(why, []).append(bid)
            for why, ids in by_why.items():
                out.append(f"- {', '.join(f'`{i}`' for i in ids)}: {why}")
    return "\n".join(out) + "\n"


def die(msg):
    print(f"bench: {msg}", file=sys.stderr)
    sys.exit(2)
