#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# The directory tables' soak (#1008, docs/design/dir-table.md §11 phase 4, §12 decision 13): a
# create/rename/move/delete loop in a directory of about 2,000 files, over SSH, for hours. The
# script keeps its own model of the directory: every answer is checked against it (a file read
# back, a name that isn't there, a name in other case), and every few hundred operations the
# whole listing is compared with it. Every 10 minutes it records memory, the tables' counters,
# load, uptime and the self-check lines in a CSV. The runbook is docs/dirtable-soak.md.
#
# Every command line sent and the start of its answer go to <state>.cmdlog (UTC time, seconds
# taken), fsynced before the model changes, kept across resumes. On an image with the FatFs
# removal trace (SOS_FSOPS_LOG: `sd fsops` answers), each sample and each comparison reads its
# counters and fails at once on a MISMATCH (the image has then made the card read-only) or on a
# record that never reached its log; it won't start until that log is preallocated (`sd fsops
# prealloc`). The fill of --big-files compares the main directory's listing every 500 creates.
#
#   tools/board/dirtable-soak.py --who NAME [--board B] [--host sos] [--dir /soak] [--files 2000]
#                                [--big-files N [--big-share 0.10]] [--hours 24] [--state FILE]
#                                [--csv FILE]
#
# Resumable: the model, the random state and the counts are saved in --state after every
# comparison; run the same command again and it goes on where it stopped (an operation cut
# off by the stop is settled from the card). `--report` prints the counts and the CSV's last
# row and exits. Exits 0 when the hours ran with nothing wrong, 1 on a mismatch, a reset or a
# self-check line (stopped at once: the board is left as it was, for a look), 2 when it
# couldn't run.

import argparse
import csv
import json
import os
import random
import re
import signal
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import boardio  # noqa: E402

PREFIX = "soak-"
SUFFIX = "-a-longer-name-like-mail.txt"         # 39 characters: five entries each (as mail)
SUB = "moved"                                    # a small directory beside the big one
BIG = "over"                                     # --big-files: too large for a table (§3.3)
BIG_PREFIX = "b"                                 # short names: three entries, as many as fit
SAMPLE_S = 600
OUT_CAP = 300                                    # characters of board output in a message
CMDLOG_CAP = 200                                 # characters of each answer in the cmdlog
BIG_CHECK_EVERY = 500                            # big creates between checks during that fill
BIG_SHARE = 0.10        # operations in the big directory: half create or delete, so at about
                        # 2,100 operations an hour a 12 h run makes 1,000+ big creates and deletes
OLD_BIG_SHARE = 1 / 25  # the share before --big-share (a resumed state without one keeps it)
LOG_READY = "log /sys/log/fsops.log: ready"     # `sd fsops`: the trace's file takes records


def cap(text):
    text = text.replace("\n", " | ")
    return text if len(text) <= OUT_CAP else text[:OUT_CAP] + "..."


class Fail(Exception):
    pass


class Settled(Exception):
    """The session dropped during a change: the card decided what happened (Soak.settle())."""


