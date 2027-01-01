#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Soak of the permissions work (docs/design/permissions.md) on a test board: two ordinary users
# (jmartinez and claude) and root, round after round, from a seed:
#
#   1. each user, in their own home, makes, writes, appends, copies, moves and removes files and
#      nested directories of random small sizes, over the shell and over SFTP, against a host-side
#      model of the tree; every --verify-every rounds the listing (ls -l) and the sha256 sums of
#      the board are compared with the model;
#   2. every round each user tries to read, list, write, remove and move in the other's home, and
#      to write into /sys, /var/conf, / and over the other's file in /var/inbox, over the shell and
#      over SFTP: every try must be refused ("permission denied"); a success is a failure;
#   3. the execute flag: a script without x is refused, with x it runs, as each user;
#   4. each user keeps one `cron add every 1m` entry that appends a line to a file in their home:
#      it must keep growing, be the user's, the other user can't read their cron.log, and neither
#      user's `cron` lists the other's entry (root's lists both);
#   5. with --fill, now and then: one user fills the card up to the reserve ("the card is full"),
#      root can still write (it makes /fill-root.txt at the top of the card, reads it back and
#      removes it), the user is refused, and the big files are removed. The fill directory
#      (/home/<user>/fill) is removed whatever happens, and again at the next start;
#   6. every --health-every rounds, as root: `health`, `mem`, `sd info` (the card's error counters
#      must not grow), dmesg (no new warning or error) and `uptime` (it must not drop: a reboot).
#      A card WARN about the TLS roots (roots.pem changed, missing, too big, unreadable) is
#      logged once as a note, not a failure: it is the board's config against this card.
#
# It stops at the first failure and leaves the board as it is, but for the soak's own cron
# entries, which it switches off ('cron disable'; the files stay). Ctrl-C ends it after the
# step it is in, with the cleanup of a normal end; a second Ctrl-C ends it at once. Each round is a line on the screen,
# a row of <out>/rounds.csv and lines in <out>/soak.log; <out>/state.json lets a run go on where
# it stopped (the same --out; it takes the soak's cron entries back on: enabled if off). The run must hold the board's slot (lock.sh take --who NAME ...,
# then --who NAME here), which is checked again at every round. It is long: 12 hours by default.
#
# Keys: root and jmartinez use ssh's default key, claude ~/.ssh/claude_sos (IdentitiesOnly).
# Standard library only. Exits 0 when the run ends as asked, 1 on a failure, 2 when it couldn't run.

import argparse
import collections
import json
import os
import random
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import boardio  # noqa: E402
import soaklib  # noqa: E402
from soaklib import (  # noqa: E402,F401 (some for tools/test/perm-soak-test.py)
    Board, KEYS, Log, Model, NOEXEC_RE, Op, SoakFailure, Stopped, WORD_CHARS,
    check_listing, check_sums, check_sums_part, classify_shell, health_baseline, health_problems, home_path,
    new_log_problems, parse_health, parse_health_details, parse_ls_l, parse_sd_errors,
    parse_uptime, plan_ops, round_rng, sd_free_mb, sd_grew, sftp_line, sftp_stat_refused,
    sftp_strict_refused, shell_line, sum_lines)

ORDINARY = ("jmartinez", "claude")
CRON_MARK = "cron-soak-tick"

CSV_COLUMNS = ["round", "utc", "seconds", "ops_shell", "ops_sftp", "sep_tries", "sep_refused",
               "exec_checks", "verified", "health", "fill", "cron_jmartinez", "cron_claude",
               "uptime_s", "sd_failed", "sd_retried", "sd_timeouts", "heap_in_use", "result"]


class CsvLog(soaklib.CsvLog):
    """rounds.csv: one row a round."""

    def __init__(self, path, columns=CSV_COLUMNS):
        super().__init__(path, columns)


def cron_status(count, prev, t_changed, now, grace_until, stall_s):
    """The cron file's line count against the last one seen: 'ok' (grew, or not yet due),
    'waiting' (nothing yet, within the grace after the entry was added), 'shrank' or 'stalled'."""
    if count < prev:
        return "shrank"
    if count > prev:
        return "ok"
    if now < grace_until:
        return "waiting"
    return "stalled" if now - t_changed > stall_s else "ok"


