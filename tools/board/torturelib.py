# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# The parts of torture.py that need no board: the clock, the count of failed connections, the
# tokens for what only one may do at a time, the readers of the board's answers, the timeline and
# the report (docs/design/torture-test.md). Standard library only.

import collections
import re
import threading
import time


class Clock:
    """The time and the waits. The host test gives one that runs faster."""

    now = staticmethod(time.monotonic)
    sleep = staticmethod(time.sleep)

    def wait(self, event, seconds):
        """event.wait() in this clock's seconds."""
        return event.wait(seconds)


class CouldntRun(Exception):
    """The run ended for a reason that says nothing about the board: exit status 2."""


# --- the count of failed connections (§4.2) ----------------------------------------------------

class FailCount:
    """The harness's own count of SSH connections that ended without a login, for one address.

    The board refuses an address for a minute after 30 of those in 60 s, counting one twice when
    every session was in use (SSH_PENALTY_* in src/ssh/pico-sshd/server.c), and every other
    session on this workstation connects from the same address. So this holds the harness under
    LIMIT in any WINDOW: each is counted twice (the harness can't tell which the board does), and a
    connection under way holds room for its failure until it has logged in."""

    LIMIT, WINDOW, WEIGHT = 10, 60.0, 2

    def __init__(self, clock):
        self.clock = clock
        self.cond = threading.Condition()
        self.times = collections.deque()        # when each failure counted, WEIGHT entries each
        self.under_way = 0
        self.failed = self.most = 0             # connections; the most by the count above

    def _recent(self):
        edge = self.clock.now() - self.WINDOW
        while self.times and self.times[0] <= edge:
            self.times.popleft()
        return len(self.times)

    def begin(self, stopping=lambda: False):
        """Waits until a connection may be tried: its failure would still be under LIMIT.
        Returns False, with nothing held, once stopping() says so."""
        while True:
            with self.cond:
                if self._recent() + (self.under_way + 1) * self.WEIGHT < self.LIMIT:
                    self.under_way += 1
                    return True
            if stopping():
                return False
            self.clock.sleep(0.5)

    def end(self, failed):
        with self.cond:
            self.under_way -= 1
            if failed:
                self.times.extend([self.clock.now()] * self.WEIGHT)
                self.failed += 1
                self.most = max(self.most, self._recent())


# --- what only one may do at a time (§5.2) -----------------------------------------------------

class Token:
    """One of §4.1's slots, as the harness hands it round. `busy_since` is when the holder's line
    was sent, so that a try without the token is made only while the board's slot is surely taken."""

    def __init__(self, clock, name):
        self.clock, self.name = clock, name
        self.lock = threading.Lock()
        self.busy_since = None

    def take(self, wait=0.0, stopping=lambda: False):
        end = self.clock.now() + wait
        while not self.lock.acquire(blocking=False):
            if stopping() or self.clock.now() >= end:
                return False
            self.clock.sleep(0.2)
        return True

    def sent(self):
        self.busy_since = self.clock.now()

    def give(self):
        self.busy_since = None
        self.lock.release()

    def held_for(self):
        """Seconds the holder's line has been running, or 0.0."""
        since = self.busy_since
        return self.clock.now() - since if since is not None else 0.0


class Pool:
    """A count of places the board has of one kind, as found at the start."""

    def __init__(self, size):
        self.size, self.used, self.lock = size, 0, threading.Lock()

    def take(self, want, least=0):
        """Up to `want` places, as many as are free, but `least` whatever is free: how many."""
        with self.lock:
            n = max(least, min(want, self.size - self.used))
            self.used += n
            return n

    def give(self, n):
        with self.lock:
            self.used -= n


# --- reading the board's answers ---------------------------------------------------------------

BUSY_RE = re.compile(r"^(?:\S+: )*busy: \S+ is running (?:in|in another) ", re.M)
NOMEM_RE = re.compile(r"not enough (?:free )?(?:memory|PSRAM)|out of memory", re.I)
CORE1_RE = re.compile(r"a script is already running|core 1 is running")
JOBS_RE = re.compile(r"this shell has (\d+) background jobs already|"
                     r"too many background jobs \((\d+) on the board\)")