class Soak:
    def __init__(self, a):
        self.a = a
        self.ssh = None
        self.st = None
        self.journal = a.state + ".journal"
        self.jf = None
        self.cmdlog = open(a.state + ".cmdlog", "a")
        self.fsops = None                       # does the image answer `sd fsops`? (connect())
        self.fsops_fails = 0

    # --- state ----------------------------------------------------------------------------

    def load(self):
        if os.path.exists(self.a.state):
            with open(self.a.state) as f:
                self.st = json.load(f)
            self.rng = random.Random()
            self.rng.setstate(_tuplify(self.st["rng"]))
            self.st.setdefault("over", {})
            self.replay()
            self.jf = open(self.journal, "a")
            return True
        self.rng = random.Random(self.a.seed)
        self.st = {"dir": self.a.dir, "files": {}, "moved": {}, "over": {}, "next": 0, "ops": 0,
                   "counts": {}, "elapsed": 0.0, "pending": None, "uptime": None,
                   "resets": 0, "selfcheck": 0, "rng": None, "started": time.time()}
        self.jf = open(self.journal, "w")
        return False

    def save(self):
        self.st["rng"] = self.rng.getstate()
        tmp = self.a.state + ".new"
        with open(tmp, "w") as f:
            json.dump(self.st, f)
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp, self.a.state)
        if self.jf:                                 # the snapshot has it all now
            self.jf.close()
            self.jf = open(self.journal, "w")

    # --- the board ------------------------------------------------------------------------

    def connect(self):
        if self.ssh:
            self.ssh.close()
        self.ssh = boardio.Ssh(self.a.host, self.a.user)
        self.ssh.login()
        if self.fsops is None:
            out = self.send("sd fsops")
            self.fsops = out.startswith("fsops:")
            print(f"removal trace (sd fsops): {'yes' if self.fsops else 'not in this image'}",
                  flush=True)
            if self.fsops and LOG_READY not in out:
                raise boardio.Error("the removal trace's log isn't ready (make it with `sd fsops "
                                    "prealloc <MB>` on the console before the soak's "
                                    f"directories, and wait for \"ready\"): {cap(out)}")

    def note(self, text):
        self.cmdlog.write(text + "\n")
        self.cmdlog.flush()
        os.fsync(self.cmdlog.fileno())

    def send(self, line, timeout=60.0):
        """One command over the session, in the cmdlog: the line when sent, then the time it
        took and the start of the answer (or the error)."""
        t0 = time.time()
        self.note(f"{time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime(t0))} > {line}")
        try:
            out = self.ssh.run(line, timeout=timeout)
        except boardio.Error as e:
            self.note(f"  ! {time.time() - t0:.2f} s: {e}")
            raise
        flat = out.replace("\n", " | ")
        self.note(f"  < {time.time() - t0:.2f} s: {flat[:CMDLOG_CAP]}"
                  f"{'...' if len(flat) > CMDLOG_CAP else ''}")
        return out

    def run(self, line, timeout=60.0, change=False):
        """One command line. When the session drops (Wi-Fi), reconnects, fails if the board
        reset meanwhile, then sends a read again; a change may or may not have happened, so
        the card settles it and Settled is raised instead."""
        try:
            return self.send(line, timeout=timeout)
        except boardio.Error as e:
            print(f"session lost ({e}); reconnecting", flush=True)
        for attempt in range(6):
            time.sleep(10)
            try:
                self.connect()
                break
            except boardio.Error:
                if attempt == 5:
                    raise Fail(f"no SSH session for a minute after {line!r}")
        self.check_uptime()
        if change:
            self.settle()
            self.count("settled")
            raise Settled()
        return self.send(line, timeout=timeout)

    def check_uptime(self):
        out = self.send("uptime")
        m = re.search(r"up (\d+)d (\d+):(\d+):(\d+)", out)
        up = (int(m.group(1)) * 86400 + int(m.group(2)) * 3600 + int(m.group(3)) * 60 +
              int(m.group(4))) if m else None
        if up is not None and self.st["uptime"] is not None and up < self.st["uptime"]:
            self.st["resets"] += 1
            self.st["uptime"] = up
            raise Fail(f"the board reset: {cap(out)}")
        self.st["uptime"] = up
        return up, out

    def path(self, name, where="files"):
        d = self.st["dir"]
        return {"files": f"{d}/{name}", "moved": f"{d}/{SUB}/{name}",
                "over": f"{d}-{BIG}/{name}"}[where]

    def new_name(self):
        n = self.st["next"]
        self.st["next"] += 1
        return f"{PREFIX}{n:06d}{SUFFIX}"

    def expect_quiet(self, line, what):
        out = self.run(line, change=True)
        if out.strip():
            raise Fail(f"{what}: {line!r} said {cap(out)!r}")

    def expect_content(self, name, where="files", typed=None):
        want = self.st[where][name]
        out = self.run(f"cat {typed or self.path(name, where)}").strip()
        if out != want:
            raise Fail(f"read {name}: want {want!r}, got {cap(out)!r}")

    def expect_missing(self, path):
        out = self.run(f"cat {path}")
        if "no such file" not in out:
            raise Fail(f"miss {path}: want \"no such file\", got {cap(out)!r}")

    # --- setup and settling ---------------------------------------------------------------

    def setup(self):
        """The directory and its fill; a resumed run that was stopped during it goes on."""
        d = self.st["dir"]
        if not self.st.get("made"):
            out = self.run(f"ls {d}")
            if "no such file" not in out and out.strip():
                raise Fail(f"{d} exists and isn't empty: remove it first, or pass --dir")
            if "no such file" in out:
                self.expect_quiet(f"mkdir {d}", "mkdir")
            self.expect_quiet(f"mkdir {d}/{SUB}", "mkdir")
            self.st["made"] = True
            self.save()
        print(f"filling {d} to {self.a.files} files...", flush=True)
        while len(self.st["files"]) < self.a.files:
            try:
                self.op_create()
            except Settled:
                pass
            if len(self.st["files"]) % 500 == 0:
                print(f"  {len(self.st['files'])}", flush=True)
                self.save()
        self.st["filled"] = True
        self.save()
        self.setup_big()
        self.compare()

    def setup_big(self):
        """The directory too large for a table, once: at the start, or when a resumed run first
        gives --big-files (the runbook sizes it from a measurement on the running soak)."""
        d = self.st["dir"]
        if self.a.big_files and not self.st.get("big_made"):
            big = f"{d}-{BIG}"
            out = self.run(f"ls {big}")
            if "no such file" in out:
                self.expect_quiet(f"mkdir {big}", "mkdir")
            elif not self.st["over"]:
                raise Fail(f"{big} exists: remove it first")
            # A fill stopped half way goes on from where it was (settle() kept the model).
            print(f"filling {big} to {self.a.big_files} files (no table: each create scans "
                  "it)...", flush=True)
            for i in range(len(self.st["over"]), self.a.big_files):
                try:
                    self.op_big_create()
                except Settled:
                    pass
                if i % BIG_CHECK_EVERY == BIG_CHECK_EVERY - 1:
                    self.fill_check()
                if i % 1000 == 999:
                    print(f"  {i + 1}", flush=True)
                    self.save()
            self.st["big_made"] = True
            self.save()

    def settle(self):
        """After a stop in the middle of an operation: what the card says decides."""
        p = self.st["pending"]
        if not p:
            return
        names = self.listing()
        moved = self.listing(SUB)
        kind, a, b = p["kind"], p.get("a"), p.get("b")
        if kind in ("big-create", "big-delete"):
            there = a in self.listing(BIG)
            if there and kind == "big-create":
                self.st["over"][a] = p["text"]
            elif not there:
                self.st["over"].pop(a, None)
        elif kind == "create":
            if a in names:
                self.st["files"][a] = p["text"]
        elif kind == "overwrite":
            self.st["files"].pop(a, None)
            if a in names:
                out = self.run(f"cat {self.path(a)}").strip()
                self.st["files"][a] = out
        elif kind == "rename":
            if b in names and a not in names:
                self.st["files"][b] = self.st["files"].pop(a)
        elif kind == "move-out":
            if a in moved and a not in names:
                self.st["moved"][a] = self.st["files"].pop(a)
        elif kind == "move-back":
            if a in names and a not in moved:
                self.st["files"][a] = self.st["moved"].pop(a)
        elif kind == "delete":
            if a not in names:
                self.st["files"].pop(a, None)
        self.st["pending"] = None
        print(f"settled the {kind} cut off by the stop", flush=True)
        self.save()

    def listing(self, sub=None):
        d = self.st["dir"] + {None: "", SUB: f"/{SUB}", BIG: f"-{BIG}"}[sub]
        # The whole name, never a prefix: the big directory's "b" also starts ls's total line
        # ("7000 files, 0 directories, 42000 bytes").
        name = re.compile(re.escape(BIG_PREFIX) + r"\d{7}\.t" if sub == BIG
                          else re.escape(PREFIX) + r"\S+")
        out = self.run(f"ls {d}", timeout=300)
        names = set()
        # A file's line: its size, date, time, zone and name ("3  2026-12-05 20:52 PST  name");
        # a directory's starts "<dir>". The names here have no spaces.
        for line in out.split("\n"):
            m = re.match(r"^\s*\d+\s.*\s(\S+)\s*$", line)
            if m and name.fullmatch(m.group(1)):
                names.add(m.group(1))
        return names

    def fill_check(self):
        """During the big fill, which used to go hours with no look at the main directory: its
        listing against the model, and the removal trace's counters."""
        got, want = self.listing(), set(self.st["files"])
        if got != want:
            extra, lost = sorted(got - want)[:5], sorted(want - got)[:5]
            raise Fail(f"during the big fill ({len(self.st['over'])} made), listing of files: "
                       f"{len(got)} names, the model has {len(want)}; not in the model {extra}, "
                       f"missing {lost}")
        self.fsops_check()
        self.count("fill-check")

    def fsops_check(self):
        """The removal trace's counters ({} without it). A MISMATCH fails at once; so does a
        record lost (never written to the log) or a log that is full or failing: the trace is
        only worth the run while it is complete."""
        if not self.fsops:
            return {}
        out = self.run("sd fsops")
        c = {"removes": _num(r"removes (\d+)", out), "chains": _num(r"chains (\d+)", out),
             "mismatches": _num(r"mismatches (\d+)", out), "refused": _num(r"refused (\d+)", out),
             "lost": _num(r"lost (\d+)", out), "fails": _num(r"write failures (\d+)", out),
             "latched": "latched YES" in out}
        if c["latched"] or (c["mismatches"] or 0) > 0 or (c["refused"] or 0) > 0:
            raise Fail(f"fsops: MISMATCH (the card is now read-only; leave the board as it is "
                       f"and read `sd fsops all`): {cap(out)}")
        if (c["lost"] or 0) > 0 or LOG_READY not in out:
            raise Fail(f"fsops: the trace is no longer complete (records lost, or its log full "
                       f"or failing): {cap(out)}")
        if (c["fails"] or 0) > self.fsops_fails:
            self.fsops_fails = c["fails"]
            print(f"warning: fsops log write failures {c['fails']} (records kept in RAM and "
                  f"written again)", flush=True)
        return c

    def compare(self):
        places = (("files", None), ("moved", SUB)) + ((("over", BIG),) if self.a.big_files else ())
        for where, sub in places:
            got, want = self.listing(sub), set(self.st[where])
            if got != want:
                extra, lost = sorted(got - want)[:5], sorted(want - got)[:5]
                raise Fail(f"listing of {where}: {len(got)} names, the model has {len(want)}; "
                           f"not in the model {extra}, missing {lost}")
        for name in self.rng.sample(sorted(self.st["files"]), min(5, len(self.st["files"]))):
            self.expect_content(name)
        self.fsops_check()
        self.count("compare")

    # --- operations -----------------------------------------------------------------------

    def count(self, kind):
        c = self.st["counts"]
        c[kind] = c.get(kind, 0) + 1

    # Each change is journalled before it is sent ({"p": ...}) and when it is done ({"d": 1}), and
    # each read when it is done ({"c": kind}), fsynced; a snapshot (save()) empties the journal.
    # A resume replays the journal onto the snapshot, so a kill or a reboot loses nothing; a change
    # sent but not done is settled from the card (settle()).

    def log(self, entry):
        self.jf.write(json.dumps(entry) + "\n")
        self.jf.flush()
        os.fsync(self.jf.fileno())

    def begin(self, kind, **kw):
        p = {"kind": kind, "next": self.st["next"], **kw}
        self.st["pending"] = p
        self.log({"p": p})
        return p

    def apply(self, p):
        f, m, o = self.st["files"], self.st["moved"], self.st["over"]
        k, a = p["kind"], p.get("a")
        if k in ("create", "overwrite"):
            f[a] = p["text"]
        elif k == "rename":
            f[p["b"]] = f.pop(a)
        elif k == "move-out":
            m[a] = f.pop(a)
        elif k == "move-back":
            f[a] = m.pop(a)
        elif k == "delete":
            del f[a]
        elif k == "big-create":
            o[a] = p["text"]
        elif k == "big-delete":
            del o[a]

    def change(self, p, line, what):
        """Sends a change and, when the board says nothing back, puts it in the model."""
        self.expect_quiet(line, what)
        self.apply(p)
        self.st["pending"] = None
        self.st["ops"] += 1
        self.count(p["kind"])
        self.log({"d": 1})

    def done(self, kind):
        """A read (or miss) that matched the model."""
        self.st["ops"] += 1
        self.count(kind)
        self.log({"c": kind})

    def replay(self):
        if not os.path.exists(self.journal):
            return
        # The snapshot's own pending operation (saved by a stop) is where the journal starts:
        # an empty journal keeps it for settle().
        pend = self.st.get("pending")
        with open(self.journal) as f:
            for line in f:
                try:
                    e = json.loads(line)
                except ValueError:
                    break                           # the last line, cut off by the stop
                if "p" in e:
                    pend = e["p"]
                    self.st["next"] = max(self.st["next"], pend["next"])
                elif "d" in e and pend:
                    self.apply(pend)
                    self.st["ops"] += 1
                    self.count(pend["kind"])
                    pend = None
                elif "c" in e:
                    self.st["ops"] += 1
                    self.count(e["c"])
        self.st["pending"] = pend

    def op_create(self):
        name = self.new_name()
        text = f"t{self.st['next']}"
        p = self.begin("create", a=name, text=text)
        self.change(p, f"echo {text} > {self.path(name)}", "create")

    def op_overwrite(self, name):
        text = f"w{self.st['ops']}"
        p = self.begin("overwrite", a=name, text=text)
        self.change(p, f"echo {text} > {self.path(name)}", "overwrite")

    def op_rename(self, name):
        new = self.new_name()
        p = self.begin("rename", a=name, b=new)
        self.change(p, f"mv {self.path(name)} {self.path(new)}", "rename")

    def op_move_out(self, name):
        p = self.begin("move-out", a=name)
        self.change(p, f"mv {self.path(name)} {self.path(name, 'moved')}", "move")

    def op_move_back(self, name):
        p = self.begin("move-back", a=name)
        self.change(p, f"mv {self.path(name, 'moved')} {self.path(name)}", "move back")

    def op_delete(self, name):
        p = self.begin("delete", a=name)
        self.change(p, f"rm {self.path(name)}", "delete")

    def op_big_create(self):
        n = self.st["next"]
        self.st["next"] += 1
        name, text = f"{BIG_PREFIX}{n:07d}.t", f"b{n}"
        p = self.begin("big-create", a=name, text=text)
        self.change(p, f"echo {text} > {self.path(name, 'over')}", "create in the big one")

    def op_big_delete(self, name):
        p = self.begin("big-delete", a=name)
        self.change(p, f"rm {self.path(name, 'over')}", "delete in the big one")

    def big_step(self):
        """One operation in the directory too large for a table: every scan is a full one."""
        over = self.st["over"]
        r = self.rng.random()
        if r < 0.25 or not over:
            self.op_big_create()
        elif r < 0.50:
            self.op_big_delete(self.rng.choice(sorted(over)))
        elif r < 0.80:
            self.expect_content(self.rng.choice(sorted(over)), "over")
            self.done("big-read")
        else:
            self.expect_missing(self.path(f"{BIG_PREFIX}x{self.rng.randrange(10**6):06d}.t",
                                          "over"))
            self.done("big-miss")

    def step(self):
        if self.a.big_files and self.rng.random() < self.st["big_share"]:
            return self.big_step()
        files = self.st["files"]
        target = self.a.files
        r = self.rng.random()
        pick = (lambda: self.rng.choice(sorted(files))) if files else None
        # Around the target size: more creates below it, more deletes above.
        bias = (len(files) - target) / max(target / 10, 1)
        if not files or r < 0.18 - 0.05 * bias:
            self.op_create()
        elif r < 0.33:
            self.op_delete(pick())
        elif r < 0.50:
            self.op_rename(pick())
        elif r < 0.58 and len(self.st["moved"]) < 50:
            self.op_move_out(pick())
        elif r < 0.66 and self.st["moved"]:
            self.op_move_back(self.rng.choice(sorted(self.st["moved"])))
        elif r < 0.72:
            self.op_overwrite(pick())
        elif r < 0.84:
            self.expect_content(pick())
            self.done("read")
        elif r < 0.90:
            name = pick()
            upper = name.upper()                 # the same file: names are compared up-cased
            self.expect_content(name, typed=self.path(upper))
            self.done("read-other-case")
        else:
            # A name that was there once (deleted or renamed), or never was.
            n = self.rng.randrange(max(self.st["next"], 1))
            name = f"{PREFIX}{n:06d}{SUFFIX}"
            if name in files or name in self.st["moved"]:
                name = f"{PREFIX}x{n:06d}{SUFFIX}"
            self.expect_missing(self.path(name))
            self.done("miss")

    # --- samples --------------------------------------------------------------------------

    def sample(self, writer):
        up, _ = self.check_uptime()
        mem = self.run("mem")
        stats = self.run("sd dirtable stats")
        load = self.run("load").split("\n")[0]
        log = self.run("cat /sys/log/daemon.log | grep dirtable", timeout=120)
        checks = [l for l in log.split("\n") if "self-check" in l]
        busy_lines = [l for l in log.split("\n") if "dropped while one was in use" in l]
        fo = self.fsops_check()
        row = {
            "time": time.strftime("%Y-%m-%d %H:%M:%S"),
            "hours": round(self.st["elapsed"] / 3600, 3),
            "ops": self.st["ops"],
            "files": len(self.st["files"]),
            "uptime_s": up,
            "heap_used": _num(r"heap:\s+(\d+) in use", mem),
            "heap_largest_free": _num(r"largest free block (\d+)", mem),
            "dirtable_now": _num(r"heap now (\d+)", stats),
            "dirtable_peak": _num(r"peak (\d+)\)", stats),
            "tables": _num(r"tables (\d+)", stats),
            "builds": _num(r"builds (\d+)", stats),
            "evictions": _num(r"evictions (\d+)", stats),
            "busy_drops": _num(r"busy drops (\d+)", stats),
            "lookups": _num(r"lookups (\d+)", stats),
            "stale": _num(r"stale (\d+)", stats),
            "checked": _num(r"self-check: (\d+) answers", stats),
            "mismatches": _num(r"answers checked, (\d+) mismatches", stats),
            "selfcheck_lines": len(checks),
            "fsops_removes": fo.get("removes"),
            "fsops_chains": fo.get("chains"),
            "fsops_lost": fo.get("lost"),
            "load": load.strip()[:80],
            "counts": " ".join(f"{k}={v}" for k, v in sorted(self.st["counts"].items())),
        }
        writer.writerow(row)
        print(f"{row['time']} {row['hours']:.2f} h, {row['ops']} ops, {row['files']} files, "
              f"heap {row['heap_used']}, tables {row['dirtable_now']} B (peak "
              f"{row['dirtable_peak']}), checked {row['checked']}, mismatches "
              f"{row['mismatches']}", flush=True)
        if checks or (row["mismatches"] or 0) > 0:
            self.st["selfcheck"] = len(checks)
            raise Fail(f"self-check: {len(checks)} line(s) in daemon.log, mismatches "
                       f"{row['mismatches']}: {cap(checks[0] if checks else stats)}")
        if busy_lines or (row["busy_drops"] or 0) > 0:
            raise Fail(f"tables dropped while one was in use (§5.4: no path does this): "
                       f"busy drops {row['busy_drops']}, {len(busy_lines)} line(s) in daemon.log")
        if row["dirtable_peak"] is not None and row["dirtable_peak"] > 32 * 1024:
            raise Fail(f"HEAP_DIRTABLE peak {row['dirtable_peak']} is over 32 KB")

    # --- the loop -------------------------------------------------------------------------

    def main(self):
        resumed = self.load()
        if resumed and self.st.get("big_made") and not self.a.big_files:
            self.a.big_files = len(self.st["over"]) or 1     # keep it in the run
        # The share of operations in the big directory: --big-share, else what the run started
        # with; a state from before the option keeps that run's 1 in 25.
        if self.a.big_share is not None:
            self.st["big_share"] = self.a.big_share
        elif "big_share" not in self.st:
            self.st["big_share"] = OLD_BIG_SHARE if resumed else BIG_SHARE
        self.connect()
        if resumed:
            print(f"resuming: {self.st['ops']} ops, {self.st['elapsed'] / 3600:.2f} h done",
                  flush=True)
            self.settle()
            if not self.st.get("filled"):
                self.setup()
            elif self.a.big_files and not self.st.get("big_made"):
                self.setup_big()
            self.compare()
        else:
            self.setup()
        self.save()
        new_csv = not os.path.exists(self.a.csv)
        with open(self.a.csv, "a", newline="") as f:
            writer = csv.DictWriter(f, fieldnames=FIELDS)
            if new_csv:
                writer.writeheader()
            self.sample(writer)
            f.flush()
            last_sample = time.monotonic()
            last = time.monotonic()
            since_compare = 0
            while self.st["elapsed"] < self.a.hours * 3600:
                try:
                    self.step()
                except Settled:
                    pass
                since_compare += 1
                now = time.monotonic()
                self.st["elapsed"] += now - last
                last = now
                if since_compare >= self.a.compare_every:
                    self.compare()
                    since_compare = 0
                    self.save()
                if now - last_sample >= SAMPLE_S:
                    self.sample(writer)
                    f.flush()
                    self.save()
                    last_sample = now
            self.compare()
            self.sample(writer)
            self.save()
        print(f"done: {self.st['elapsed'] / 3600:.2f} h, {self.st['ops']} ops, nothing wrong. "
              f"Counts: {self.st['counts']}", flush=True)