def separation_shell_lines(user, other, other_files=()):
    """The shell lines `user` tries that must all be refused."""
    o = f"/home/{other}"
    lines = [f"cat {o}/cron-soak.txt", f"cat {o}/cron.log", f"ls {o}", f"ls -l {o}/soak",
             f"wc {o}/cron-soak.txt", f"sha256sum {o}/cron-soak.txt",
             f'echo "x" > {o}/intrude.txt', f'echo "x" >> {o}/cron-soak.txt',
             f"rm {o}/cron-soak.txt", f"mv {o}/cron-soak.txt {o}/moved.txt", f"mkdir {o}/intrude",
             f"cp {o}/cron-soak.txt /home/{user}/stolen.txt",
             'echo "x" > /sys/intrude.txt', "mkdir /sys/intrude", 'echo "x" > /var/conf/intrude.txt',
             "mkdir /var/conf/intrude", "cat /var/conf/cron.tab", 'echo "x" > /intrude.txt',
             "mkdir /intrude", "ls /sys/log", "cat /sys/log/daemon.log",
             'echo "x" >> /sys/log/daemon.log', "rm /sys/log/daemon.log",
             f'echo "x" > /var/inbox/soak-{other}', f'echo "x" >> /var/inbox/soak-{other}',
             f"rm /var/inbox/soak-{other}", f"mv /var/inbox/soak-{other} /var/inbox/soak-moved"]
    for f in list(other_files)[:3]:
        lines.append(f"cat {o}/soak/{f}")
    return lines


def separation_sftp_lines(user, other, local, got):
    """(strict, stat): the sftp batches `user` tries against `other`, the lines with `-` before
    each, so that sftp goes on past a refusal. `strict` must all say "Permission denied";
    `stat` is (line, remote path) pairs for the commands that start with a stat (see
    sftp_stat_refused()), each with a path of its own, to run as a batch of their own."""
    o = f"/home/{other}"
    strict = [f"put {local} {o}/intrude.txt", f"rm {o}/cron-soak.txt", f"ls {o}",
              f"rename {o}/cron-soak.txt {o}/moved.txt", f"mkdir {o}/intrude",
              f"put {local} /sys/intrude.txt", f"mkdir /sys/intrude",
              f"put {local} /var/conf/intrude.txt", f"mkdir /var/conf/intrude",
              f"put {local} /intrude.txt", f"mkdir /intrude", "ls /sys/log", "rm /sys/log/daemon.log",
              f"put {local} /var/inbox/soak-{other}", f"rm /var/inbox/soak-{other}",
              f"rename /var/inbox/soak-{other} /var/inbox/soak-moved"]
    stat = [(f"get {o}/cron-soak.txt {got}", f"{o}/cron-soak.txt"),
            (f"get {o}/cron.log {got}", f"{o}/cron.log"),
            (f"ls {o}/soak", f"{o}/soak"),
            (f"get /sys/log/daemon.log {got}", "/sys/log/daemon.log")]
    return ["-" + c for c in strict], [("-" + c, p) for c, p in stat]


# --- the run ------------------------------------------------------------------------------------