FILTERS_RE = re.compile(r": (\d+) filters in a line at most")
ALL_IN_USE_RE = re.compile(r"all (\d+) SSH sessions are in use")
KEPT_FOR_ROOT = "the last session is kept for root"
# A login that went through and found no place for a shell, or for SFTP, where each has its own.
NO_PLACE_RE = re.compile(r"no session for you now: [^\r\n]*|subsystem request failed[^\r\n]*")
SHELL_KEPT_FOR_ROOT = "the last shell session is kept for root"
PENALTY_RE = re.compile(r"too many connections from \S+ without a login", re.I)


def refusal(out):
    """Why the board turned a line away: 'busy', 'core1', 'memory', 'full', 'jobs', or None."""
    if BUSY_RE.search(out):
        return "busy"
    if CORE1_RE.search(out):
        return "core1"
    if NOMEM_RE.search(out):
        return "memory"
    if re.search(r"no space|card (?:is )?full", out, re.I):
        return "full"
    if JOBS_RE.search(out):
        return "jobs"
    return None


def parse_mem(out):
    """`mem` as a dict: heap_used, heap_top, heap_total, heap_largest, heap_free, psram_used,
    psram_total, psram_largest, psram_free and psram_fallbacks (absent on a board without PSRAM),
    lwip_used, lwip_peak, lwip_total, stack_peak, and `features`: {name: (sram, psram, peak)}. None
    when the heap's lines aren't there."""
    m = re.search(r"^heap: +(\d+) in use, (\d+) top, (\d+) total\s+largest free block (\d+)", out, re.M)
    if not m:
        return None
    used, top, total, largest = map(int, m.groups())
    r = {"heap_used": used, "heap_top": top, "heap_total": total, "heap_largest": largest,
         "heap_free": total - used, "features": {}}
    m = re.search(r"^psram: (\d+) in use, (\d+) total, largest request it surely meets (\d+); "
                  r"(\d+) bulk", out, re.M)
    if m:
        used, total, largest, fell = map(int, m.groups())
        r.update(psram_used=used, psram_total=total, psram_free=total - used,
                 psram_largest=largest, psram_fallbacks=fell)
    for m in re.finditer(r"^  (\S+) +(\d+)(?: +(\d+))?, (\d+) peak$", out, re.M):
        r["features"][m.group(1)] = (int(m.group(2)), int(m.group(3) or 0), int(m.group(4)))
    m = re.search(r"^lwip: +(\d+) in use, (\d+) peak, (\d+) total", out, re.M)
    if m:
        r["lwip_used"], r["lwip_peak"], r["lwip_total"] = map(int, m.groups())
    m = re.search(r"^stack: (\d+) peak of (\d+)", out, re.M)
    if m:
        r["stack_peak"] = int(m.group(1))
    return r


def parse_pass(out):
    """`load`'s longest pass of the last whole minute in ms, or None."""
    m = re.search(r"^pass: +[\d.]+ ms avg, (\d+) ms max, \d+ passes \(last minute\)", out, re.M)
    return int(m.group(1)) if m else None


def parse_pools(out):
    """`wifi stats`' pools: {name: (most, places, failures)}."""
    m = re.search(r"^pools: +packets \d+/(\d+) in use \(most (\d+), (\d+) failures\); segments most "
                  r"(\d+)/(\d+) \((\d+) failures\); connections most (\d+)/(\d+) \((\d+) failures\); "
                  r"heap most (\d+)/(\d+) \((\d+) failures\)", out, re.M)
    if not m:
        return {}
    v = list(map(int, m.groups()))
    return {"packets": (v[1], v[0], v[2]), "segments": tuple(v[3:6]),
            "connections": tuple(v[6:9]), "heap": tuple(v[9:12])}


def parse_polls(out):
    """`load polls` (a test image's; src/shell/shell.c cmd_load_polls()): {seconds, max_us, card_calls,
    card_us, sections: {name: its part of the longest pass in us}}. None on a release image, whose
    `load` has no such word."""
    m = re.search(r"^(\d+) s, \d+ passes: work [\d.]+ us avg, (\d+) us max \(", out, re.M)
    if not m:
        return None
    r = {"seconds": int(m.group(1)), "max_us": int(m.group(2)), "card_calls": 0, "card_us": 0}
    m = re.search(r"in the longest pass (\d+) calls, (\d+) us, longest \d+ us", out)
    if m:
        r["card_calls"], r["card_us"] = int(m.group(1)), int(m.group(2))
    r["sections"] = {m.group(1): int(m.group(2)) for m in re.finditer(
        r"^(\S.*?) +\d+ +[\d.]+ +\d+ +\d+ +[\d.]+% +(\d+)$", out, re.M)}
    return r