FIELDS = ["time", "hours", "ops", "files", "uptime_s", "heap_used", "heap_largest_free",
          "dirtable_now", "dirtable_peak", "tables", "builds", "evictions", "busy_drops", "lookups",
          "stale",
          "checked", "mismatches", "selfcheck_lines", "fsops_removes", "fsops_chains", "fsops_lost",
          "load", "counts"]


def _num(rx, text):
    m = re.search(rx, text)
    return int(m.group(1)) if m else None


def _tuplify(x):
    return tuple(_tuplify(i) for i in x) if isinstance(x, list) else x


def _interrupt(*_):
    raise KeyboardInterrupt()


def report(a):
    if not os.path.exists(a.state):
        print(f"no state file {a.state}")
        return 2
    with open(a.state) as f:
        st = json.load(f)
    print(f"{st['ops']} ops in {st['elapsed'] / 3600:.2f} h; {len(st['files'])} files in "
          f"{st['dir']}, {len(st['moved'])} in {SUB}/, {len(st.get('over', {}))} in "
          f"{st['dir']}-{BIG}; resets {st['resets']}")
    print("counts: " + ", ".join(f"{k} {v}" for k, v in sorted(st["counts"].items())))
    if os.path.exists(a.csv):
        with open(a.csv) as f:
            rows = list(csv.DictReader(f))
        if rows:
            print(f"{len(rows)} samples; first heap_used {rows[0]['heap_used']}, last "
                  f"{rows[-1]['heap_used']}; dirtable peak "
                  f"{max(int(r['dirtable_peak'] or 0) for r in rows)}")
    return 0