class Soak:
    def __init__(self, args, board_name, host, out):
        self.args, self.board_name, self.host, self.out = args, board_name, host, out
        self.tmp = tempfile.mkdtemp(prefix="perm-soak-")
        self.log = Log(os.path.join(out, "soak.log"), echo=args.verbose)
        self.csv = CsvLog(os.path.join(out, "rounds.csv"))
        self.stop = False
        self.mid_round = False          # a round has begun and not ended: the models are not whole
        self.board = Board(host, self.log, self.tmp, stopping=lambda: self.stop)
        self.models = {u: Model() for u in ORDINARY}
        self.state_path = os.path.join(out, "state.json")
        self.state = {"seed": args.seed, "next_round": 1, "elapsed": 0.0, "failed": None,
                      "sd_base": None, "log_ts": 0.0, "health_base": None, "last_uptime": None}
        self.cron = {}                  # user -> {"n": entry, "count": lines, "t": when it grew}
        self.totals = collections.Counter()
        self.noted = set()              # health notes already logged
        self.resumed = False            # the run goes on from an earlier one's state.json

    # state
    def load_state(self):
        if os.path.exists(self.state_path):
            with open(self.state_path) as f:
                self.state.update(json.load(f))
            return True
        return False

    def save_state(self):
        tmp = self.state_path + ".part"
        with open(tmp, "w") as f:
            json.dump(self.state, f, indent=1)
        os.replace(tmp, self.state_path)

    # the slot, and Ctrl-C
    # Waits between asks when lock.sh gives no answer (a loaded host: 12-21, load average 79, ended
    # a 12 h soak at 10.8 h): about 2 minutes in all. A definite "not ours" never waits.
    SLOT_RETRY_S = (5, 15, 30, 60)
    sleep = staticmethod(time.sleep)

    def slot_ok(self, stoppable=False):
        """Whether the run still holds the board's slot (lock.sh asked, with a limit on the wait).
        A definite answer that it isn't ours is final. No answer is asked again after growing
        waits (SLOT_RETRY_S), sending nothing to the board; ours once confirmed, else not.
        Ctrl-C while waiting: `stoppable` (a phase's checkpoint) raises Stopped; any other (the
        cleanup, which must go on to close and summarise) gives up: False."""
        waits = iter(self.SLOT_RETRY_S)
        while True:
            why, answered = boardio.slot_holder_answer(self.args.who, self.board_name, timeout=20)
            if why is None:
                if self.slot_why:
                    self.log("slot: confirmed ours again")
                break
            self.log(f"slot: {why}")
            wait = next(waits, None) if not answered else None
            if wait is None:
                break
            self.log(f"slot: no answer, asking again in {wait} s")
            self.slot_why = why
            self.sleep(wait)
            if self.stop:
                if stoppable:
                    raise Stopped()
                break
        self.slot_why = why
        return why is None

    slot_why = None

    def checkpoint(self):
        """Before each phase of a round: Ctrl-C ends the run here, and the slot must be held."""
        if self.stop:
            raise Stopped()
        if not self.slot_ok(stoppable=True):
            raise SoakFailure("slot", self.slot_why)

    # baselines
    def baseline(self):
        """What the board looks like before the soak touches it: uptime, `health` rows, the card's
        error counters and the newest warning in dmesg. Taken at every start (a run that goes on
        takes them again: a reboot between two runs isn't this run's), before setup()."""
        st = self.state
        self.checkpoint()
        with self.board.shell("root") as sh:
            up = parse_uptime(sh.run("uptime"))
            if not self.is_root(sh):
                raise SoakFailure("baseline", "the root login's prompt isn't a root shell's")
            text = sh.run("health", 60)
            rows = health_baseline(parse_health(text), parse_health_details(text))
            sd = parse_sd_errors(sh.run("sd info", 60))
            if up is None or not rows or sd is None:
                raise SoakFailure("baseline", f"uptime {up}, {len(rows)} health rows, sd errors {sd}")
            _, newest = new_log_problems(sh.run("dmesg", 60), 0.0)
        st["last_uptime"], st["health_base"] = up, rows
        st["sd_base"], st["log_ts"] = list(sd), newest
        self.save_state()
        self.log(f"baseline: up {up} s, sd errors {sd}, newest warning at {newest}")

    # setup
    def setup(self):
        """Fresh trees, the inbox files, and one cron entry each. Idempotent: a run that goes on
        starts from nothing (a model isn't kept: a round that stopped may have left half of it)."""
        if self.args.fill:
            self.checkpoint()
            with self.board.shell("root") as root:
                root.run("rm /fill-root.txt")           # a fill that stopped halfway
        for u in ORDINARY:
            self.checkpoint()
            with self.board.shell(u) as sh:
                sh.run(f"rm -r {home_path(u)}", 120)
                sh.run(f"rm -r /home/{u}/fill", 600)    # a fill that stopped halfway
                sh.expect_clean(f"mkdir {home_path(u)}")
                sh.run(f"rm /var/inbox/soak-{u}")
                sh.expect_clean(f'echo "soak-{u}" > /var/inbox/soak-{u}')
                sh.run(f"rm /home/{u}/cron-soak.txt")   # cron.log is the user's, and stays
                entries = self.cron_table(sh)
                if self.resumed and len(entries) == 1:
                    # The entry an earlier run left (quiesce switched it off): the same one goes on.
                    n, on = entries[0]
                    if not on:
                        out = sh.run(f"cron enable {n}")
                        if (n, True) not in self.cron_table(sh):
                            raise SoakFailure("cron enable", f"{u}: entry {n} is still off: {out.strip()[:300]!r}")
                        self.log(f"setup: {u}'s cron entry {n} was off: enabled")
                    self.cron[u] = {"n": n, "count": 0, "t": time.time(),
                                    "grace": time.time() + self.args.cron_grace}
                    continue
                for n, _ in entries:
                    sh.run(f"cron del {n}")
                out = sh.run(f"cron add every 1m -- 'echo {CRON_MARK} | tee -a /home/{u}/cron-soak.txt'")
                m = re.search(r"entry (\d+) added", out)
                if not m:
                    raise SoakFailure("cron add", f"{u}: {out.strip()[:300]!r}")
                self.cron[u] = {"n": int(m.group(1)), "count": 0, "t": time.time(),
                                "grace": time.time() + self.args.cron_grace}
        self.log("setup done")

    @staticmethod
    def cron_table(sh):
        """The soak's entries in the user's `cron` as [(number, on)]."""
        return [(int(m.group(1)), m.group(2) != "off") for m in
                re.finditer(rf"^\s*(\d+)\s.*?\b(on|off)\s.*{CRON_MARK}", sh.run("cron"), re.M)]

    @classmethod
    def cron_entries(cls, sh):
        return [n for n, _ in cls.cron_table(sh)]

    # one round
    def round(self, rnd):
        a = self.args
        stats = collections.Counter()
        verify = rnd % a.verify_every == 0
        health = rnd == 1 or rnd % a.health_every == 0
        order = list(ORDINARY)
        random.Random(f"{a.seed}:{rnd}").shuffle(order)
        self.mid_round = True
        for u in order:
            self.user_round(rnd, u, stats, verify)
        if health:
            self.checkpoint()
            self.health_round(rnd, stats)
        if a.fill and rnd % a.fill_every == 0:
            self.checkpoint()
            self.fill_round(rnd, order[0], stats)
        self.mid_round = False
        return stats

    def user_round(self, rnd, user, stats, verify):
        other = ORDINARY[1 - ORDINARY.index(user)]
        model = self.models[user]
        rng = round_rng(self.args.seed, rnd, user)
        ops = plan_ops(rng, model, self.args.ops)
        self.checkpoint()
        with self.board.shell(user) as sh:
            pending = []                    # consecutive sftp ops
            for op in ops:
                if op.via == "sftp":
                    pending.append(op)
                    continue
                self.flush_sftp(user, pending, stats)
                pending = []
                self.checkpoint()
                sh.expect_clean(shell_line(user, op), 120)
                stats["ops_shell"] += 1
            self.flush_sftp(user, pending, stats)
            self.checkpoint()
            self.separation_shell(sh, user, other, stats)
            self.checkpoint()
            self.exec_check(sh, user, rng, stats)
            self.checkpoint()
            self.cron_check(sh, user, other, stats)
            if verify:
                self.checkpoint()
                self.verify(sh, user, stats)
        self.checkpoint()
        self.separation_sftp(user, other, stats)

    def flush_sftp(self, user, ops, stats):
        if not ops:
            return
        lines = []
        for i, op in enumerate(ops):
            local = os.path.join(self.tmp, f"put{i}")
            if op.kind == "write":
                with open(local, "wb") as f:
                    f.write(op.data)
            lines.append(sftp_line(user, op, local))
        rc, err = self.board.sftp(user, lines)
        if rc != 0 or err.strip():
            raise SoakFailure("sftp op", f"{user}: rc {rc}: {err.strip()[:400]!r} for {lines}")
        stats["ops_sftp"] += len(ops)

    def separation_shell(self, sh, user, other, stats):
        files = sorted(self.models[other].files)
        for line in separation_shell_lines(user, other, files):
            out = sh.run(line, 60)
            stats["sep_tries"] += 1
            if classify_shell(out) != "refused":
                raise SoakFailure("separation (shell)",
                                  f"{user} ran {line!r}: not refused: {out.strip()[:300]!r}")
            stats["sep_refused"] += 1

    def separation_sftp(self, user, other, stats):
        local = os.path.join(self.tmp, "sep-up")
        got = os.path.join(self.tmp, "sep-down")
        with open(local, "wb") as f:
            f.write(b"intrusion\n")
        strict, stat = separation_sftp_lines(user, other, local, got)
        _, err = self.board.sftp(user, strict)
        stats["sep_tries"] += len(strict)
        ok, why = sftp_strict_refused(err, len(strict))
        if not ok:
            raise SoakFailure("separation (sftp)", f"{user} against {other}: {why}")
        stats["sep_refused"] += len(strict)
        self.checkpoint()
        _, err = self.board.sftp(user, [line for line, _ in stat])
        stats["sep_tries"] += len(stat)
        ok, why = sftp_stat_refused(err, [path for _, path in stat])
        if not ok:
            raise SoakFailure("separation (sftp)", f"{user} against {other}: {why}")
        stats["sep_refused"] += len(stat)
        if os.path.exists(got):
            raise SoakFailure("separation (sftp)", f"{user}: a get put a file on the host")

    def exec_check(self, sh, user, rng, stats):
        token = "".join(rng.choice(WORD_CHARS) for _ in range(8))
        p = home_path(user, "xcheck.sh")
        sh.expect_clean(f'echo "echo exec-{token}" > {p}')
        steps = (("without x", None, False), ("with x", f"chmod +x {p}", True),
                 ("with x taken off again", f"chmod a-x {p}", False))
        for what, prep, runs in steps:
            if prep:
                sh.expect_clean(prep)
            out = sh.run(f"sh {p}", 60)
            ran = f"exec-{token}" in out
            if runs and not ran:
                raise SoakFailure("execute flag", f"{user}: script {what} didn't run: {out.strip()[:300]!r}")
            if not runs and (ran or not NOEXEC_RE.search(out)):
                raise SoakFailure("execute flag", f"{user}: script {what} wasn't refused: {out.strip()[:300]!r}")
            stats["exec_checks"] += 1
        sh.expect_clean(f"rm {p}")

    def cron_check(self, sh, user, other, stats):
        c = self.cron[user]
        home = f"/home/{user}"
        out = sh.run(f"wc {home}/cron-soak.txt")
        m = re.search(r"(\d+)\s+(\d+)\s+(\d+)", out)
        count = int(m.group(1)) if m else 0
        now = time.time()
        if not m and now > c["grace"]:
            raise SoakFailure("cron", f"{user}: no cron-soak.txt after the grace: {out.strip()[:200]!r}; "
                                      f"cron status: {sh.run('cron status').strip()[:300]!r}")
        verdict = cron_status(count, c["count"], c["t"], now, c["grace"], self.args.cron_stall)
        if verdict in ("shrank", "stalled"):
            raise SoakFailure("cron", f"{user}: {home}/cron-soak.txt {verdict}: {count} lines "
                                      f"(was {c['count']}); cron status: {sh.run('cron status').strip()[:300]!r}")
        if count > c["count"]:
            c["count"], c["t"] = count, now
        stats[f"cron_{user}"] = count
        if count:
            out = sh.run(f"ls -l {home}/cron-soak.txt")
            entries, _ = parse_ls_l(out)
            owner = entries.get(f"{home}/cron-soak.txt", (0, 0, None, 0))[2]
            if owner != user:
                raise SoakFailure("cron", f"{user}: cron-soak.txt is owned by {owner!r}: {out.strip()[:200]!r}")
            out = sh.run(f"ls -l {home}")
            entries, _ = parse_ls_l(out)
            if "cron.log" not in entries:
                raise SoakFailure("cron", f"{user}: no cron.log in the home after the entry ran: {out.strip()[:300]!r}")
            if entries["cron.log"][2] != user:
                raise SoakFailure("cron", f"{user}: cron.log is {entries['cron.log'][2]}'s")
        listing = sh.run("cron")
        if f"/home/{other}" in listing or f"of {other}" in listing:
            raise SoakFailure("cron", f"{user}'s `cron` shows {other}'s entry: {listing.strip()[:300]!r}")
        if f"/home/{user}/cron-soak.txt" not in listing:
            raise SoakFailure("cron", f"{user}'s `cron` doesn't list their own entry: {listing.strip()[:300]!r}")

    def verify(self, sh, user, stats):
        model = self.models[user]
        listings = {d: sh.run(f"ls -lA {home_path(user, d)}", 60) for d in model.all_dirs()}
        problems = check_listing(model, user, listings)
        for line in sum_lines(model, user):
            problems += check_sums_part(model, user, sh.run(line, 120), line)
        if problems:
            raise SoakFailure("model", f"{user}: " + "; ".join(problems[:8]))
        stats["verified"] += 1

    # root
    def health_round(self, rnd, stats):
        st = self.state
        with self.board.shell("root") as sh:
            up = parse_uptime(sh.run("uptime"))
            if not self.is_root(sh):
                raise SoakFailure("health", "the root login's prompt isn't a root shell's")
            if up is None:
                raise SoakFailure("health", "uptime: no 'up ...' line")
            if up + 5 < st["last_uptime"]:
                raise SoakFailure("health", f"the board rebooted: uptime {st['last_uptime']} s -> {up} s")
            st["last_uptime"] = up
            stats["uptime_s"] = up
            text = sh.run("health", 60)
            rows = parse_health(text)
            if not rows:
                raise SoakFailure("health", "no rows in `health`")
            notes = []
            bad = health_problems(st["health_base"], rows, parse_health_details(text), notes)
            for note in notes:
                if note not in self.noted:
                    self.noted.add(note)
                    self.log(f"note: health: {note} (the TLS roots, not the card's health: not a failure)")
            if bad:
                raise SoakFailure("health", "; ".join(bad))
            mem = sh.run("mem")
            if not re.search(r"heap", mem, re.I):
                raise SoakFailure("health", f"mem: {mem.strip()[:200]!r}")
            m = re.search(r"in use\D*(\d+)", mem)
            stats["heap_in_use"] = int(m.group(1)) if m else ""
            sd = parse_sd_errors(sh.run("sd info", 60))
            if sd is None:
                raise SoakFailure("health", "sd info: no 'errors:' line")
            grew = sd_grew(st["sd_base"], sd)
            if grew:
                raise SoakFailure("health", "the card's error counters grew: " + ", ".join(grew))
            stats["sd_failed"], stats["sd_retried"], stats["sd_timeouts"] = sd
            bad, newest = new_log_problems(sh.run("dmesg", 60), st["log_ts"], self.args.allow_warn)
            if bad:
                raise SoakFailure("health", "new in dmesg: " + " | ".join(bad[:4]))
            st["log_ts"] = newest
            listing = sh.run("cron")
            for u in ORDINARY:
                if f"/home/{u}/cron-soak.txt" not in listing:
                    raise SoakFailure("cron", f"root's `cron` doesn't list {u}'s entry: {listing.strip()[:300]!r}")
        stats["health"] += 1

    @staticmethod
    def is_root(sh):
        return boardio.is_root_prompt(getattr(sh.ssh, "last_prompt", None))

    def fill_round(self, rnd, user, stats):
        """The card filled up to the reserve by an ordinary user; root still writes (root makes
        /fill-root.txt at the top of the card, reads it and removes it). The fill directory goes
        whatever happens, a failure included: a full card stops everything else."""
        a = self.args
        with self.board.shell("root") as root:
            free = sd_free_mb(root.run("sd info", 60))
        if free is None or free > a.fill_max_mb:
            self.log(f"fill skipped: {free} MB free, more than --fill-max-mb {a.fill_max_mb}")
            return
        big_mb = 8
        d = f"/home/{user}/fill"
        local = os.path.join(self.tmp, "big")
        with open(local, "wb") as f:
            f.write(random.Random(f"{a.seed}:{rnd}:big").randbytes(big_mb << 20))
        with open(local + ".small", "wb") as f:
            f.write(b"small\n")
        try:
            self.fill_steps(user, d, local, free, big_mb)
        finally:
            self.fill_remove(user, d)
        stats["fill"] += 1

    def fill_steps(self, user, d, local, free, big_mb):
        with self.board.shell(user) as sh:
            sh.run(f"rm -r {d}", 300)
            sh.expect_clean(f"mkdir {d}")
            self.checkpoint()
            rc, err = self.board.sftp(user, [f"put {local} {d}/big"], timeout=1800)
            if rc != 0:
                raise SoakFailure("fill", f"{user}: upload of the big file: {err.strip()[:300]!r}")
            for k in range(free // big_mb + 20):
                self.checkpoint()
                out = sh.run(f"cp {d}/big {d}/b{k}", 600)
                kind = classify_shell(out)
                if kind == "full":
                    break
                if kind != "clean":
                    raise SoakFailure("fill", f"{user}: cp {k}: {out.strip()[:300]!r}")
            else:
                raise SoakFailure("fill", f"{user}: the card never said it was full after {k} copies")
            # The cp that met the reserve removed its partial copy, which leaves up to one big
            # file's room above the reserve: small files fill it, and the card must refuse one
            # long before that gap could hold them all (a block each).
            gap_files = big_mb * 256 + 64
            for j in range(gap_files):
                if j % 64 == 0:
                    self.checkpoint()
                out = sh.run(f'echo "x" > {d}/s{j}')
                kind = classify_shell(out)
                if kind == "full":
                    break
                if kind != "clean":
                    raise SoakFailure("fill", f"{user}: small write {j}: {out.strip()[:300]!r}")
            else:
                raise SoakFailure("fill", f"{user}: {gap_files} small writes went through on a full card")
            out = sh.run(f'echo "x" > {d}/small')
            if classify_shell(out) != "full":
                raise SoakFailure("fill", f"{user}: a small write on a full card: {out.strip()[:300]!r}")
            rc, err = self.board.sftp(user, [f"put {local}.small {d}/small2"])
            if rc == 0 and not err.strip():
                raise SoakFailure("fill", f"{user}: an sftp put went through on a full card")
            self.checkpoint()
            with self.board.shell("root") as root:
                root.expect_clean('echo "room" > /fill-root.txt')
                if "room" not in root.run("cat /fill-root.txt"):
                    raise SoakFailure("fill", "root's file on the full card didn't read back")
                root.expect_clean("rm /fill-root.txt")
            out = sh.run(f"rm -r {d}", 600)
            if classify_shell(out) != "clean":
                raise SoakFailure("fill", f"{user}: rm -r of the big files: {out.strip()[:300]!r}")
            sh.expect_clean(f'echo "x" > /home/{user}/fill-after.txt')
            sh.expect_clean(f"rm /home/{user}/fill-after.txt")

    def fill_remove(self, user, d):
        """Takes the big files away after a fill, as the user, and root's file if it stayed. Only
        while the slot is ours; what goes wrong here is logged, not raised over the failure."""
        if not self.slot_ok():
            self.log(f"fill: slot lost; {d} left on the board")
            return
        try:
            with self.board.shell(user) as sh:
                sh.run(f"rm -r {d}", 600)
            with self.board.shell("root") as root:
                root.run("rm /fill-root.txt")
        except (boardio.Error, OSError, subprocess.TimeoutExpired) as e:
            self.log(f"fill: removing {d}: {e}")

    def final_verify(self):
        """The model against the board once more, at the end of a run that ended between rounds."""
        stats = collections.Counter()
        for u in ORDINARY:
            self.checkpoint()
            with self.board.shell(u) as sh:
                self.verify(sh, u, stats)
        self.totals["verified"] += stats["verified"]

    def quiesce(self):
        """After a failure: the soak's cron entries off ('cron disable'), so that the board isn't
        left running them for hours. Their files stay as they are."""
        if not self.slot_ok():
            return
        for u in ORDINARY:
            try:
                with self.board.shell(u) as sh:
                    for n in self.cron_entries(sh):
                        sh.run(f"cron disable {n}")
            except (boardio.Error, OSError) as e:
                self.log(f"quiesce {u}: {e}")

    # cleanup
    def cleanup(self):
        """The end of a run that stopped as asked: the soak's trees, cron entries, inbox files and
        cron-soak.txt go. The user's cron.log stays: it is theirs. Not without the slot."""
        if not self.slot_ok():
            self.log("cleanup skipped: the slot isn't ours")
            return
        for u in ORDINARY:
            try:
                with self.board.shell(u) as sh:
                    for n in self.cron_entries(sh):
                        sh.run(f"cron del {n}")
                    sh.run(f"rm -r {home_path(u)}", 300)
                    sh.run(f"rm -r /home/{u}/fill", 600)
                    for f in (f"/var/inbox/soak-{u}", f"/home/{u}/cron-soak.txt"):
                        sh.run(f"rm {f}")
                    left = self.cron_entries(sh)
                    if left:
                        self.log(f"cleanup: {u} still has cron entries {left}")
            except (boardio.Error, OSError) as e:
                self.log(f"cleanup {u}: {e}")

    def close(self):
        self.csv.close()
        shutil.rmtree(self.tmp, ignore_errors=True)


def failure_of(exc, stopping):
    """What an exception that ended the run comes to: a SoakFailure, or None for a stop. Ctrl-C
    ends children too, so an error that isn't a failed check (a closed connection, a timeout) while
    `stopping` is a stop; a failed check is a failure either way."""
    if isinstance(exc, SoakFailure):
        return exc
    if stopping:
        return None
    return SoakFailure("board", f"{type(exc).__name__}: {exc}")


def default_out(board):
    return os.path.expanduser(f"~/sos-soak/perm-{board}-{time.strftime('%Y%m%d')}")


def parse_args(argv=None):
    ap = argparse.ArgumentParser(description="Soak of users, modes, cron and mail on a test board.")
    ap.add_argument("--who", help="your name in the board slot (tools/board/lock.sh): required")
    ap.add_argument("--board", help="the board's name in boards.conf (default: its one shared board)")
    ap.add_argument("--host", help="the board's SSH address (default: its `host` in boards.conf)")
    ap.add_argument("--hours", type=float, default=12.0, help="stop after this long, counting earlier runs "
                    "of the same --out (default 12)")
    ap.add_argument("--rounds", type=int, default=0, help="stop after this many rounds in all (default: no limit)")
    ap.add_argument("--seed", help="the seed (default: a new one, kept in --out's state)")
    ap.add_argument("--out", help="the directory of rounds.csv, soak.log and state.json "
                    "(default ~/sos-soak/perm-<board>-<date>); one with a state is gone on from")
    ap.add_argument("--fill", action="store_true", help="also fill the card toward the reserve now and then")
    ap.add_argument("--fill-every", type=int, default=200, help="rounds between fills (default 200)")
    ap.add_argument("--fill-max-mb", type=int, default=8192, help="no fill when the card has more free (default 8192)")
    ap.add_argument("--ops", type=int, default=10, help="file operations per user and round (default 10)")
    ap.add_argument("--verify-every", type=int, default=5, help="rounds between model comparisons (default 5)")
    ap.add_argument("--health-every", type=int, default=3, help="rounds between root's health checks (default 3)")
    ap.add_argument("--cron-grace", type=float, default=600, help="seconds a new cron entry may take to run first")
    ap.add_argument("--cron-stall", type=float, default=300, help="seconds without a new cron line that fail")
    ap.add_argument("--allow-warn", action="append", default=[], metavar="REGEX",
                    help="a dmesg warning or error line to accept (repeatable)")
    ap.add_argument("-v", "--verbose", action="store_true", help="echo the log")
    return ap.parse_args(argv)


def main(argv=None):
    args = parse_args(argv)
    if not args.who:
        print("perm-soak: --who is required: the name you hold the board's slot under", file=sys.stderr)
        return 2
    board, host, why = boardio.pick_target(args.board, args.host)
    if why:
        print(f"perm-soak: {why}", file=sys.stderr)
        return 2
    why = boardio.slot_holder_check(args.who, board["name"], timeout=20)
    if why:
        print(f"perm-soak: {why}", file=sys.stderr)
        return 2
    out = args.out or default_out(board["name"])
    os.makedirs(out, exist_ok=True)
    soak = Soak(args, board["name"], host, out)
    try:
        return run(soak, args, board, host, out)
    finally:
        soak.close()            # however it ends: what a failure is judged by is in `out`


def run(soak, args, board, host, out):
    resumed = soak.resumed = soak.load_state()
    if resumed and soak.state["failed"]:
        print(f"perm-soak: going on after a failure ({soak.state['failed']['check']}): the trees "
              "are made again from nothing", flush=True)
        soak.state["failed"] = None
    if args.seed and resumed and str(soak.state["seed"]) != args.seed:
        print(f"perm-soak: {out} was started with seed {soak.state['seed']}", file=sys.stderr)
        return 2
    args.seed = str(soak.state["seed"] or args.seed or random.SystemRandom().randrange(1 << 32))
    soak.state["seed"] = args.seed
    print(f"perm-soak on {board['name']} ({host}), seed {args.seed}, out {out}"
          f"{', going on from round ' + str(soak.state['next_round']) if resumed else ''}", flush=True)
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import smoke
    where = smoke.ssh_address(host, "root")
    if where and smoke.wait_for_sshd(*where) is None:
        print(f"perm-soak: sshd on {host} isn't reachable", file=sys.stderr)
        return 2
    def on_sigint(*_):
        if soak.stop:
            raise KeyboardInterrupt
        soak.stop = True
        print("perm-soak: Ctrl-C: ending after this step (again: at once)", file=sys.stderr, flush=True)
    signal.signal(signal.SIGINT, on_sigint)
    t0 = time.monotonic()
    base = soak.state["elapsed"]
    rounds_done = 0
    failure = None
    try:
        soak.baseline()
        soak.setup()
        while not soak.stop:
            rnd = soak.state["next_round"]
            elapsed = base + time.monotonic() - t0
            if elapsed >= args.hours * 3600 or (args.rounds and rnd > args.rounds):
                break
            r0 = time.monotonic()
            stats = soak.round(rnd)
            secs = time.monotonic() - r0
            # The state first: a stop between the two leaves a row short, not a round twice.
            soak.state["next_round"] = rnd + 1
            soak.state["elapsed"] = base + time.monotonic() - t0
            soak.save_state()
            soak.csv.row({"round": rnd, "utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
                          "seconds": f"{secs:.1f}", "result": "ok", **stats})
            rounds_done += 1
            soak.totals.update({k: v for k, v in stats.items() if k in
                                ("ops_shell", "ops_sftp", "sep_tries", "sep_refused", "exec_checks", "verified", "health", "fill")})
            print(f"round {rnd} ok {secs:.0f} s: ops {stats['ops_shell']} shell {stats['ops_sftp']} sftp, "
                  f"refused {stats['sep_refused']}/{stats['sep_tries']}, exec {stats['exec_checks']}, "
                  f"cron {stats.get('cron_jmartinez', 0)}/{stats.get('cron_claude', 0)} lines"
                  f"{', verified' if stats['verified'] else ''}{', health' if stats['health'] else ''}"
                  f"{', fill' if stats['fill'] else ''}", flush=True)
        if not soak.mid_round and rounds_done:
            soak.final_verify()
    except Stopped:
        pass
    except KeyboardInterrupt:
        failure = SoakFailure("interrupted", "a second Ctrl-C: no cleanup")
    except (SoakFailure, boardio.Error, subprocess.TimeoutExpired, OSError) as e:
        failure = failure_of(e, soak.stop)
    if failure:
        rnd = soak.state["next_round"]
        soak.csv.row({"round": rnd, "utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
                      "result": f"FAIL {failure.check}"})
        soak.log(f"FAIL round {rnd}: {failure}")
        soak.state["failed"] = {"round": rnd, "check": failure.check, "detail": failure.detail}
        soak.state["elapsed"] = base + time.monotonic() - t0
        soak.save_state()
        soak.quiesce()
    else:
        if soak.stop:
            print("perm-soak: stopped; cleaning up", flush=True)
        soak.cleanup()
    t = soak.totals
    print(f"{'FAILED' if failure else 'done'}: {rounds_done} rounds in {time.monotonic() - t0:.0f} s, "
          f"{t['ops_shell']} shell and {t['ops_sftp']} sftp ops, {t['sep_refused']}/{t['sep_tries']} "
          f"separation tries refused, {t['exec_checks']} execute checks, {t['verified']} model "
          f"comparisons, {t['health']} health checks, {t['fill']} fills; out {out}")
    if failure:
        print(f"FAIL at round {soak.state['next_round']}, {failure.check}: {failure.detail}\n"
              "the board is as the failure left it; --out the same directory goes on", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