# --- wall (src/chat/chat.c) -------------------------------------------------------------------

# A message as another shell prints it, on one row when it is short, and what it says instead when
# the shell came too late for some. One may come in the middle of a command's output, between two
# lines of it: it is taken out before the output is read.
WALL_RE = re.compile(r"\[wall [^\]\n]*\] ")
MISSED_RE = re.compile(r"^\((\d+) messages? missed\)(?:\n|\Z)", re.M)



def take_walls(text):
    """(text without the messages in it, the messages). A long one goes on in rows behind two spaces
    once a row is full (chat.c wrap(): 79 columns, or one less than the terminal has); from 70
    characters a row counts as full, since some characters are two columns wide."""
    rest, said = "", []
    while True:
        m = WALL_RE.search(text)
        if not m:
            return rest + text, said
        rest += text[:m.start()]
        row, _, text = text[m.start():].partition("\n")
        words = row[m.end() - m.start():]
        while len(row) >= 70 and text.startswith("  "):
            row, _, text = text.partition("\n")
            words += row[2:]
        said.append(words.strip())


class Ear:
    """What one session at a prompt has shown of the others' messages."""

    def __init__(self):
        self.seen, self.missed = set(), 0
        self.asked = float("-inf")          # when its last answered line was sent: all that had
        self.closed = False                 # come before it has been read


# --- a full-screen program's screen (src/edit/screen.c, fsterm.c) -------------------------------

class Screen:
    """The rows a terminal would show, from what a full-screen program sends it: the cursor put
    somewhere, a row or all of it erased, text. Attributes are left out."""

    SEQ = re.compile(rb"\x1b\[(\??)([\d;]*)([@-~])|\x1b[()][A-Za-z0-9]|\x1b[=>78]")

    def __init__(self):
        self.rows, self.row, self.col = {}, 1, 1
        self.alt = False                    # the program has the screen
        self.asked = 0                      # questions for the terminal's size, not answered yet
        self.held = b""

    def feed(self, data):
        data, self.held, i = self.held + data, b"", 0
        while i < len(data):
            c = data[i]
            if c == 0x1b:
                m = self.SEQ.match(data, i)
                if m:
                    self.sequence(m)
                    i = m.end()
                elif len(data) - i < 16:    # cut short: the rest is still to come
                    self.held = data[i:]
                    return
                else:
                    i += 1
            elif c < 0x20:
                if c == 13:
                    self.col = 1
                elif c == 10:
                    self.row += 1
                elif c == 8:
                    self.col = max(1, self.col - 1)
                i += 1
            else:
                end = i
                while end < len(data) and data[end] >= 0x20:
                    end += 1
                text = data[i:end].decode("utf-8", "replace")
                was = self.rows.get(self.row, "").ljust(self.col - 1)
                self.rows[self.row] = was[:self.col - 1] + text + was[self.col - 1 + len(text):]
                self.col += len(text)
                i = end

    def sequence(self, m):
        if m.group(3) is None:
            return
        what, n = m.group(3), [int(x or 0) for x in m.group(2).split(b";")]
        if what == b"H":
            self.row, self.col = max(1, n[0]), max(1, n[1] if len(n) > 1 else 1)
        elif what == b"K":
            self.rows[self.row] = self.rows.get(self.row, "")[:self.col - 1]
        elif what == b"J":
            self.rows.clear()
        elif what == b"n" and n[0] == 6:
            self.asked += 1
        elif m.group(1) and n[0] == 1049:
            self.alt = what == b"h"
            self.rows.clear()

    def text(self, row=None):
        """A row's text, the cursor's own by default."""
        return self.rows.get(self.row if row is None else row, "")

    def shows(self, pattern):
        """The first match of pattern in any row, or None."""
        return next((m for m in (re.search(pattern, x) for x in list(self.rows.values())) if m), None)


LOG_PROBLEM_RE = re.compile(r"^\S+ (?:warning|warn|error|err|crit|alert|emerg)\b", re.I)