def main():
    ap = argparse.ArgumentParser(description="The directory tables' soak (#1008).")
    ap.add_argument("--who", help="your name in the board slot (tools/board/lock.sh)")
    ap.add_argument("--board", help="the board's name in boards.conf")
    ap.add_argument("--host", help="the board's SSH address (default: its host in boards.conf)")
    ap.add_argument("--user", default=None, help="SSH user: a user of the board, with the key listed for it (default: ssh's own choice)")
    ap.add_argument("--dir", default="/soak", help="the directory to work in (default /soak)")
    ap.add_argument("--files", type=int, default=2000, help="its size (default 2000)")
    ap.add_argument("--hours", type=float, default=24.0)
    ap.add_argument("--big-files", type=int, default=0, help="also a directory of this many "
                    "short-named files beside --dir (<dir>-over), too large for a table; a "
                    "share of the operations (--big-share) goes there (default 0: none)")
    ap.add_argument("--big-share", type=float, default=None, help="the share of operations in "
                    f"the big directory, above 0 and below 1 (default {BIG_SHARE}; a resumed run "
                    "keeps its own; 0.04 is the first runs' 1 in 25)")
    ap.add_argument("--compare-every", type=int, default=300, help="operations between "
                    "comparisons of the whole listing (default 300)")
    ap.add_argument("--seed", type=int, default=1008)
    ap.add_argument("--state", default="dirtable-soak.json")
    ap.add_argument("--csv", default="dirtable-soak.csv")
    ap.add_argument("--report", action="store_true", help="print the counts and exit")
    a = ap.parse_args()
    if a.big_share is not None and not 0 < a.big_share < 1:
        print("--big-share is a share: above 0 and below 1", file=sys.stderr)
        return 2
    if a.report:
        return report(a)
    board, a.host, why = boardio.pick_target(a.board, a.host)
    if why:
        print(why, file=sys.stderr)
        return 2
    if board and board.get("shared"):
        if not a.who:
            print("--who is needed on a shared board (the slot's holder)", file=sys.stderr)
            return 2
        why = boardio.slot_holder_check(a.who, board["name"])
        if why:
            print(why, file=sys.stderr)
            return 2
    s = Soak(a)
    # Ctrl-C or a kill: the state is saved; the operation in flight is settled on resume.
    signal.signal(signal.SIGTERM, _interrupt)
    try:
        s.main()
        return 0
    except Fail as e:
        print(f"FAIL after {s.st['ops']} ops ({s.st['elapsed'] / 3600:.2f} h): {e}",
              file=sys.stderr, flush=True)
        s.save()
        return 1
    except KeyboardInterrupt:
        if s.st:
            s.save()
        print("stopped; run the same command to go on", file=sys.stderr)
        return 2
    except boardio.Error as e:
        if s.st:
            s.save()
        print(f"couldn't run: {e}", file=sys.stderr)
        return 2
    finally:
        if s.ssh:
            s.ssh.close()


if __name__ == "__main__":
    sys.exit(main())