class LogReader:
    """The new lines of a log file, from repeated reads of its last ones. `missed` counts the reads
    that no longer reached back to the line seen last: lines went by unseen."""

    def __init__(self):
        self.last = {}
        self.missed = 0

    def new(self, name, text, first=False):
        lines = [x for x in text.splitlines() if x.strip()]
        old = self.last.get(name, [])
        self.last[name] = lines or old
        if first or not lines:
            return []
        if not old:
            return lines
        for k in range(len(lines) - 1, -1, -1):     # the last line seen, with the one before it
            if lines[k] == old[-1] and (k == 0 or len(old) < 2 or lines[k - 1] == old[-2]):
                return lines[k + 1:]
        self.missed += 1
        return lines


# --- the timeline -------------------------------------------------------------------------------

class Timeline:
    """timeline.log: what every worker, the monitor and the console did, merged, with times."""

    def __init__(self, path):
        self.f = open(path, "a")
        self.lock = threading.Lock()

    def __call__(self, who, text):
        t = time.time()
        stamp = time.strftime("%Y-%m-%dT%H:%M:%S", time.gmtime(t)) + f".{int(t * 1000) % 1000:03d}Z"
        with self.lock:
            if not self.f.closed:
                self.f.write(f"{stamp} {who}: {text}\n")
                self.f.flush()

    def close(self):
        with self.lock:
            self.f.close()


# --- the figures and the report -----------------------------------------------------------------

# What one more of each costs in heap (docs/system.md), for §8.4's plain words.
NEEDS = (("shell", 31), ("SFTP transfer", 73))
STACK_LIMIT = 6 * 1024                      # docs/design/ext4.md §9.4


class Phase:
    """The figures of one part of the run: a level, with the lanes that ran in it."""

    def __init__(self, level, name, workers):
        self.level, self.name, self.workers = level, name, workers
        self.seconds = 0.0                          # the lanes' time, pauses left out
        self.lanes = collections.defaultdict(collections.Counter)
        self.refusals = collections.Counter()       # (lane, reason, expected) -> count
        self.samples, self.pauses = [], []
        self.echoes = {}                            # program -> [ms from a key to its echo]
        self.lock = threading.Lock()

    def count(self, lane, **what):
        with self.lock:
            self.lanes[lane].update(what)

    def refused(self, lane, reason, expected):
        with self.lock:
            self.refusals[(lane, reason, expected)] += 1

    def echo(self, program, ms):
        with self.lock:
            self.echoes.setdefault(program, []).append(ms)

    def typed(self):
        """[(program, keys, median ms, worst ms)]"""
        with self.lock:
            return [(n, len(v), sorted(v)[len(v) // 2], max(v)) for n, v in sorted(self.echoes.items())]

    def rates(self):
        """[(lane, figure, unit, for one worker, for all of them, how many it is from)]. One worker's rate is over the
        seconds its own steps took; all of them together, over the phase."""
        out = []
        for lane, c in sorted(self.lanes.items()):
            for key, label, unit, scale, of in RATES:
                busy = c[key + "_s"] if key + "_s" in c else c["step_s"]
                if c[key] and busy > 0 and self.seconds > 0:
                    out.append((lane, label, unit, c[key] * scale / busy,
                                c[key] * scale / self.seconds, c[of]))
        return out

    def least(self, key):
        v = [s[key] for s in self.samples + self.pauses if s.get(key) is not None]
        return min(v) if v else None

    def most(self, key):
        v = [s[key] for s in self.samples + self.pauses if s.get(key) is not None]
        return max(v) if v else None

    def features(self):
        """{feature: (most in the heap, most in PSRAM, both together at its peak since boot)}. The
        first two are of the readings; the board keeps the last itself."""
        r = {}
        for s in self.samples + self.pauses:
            for n, now in s.get("features", {}).items():
                r[n] = tuple(max(x, y) for x, y in zip(r.get(n, (0, 0, 0)), now))
        return r


RATES = (("ops", "file operations", "a minute", 60.0, "ops"), ("archives", "archives", "a minute", 60.0, "archives"),
         ("scripts", "Lua scripts", "a minute", 60.0, "scripts"),
         ("cron_runs", "scheduled runs", "a minute", 60.0, "cron_runs"),
         ("up", "upload", "KB/s", 1 / 1024, "ups"), ("down", "download", "KB/s", 1 / 1024, "downs"))
ENOUGH = 10                                 # fewer than this many say nothing beside another figure
# What the harness brings about itself: it kills clients, and may be back before the board has
# freed their places; and a scheduled script of its own comes due while another of its own runs.
OWN_DOING_RE = re.compile(r"client disconnected: connection reset|rejected: all \d+ sessions in use|"
                          r"cron: entry \d+ of \S+ 'lua \S*/torture/\S* refused: a script is already running")


def pause_row(first, now):
    """A pause against the first one with the same sessions open: what the heap holds more, and
    what the largest free block lost."""
    return {"held_more": now["heap_used"] - first["heap_used"],
            "block_less": first["heap_largest"] - now["heap_largest"]}


def kb(n):
    return "-" if n is None else f"{n / 1024:.0f} KB"


def room_words(phase):
    """§8.4 in plain terms, from the least heap free and the smallest largest block."""
    free, block = phase.least("heap_free"), phase.least("heap_largest")
    if free is None:
        return "no reading of the heap"
    parts = []
    for n, need in NEEDS:
        if free < need * 1024:
            fits = "doesn't fit"
        elif block < need * 1024:
            fits = "fits only in several pieces: more than the largest free block"
        else:
            fits = "fits"
        parts.append(f"one more {n} ({need} KB in all) {fits}")
    return (f"no reading of the heap showed less than {kb(free)} free, or a largest free block under "
            f"{kb(block)}; a dip between two readings isn't seen. With those two, " + "; ".join(parts) + ".")


def polls_words(p):
    """Where the time of the longest pass went, in one line, from parse_polls()."""
    top = sorted(((us, n) for n, us in p["sections"].items() if us), reverse=True)[:3]
    return (f"{p['max_us'] / 1000:.0f} ms: " + ", ".join(f"{n} {us / 1000:.1f}" for us, n in top)
            + (f"; the card {p['card_us'] / 1000:.1f} in {p['card_calls']} calls" if p["card_calls"] else ""))


def report(run):
    """report.md's text, from what the run collected (a dict; see torture.py's Run.facts())."""
    f = run
    out = [f"# Torture run on {f['board']}: {f['verdict']}", ""]
    if f["reason"]:
        out += [f["reason"], ""]
    out += [f"- image: {f['image']}", f"- board: {f['kind']}", f"- seed: {f['seed']}; "
            f"mode: {f['mode']}; users: {', '.join(f['users'])}", f"- began {f['began']}, "
            f"ran {f['minutes']:.0f} minutes", f"- workstation load average: {f['load']}",
            "- lanes built so far: 1 (files), 2 (sftp), 3 (typing, without the mail reader), 4 (core1, "
            "without sos.http), 8 (cron, with wall) and 10 (the monitor); levels 1 and 2. Nothing goes "
            "out over TLS yet, and nothing comes in but SSH.", ""]
    out += ["## Limits found", "", "| Limit | Found |", "|---|---|"]
    out += [f"| {k} | {v} |" for k, v in f["limits"]]
    out += ["", f"SSH connections that failed as the board counts them: {f['fail_total']} (the run "
            f"ends itself at {f['max_failed']}). Each counted twice, as the board may, at most {f['fail_most']} "
            f"in 60 s; the harness stays under {FailCount.LIMIT}, the board refuses an address at 30.",
            f"Refused because every session was in use, which it doesn't count: {f['full']}.",
            "", "Not told apart: over SFTP the board answers most refusals, memory among them, with a "
            "plain \"Failure\", listed as an unexpected answer. Memory not given back after a refusal "
            "shows only at the pauses.", ""]
    if f["failures"]:
        out += ["## Failures", ""] + [f"- **{k}** ({w}): {t}" for k, w, t in f["failures"]] + [""]
    base = {}
    for p in f["phases"]:
        out += [f"## Level {p.level}: {p.name}", "",
                f"{p.workers} worker{'s' if p.workers != 1 else ''}, {p.seconds / 60:.1f} minutes "
                f"without the pauses and each shift's last checks (rates are good to about one operation a shift), {len(p.samples)} samples.", ""]
        rates = p.rates()
        if rates:
            out += ["| Lane | Figure | From | One worker | All | One worker against level 1 |",
                    "|---|---|---|---|---|---|"]
            for lane, label, unit, one, every, n in rates:
                was, of = base.get((lane, label), (0, 0))
                if p.level == 1:
                    base[(lane, label)] = (one, n)
                rel = "-" if not was or p.level == 1 else \
                    f"{one / was * 100:.0f} %" if min(n, of) >= ENOUGH else f"too few ({of} and {n})"
                out.append(f"| {lane} | {label} | {n} | {one:.1f} {unit} | {every:.1f} {unit} | {rel} |")
            out.append("")
        typed = p.typed()
        if typed:
            out += ["| Typing in | Keys | Median echo | Worst | Median against level 1 |", "|---|---|---|---|---|"]
            for n, keys, mid, worst in typed:
                was, of = base.get(("echo", n), (0, 0))
                if p.level == 1:
                    base[("echo", n)] = (mid, keys)
                rel = "-" if not was or p.level == 1 else \
                    f"{mid / was * 100:.0f} %" if min(keys, of) >= ENOUGH else f"too few ({of} and {keys})"
                out.append(f"| {n} | {keys} | {mid:.0f} ms | {worst:.0f} ms | {rel} |")
            out.append("")
        out += [f"Room: {room_words(p)}", "", "| At the readings, 30 s and more apart, and the pauses | Worst |", "|---|---|",
                f"| heap free | {kb(p.least('heap_free'))} |",
                f"| largest free block | {kb(p.least('heap_largest'))} |"]
        if p.least("psram_free") is not None:
            out += [f"| PSRAM free | {kb(p.least('psram_free'))} |",
                    f"| largest request PSRAM surely meets | {kb(p.least('psram_largest'))} |"]
        longest = p.most("pass_ms")
        out += [f"| longest pass | {'-' if longest is None else f'{longest} ms'} |",
                f"| core 0's stack since boot | {p.most('stack_peak') or '-'} bytes |",
                f"| lwIP's heap, most since boot | {kb(p.most('lwip_peak'))} |", ""]
        held = sorted(((n, v) for n, v in p.features().items() if v[2]), key=lambda x: -x[1][2])
        if held:
            out += ["| Feature | Most in the heap at a reading | Most in PSRAM at a reading | Peak since boot, both |",
                    "|---|---|---|---|"] + [f"| {n} | {kb(a)} | {kb(b)} | {kb(c)} |" for n, (a, b, c) in held] + [""]
        pools = next((s["pools"] for s in reversed(p.samples) if s.get("pools")), None)
        if pools:
            out += ["lwIP's pools, most used since boot: " + ", ".join(
                f"{n} {m} of {size}" + (f" (**{bad} failures**)" if bad else "")
                for n, (m, size, bad) in pools.items()) + ".", ""]
        if p.pauses:
            out += ["| Pause | Sessions open | Heap in use | Largest block | Held more | Block "
                    "smaller by |", "|---|---|---|---|---|---|"]
            out += [f"| {x['label']} | {x['mix']} | {x['heap_used']} | {x['heap_largest']} | "
                    f"{x['held_more']} | {x['block_less']} |" for x in p.pauses]
            polls = [(x["label"], x["polls"]) for x in p.pauses if x.get("polls")]
            if polls:
                out += ["", "The longest pass of the main loop up to each pause's readings, those included, "
                        "and the parts of the loop it went to in ms (`load polls`):", ""]
                out += [f"- pause {n}, over {x['seconds']} s: {polls_words(x)}" for n, x in polls]
            out += ["", "The pauses have no limit yet (decision 10): read them, no verdict here.", ""]
        if p.refusals:
            out += ["| Refused | Why | Expected | Times |", "|---|---|---|---|"]
            out += [f"| {a} | {b} | {'yes' if c else '**no**'} | {n} |"
                    for (a, b, c), n in sorted(p.refusals.items())]
            out.append("")
    out += ["## The log", ""]
    if f["warnings"]:
        own = [x for x in f["warnings"] if OWN_DOING_RE.search(x)]
        other = [x for x in f["warnings"] if x not in own]
        out += [f"{len(other)} new warnings or errors, and {len(own)} of the kind the harness brings about itself "
                "(clients killed, and back before the board had freed their places). A Wi-Fi drop or another "
                "login reads the same."]
        for what, lines in (("New", other), ("Its own", own)):
            if lines:
                out += ["", f"{what}:", "", "```"] + lines[:40] + ["```"]
    else:
        out.append("No new warning or error.")
    if f["log_missed"]:
        out.append(f"\n{f['log_missed']} times more lines came than one reading holds: some weren't seen.")
    out += [""] + [f"Note: {n}" for n in f["notes"]]
    return "\n".join(out).rstrip() + "\n"
