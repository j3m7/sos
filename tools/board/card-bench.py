#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Card benchmark on a dev board, one SD card for each run (docs/development.md, "Card benchmark
# run"): `sd info` and a serial check, an optional `sd format`, `sd unmount`, `sd bench` at the
# board's own SPI clock and again at each --clocks value (`clocks sd`), then its own clock back,
# `sd mount` and `sd info`, whatever happened in between. It drives the board's root shell over
# `ssh -T` as tools/board/smoke.py does, and answers a question only when it is the one the
# command is expected to ask, for the card named by --card:
#
#   sd format [plain]   "Erase the card? Type 'yes': "      only with --format, after the serial check
#   sd bench <MB>       "Benchmark the card? Type 'yes': "
#
# Any other question is answered 'no' and the run stops (then mounts the card again). `sd bench`
# is never given `whole` or `erase`: it only writes the volume's free blocks and erases them again.
#
# Output (--out, default ~/slop/card-bench):
#   <out>/<cid_name>-<serial>/<UTC stamp>.log   the board's raw output (an encrypted format's data
#                                               key is replaced by <redacted>)
#   <out>/<cid_name>-<serial>/results.txt       each `sd bench:` result line, as the board printed it
#   <out>/all.csv                               one row for each bench run, all cards together
#
# Ctrl-C answers nothing more, asks the running command to stop, puts the clock back and mounts
# the card; a second Ctrl-C ends the script at once. Exits 0 when every bench ran and the card is
# back, mounted, writable and with no errors since its init; 1 when something failed; 2 when it
# couldn't run (no slot, wrong card, bad arguments). Standard library only.

import argparse
import csv
import fcntl
import os
import re
import signal
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import boardio  # noqa: E402

LONG_S = 45 * 60            # a bench takes about 13 minutes, a format on a big card longer
SHORT_S = 180               # sd info, clocks sd, sd mount, sd unmount
QUIET_S = 0.3               # output that stops this long after a prompt is the end of the command
IDLE_QUESTION_S = 5.0       # a line ending "? " or ": " with nothing after it this long: a question
STOP_WAIT_S = 120           # after Ctrl-C or a timeout: how long the prompt may take to come back
REFUSE_WAIT_S = 60          # after answering 'no': the same
RESTORE_WAIT_S = 900        # how long the end waits for a card job still holding the card

CLOCK_MIN_KHZ, CLOCK_MAX_KHZ = 1000, 75000      # `clocks sd <MHz>`: 1 to 75 (src/core/config.h)
DEFAULT_KHZ = 25000         # what `clocks sd default` comes to

# The patterns of `sd bench`, as src/files/bench.c names them (the reported ones), by their label.
PATTERNS = [
    ("seq_w_512", "seq write 512 B"), ("seq_r_512", "seq read 512 B"),
    ("seq_w_4k", "seq write 4 KB"), ("seq_r_4k", "seq read 4 KB"),
    ("seq_w_4k_a23", "seq write 4 KB +ACMD23"),
    ("seq_w_32k", "seq write 32 KB"), ("seq_r_32k", "seq read 32 KB"),
    ("seq_w_32k_a23", "seq write 32 KB +ACMD23"),
    ("seq_w_1m", "seq write 1 MB"), ("seq_r_1m", "seq read 1 MB"),
    ("seq_w_1m_a23", "seq write 1 MB +ACMD23"),
    ("rnd_w_4k", "rand write 4 KB"), ("rnd_r_4k", "rand read 4 KB"),
    ("rnd_w_4k_a23", "rand write 4 KB +ACMD23"),
]
KEY_OF_LABEL = {label: key for key, label in PATTERNS}

CSV_COLUMNS = (["utc", "board", "cid_name", "cid_mid", "cid_oem", "cid_rev", "cid_psn", "cid_date",
                "size_mb", "bus", "khz_asked", "khz", "fw", "enc", "mode", "region_mb", "region_at",
                "format", "format_s", "status", "run", "bad", "cleanup", "erase"] +
               [f"{key}_{what}" for key, _ in PATTERNS for what in ("mbps", "p99_us", "max_us")])

# A question the board asks and waits for (the shell's `Type 'yes'` and its kin).
# The whole prompt, up to the end of what has arrived: a read that ends inside "Type 'yes': " is not
# a question yet, so the tail's own arrival is waited for, not answered 'no'.
QUESTION_RE = re.compile(r"(?:Type 'yes': |\(yes/no\)\s*|\[y/N\]\s*|\[Y/n\]\s*|\(y/n\)\s*)\Z")
IDLE_QUESTION_RE = re.compile(r"[?:] \Z")


def out_line(text="", err=False, end="\n"):
    """print() that never raises: a hung-up terminal or a closed pipe (EIO, EPIPE) must not stop
    the card from being put back; nor must a signal's own line inside another print (RuntimeError)."""
    stream = sys.stderr if err else sys.stdout
    try:
        print(text, file=stream, flush=True, end=end)
    except RuntimeError:
        pass    # the stream itself is well: only this line is lost
    except Exception:
        try:    # what the stream still holds would fail again at exit (status 120): point it nowhere
            fd = os.open(os.devnull, os.O_WRONLY)
            os.dup2(fd, stream.fileno())
            if fd != stream.fileno():
                os.close(fd)
        except Exception:
            pass


class Refused(Exception):
    """The run can't start, or must not go on, and nothing was changed on the board."""


class Failed(Exception):
    """A step failed: the run ends there (the end still puts the card back)."""


class Interrupted(Exception):
    """Ctrl-C: nothing more is answered or started."""


class CmdTimeout(Failed):
    pass


class Unexpected(Failed):
    """The board asked something the command wasn't expected to ask: answered 'no'."""


# --- reading what the board prints -------------------------------------------------------------

KEY_RE = re.compile(r"(data key: )[0-9A-Fa-f]{8,}")


def scrub(text):
    """`text` with an encrypted format's data key replaced (it never goes to a file or a message)."""
    return KEY_RE.sub(r"\1<redacted>", text)


class Redactor:
    """scrub() for text that arrives in pieces: a line that may be the key's waits for its end."""

    HEAD = "data key: "

    def __init__(self):
        self.pending = ""

    def feed(self, text):
        data = self.pending + text
        self.pending = ""
        lines = data.split("\n")
        tail = lines.pop()
        out = "".join(scrub(line) + "\n" for line in lines)
        if tail and (self.HEAD.startswith(tail) or tail.startswith(self.HEAD)):
            self.pending = tail
        else:
            out += tail
        return out

    def flush(self):
        out, self.pending = scrub(self.pending), ""
        return out


def parse_serial(text):
    """A serial as `sd info` prints it ("0x00005948", any case of the digits) as a number, or None."""
    m = re.fullmatch(r"\s*0[xX]([0-9a-fA-F]{1,8})\s*", text or "")
    return int(m.group(1), 16) if m else None


def serial_text(n):
    return f"0x{n:08x}"


ID_RE = re.compile(r"^id: +(?P<name>.*?) \(maker (?P<mid>0x[0-9a-fA-F]+), OEM (?P<oem>.*?), "
                   r"rev (?P<rev>[\d.]+)\), serial (?P<serial>0x[0-9a-fA-F]+), made (?P<made>\S+)",
                   re.M)
ASK_CARD_RE = re.compile(r"^The card: .*?\bserial (0x[0-9a-fA-F]+),", re.M)


def parse_info(text):
    """The facts of `sd info` (or `sd mount`'s, which prints the same): a dict; a key is missing
    when its line is. `unmounted`: the card was unmounted by hand and shows nothing else."""
    info = {"unmounted": "unmounted by hand" in text}
    m = ID_RE.search(text)
    if m:
        info.update(name=m["name"], mid=m["mid"], oem=m["oem"], rev=m["rev"],
                    serial=parse_serial(m["serial"]), made=m["made"])
    m = re.search(r"^card: +.*?, (\d+) MB, SPI clock (\d+) kHz", text, re.M)
    if m:
        info.update(size_mb=int(m[1]), clock_khz=int(m[2]))
    else:  # a card with no volume: "card:   SDHC/SDXC, 127.9 GB (249999360 sectors) (not opened)"
        m = re.search(r"^card: +.*?\((\d+) sectors\)", text, re.M)
        if m:
            info.update(size_mb=int(m[1]) // 2048)
    m = re.search(r"^errors: since init (\d+) failed, (\d+) retried, (\d+) timeouts; since boot "
                  r"(\d+) failed, (\d+) retried, (\d+) timeouts", text, re.M)
    if m:
        n = [int(x) for x in m.groups()]
        info.update(init_failed=n[0], init_retried=n[1], init_timeouts=n[2],
                    boot_failed=n[3], boot_retried=n[4], boot_timeouts=n[5])
    m = re.search(r"^crypt: +(XTS\S*|none)", text, re.M)
    if m:
        info["crypt"] = "plain" if m[1] == "none" else "encrypted"
    m = re.search(r"^volume: +(\w+), (\d+) MB", text, re.M)
    if m:
        info["volume"] = m[1]
    m = re.search(r"^state: +(\S+)", text, re.M)
    if m:
        info["state"] = m[1]
    return info


def card_clean(info):
    """(True, "") when the card is mounted, writable and shows no error since its init."""
    if info.get("volume") is None:
        return False, "no volume line: the card is not mounted"
    if info.get("state") != "writable":
        return False, f"state: {info.get('state', 'unknown')}"
    bad = [f"{info.get(k)} {w}" for k, w in (("init_failed", "failed"), ("init_retried", "retried"),
                                            ("init_timeouts", "timeouts")) if info.get(k) != 0]
    if "init_failed" not in info:
        return False, "no errors line"
    if bad:
        return False, "errors since init: " + ", ".join(bad)
    return True, ""


def parse_us(word):
    """A latency of the bench's table ("575us", "3.3ms", "1.9s") in microseconds."""
    m = re.fullmatch(r"(\d+(?:\.\d+)?)(us|ms|s)", word)
    if not m:
        return None
    return round(float(m[1]) * {"us": 1, "ms": 1000, "s": 1000000}[m[2]])


TABLE_ROW_RE = re.compile(r"^(?P<label>\S.*?) +(?P<n>\d+)x +(?P<mbps>\d+\.\d\d) MB/s +\d+ IOPS +"
                          r"p50 \S+ +p99 (?P<p99>\S+) +p99\.9 \S+ +max (?P<max>\S+)(?P<note>.*)$",
                          re.M)


def parse_table(text):
    """The bench's table: {pattern key: {mbps, p99_us, max_us, note}} for each row of a pattern
    this tool knows."""
    out = {}
    for m in TABLE_ROW_RE.finditer(text):
        key = KEY_OF_LABEL.get(m["label"].strip())
        if key:
            out[key] = {"mbps": m["mbps"], "p99_us": parse_us(m["p99"]),
                        "max_us": parse_us(m["max"]), "note": m["note"].strip()}
    return out


def parse_result_line(text):
    """The last `sd bench: v=1 key=value ...` line as a dict (strings), or None."""
    found = None
    for line in text.splitlines():
        if line.startswith("sd bench: "):
            found = line
    if not found:
        return None
    return dict(kv.split("=", 1) for kv in found[len("sd bench: "):].split() if "=" in kv)


def result_problem(res):
    """None when the result line says the run was whole; else what it says."""
    if res is None:
        return "no result line"
    probs = []
    if res.get("run") != "ok":
        probs.append(f"run={res.get('run')}")
    if res.get("bad") not in ("0", None):
        probs.append(f"bad={res.get('bad')}")
    if res.get("cleanup") != "ok":
        probs.append(f"cleanup={res.get('cleanup')}")
    if res.get("mode") != "free":
        probs.append(f"mode={res.get('mode')}")
    return ", ".join(probs) or None


def mhz_arg(khz):
    """`clocks sd`'s argument for a clock in kHz, a multiple of 100: "25", "12.5"."""
    whole, frac = divmod(khz, 1000)
    return str(whole) if not frac else f"{whole}.{frac // 100}"


def clock_set_ok(out, khz):
    """True when `clocks sd`'s reply says the clock now asked for is `khz`: "(asked for N MHz)"
    after a mount (the first number is the rate the divider gives), "N MHz from the next mount"
    when the card is unmounted by hand."""
    mhz = re.escape(f"{khz // 1000}.{khz % 1000 // 100} MHz")
    return re.search(rf"^sd: [\d.]+ MHz \(asked for {mhz}\)|^sd: {mhz} from the next mount",
                     out, re.M) is not None


def bench_question_ok(text, serial):
    """True when `text` (a command's output up to a waiting question) is `sd bench`'s own question
    for the card with this serial."""
    return (card_ok(text, serial) and
            re.search(r"^EXPERIMENTAL\. This writes test data in the volume's free blocks",
                      text, re.M) is not None and
            re.search(r"Benchmark the card\? Type 'yes': \Z", text) is not None)


def format_question_ok(text, serial, encrypted):
    """The same for `sd format` or `sd format plain`: the card, and the kind of format asked."""
    kind = (r"formats it as \S+,\s+encrypted with a new key" if encrypted
            else r"formats it as \S+, not\s+encrypted")
    return (card_ok(text, serial) and re.search(kind, text) is not None and
            re.search(r"Erase the card\? Type 'yes': \Z", text) is not None)


def card_ok(text, serial):
    """The question names the card, and only the card, with this serial."""
    serials = [parse_serial(s) for s in ASK_CARD_RE.findall(text)]
    return bool(serials) and all(s == serial for s in serials)


def csv_row(board, info, res, table, asked_khz, fmt, fmt_s, status):
    """One row of all.csv; `res` and `table` are None for a run that gave no result."""
    res = res or {}
    row = {"utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()), "board": board,
           "cid_name": res.get("cid_name") or info.get("name", ""),
           "cid_mid": res.get("cid_mid") or info.get("mid", ""),
           "cid_oem": res.get("cid_oem") or info.get("oem", ""),
           "cid_rev": res.get("cid_rev") or info.get("rev", ""),
           "cid_psn": res.get("cid_psn") or serial_text(info["serial"]),
           "cid_date": res.get("cid_date") or info.get("made", ""),
           "size_mb": res.get("size_mb") or info.get("size_mb", ""),
           "bus": res.get("bus", ""), "khz_asked": asked_khz, "khz": res.get("khz", ""),
           "fw": res.get("fw", ""), "enc": res.get("enc", ""), "mode": res.get("mode", ""),
           "region_mb": res.get("region_mb", ""), "region_at": res.get("region_at", ""),
           "format": fmt or "", "format_s": "" if fmt_s is None else fmt_s, "status": status,
           "run": res.get("run", ""), "bad": res.get("bad", ""), "cleanup": res.get("cleanup", ""),
           "erase": res.get("erase", "")}
    for key, _ in PATTERNS:
        t = (table or {}).get(key, {})
        row[f"{key}_mbps"] = t.get("mbps", "")
        for what, field in (("p99_us", "p99"), ("max_us", "max")):
            exact = res.get(f"{key}_{field}", "")       # the result line's exact microseconds
            if exact.isdigit():
                row[f"{key}_{what}"] = int(exact)
            else:                                       # else the table's (rounded down)
                row[f"{key}_{what}"] = "" if t.get(what) is None else t[what]
    return row


def check_csv_header(path):
    """None if `path` can be appended to (absent, empty, or with this tool's columns); else why not."""
    try:
        with open(path, newline="") as f:
            first = f.readline().rstrip("\r\n")
    except FileNotFoundError:
        return None
    if first and first != ",".join(CSV_COLUMNS):
        return f"{path} has other columns than this tool's: move it away, or give another --out"
    return None


def append_csv(path, row):
    with open(path, "a", newline="") as f:
        fcntl.flock(f, fcntl.LOCK_EX)
        w = csv.DictWriter(f, CSV_COLUMNS)
        if f.tell() == 0:
            w.writeheader()
        w.writerow(row)
        f.flush()


# --- the board ---------------------------------------------------------------------------------

class LoggedSsh(boardio.Ssh):
    """boardio.Ssh that hands everything it reads to `sink` (the transcript)."""

    sink = None

    def _read(self, timeout):
        before = len(self.buf)
        got = super()._read(timeout)
        if got and self.sink:
            self.sink(boardio.clean(self.buf[before:]))
        return got


class Transcript:
    """The raw log: kept in memory until the card's directory is known (open()), then written."""

    def __init__(self):
        self.red = Redactor()
        self.mem = []
        self.f = None
        self.error = None                   # why the file is cut short

    def _write(self, text):
        """Never raises: a full disk must not stop the card from being put back."""
        try:
            self.f.write(text)
            self.f.flush()
        except (OSError, ValueError) as e:
            self.error = self.error or str(e)

    def feed(self, text):
        text = self.red.feed(text)
        if self.f:
            self._write(text)
        else:
            self.mem.append(text)

    def note(self, line):
        self.feed(f"\n### card-bench {time.strftime('%H:%M:%SZ', time.gmtime())}: {line}\n")

    def open(self, path):
        self.f = open(path, "w")
        self.f.write("".join(self.mem))
        self.mem = []
        self.f.flush()

    def close(self):
        tail = self.red.flush()
        if self.f:
            self._write(tail)
            try:
                self.f.close()
            except OSError as e:            # what it still held
                self.error = self.error or str(e)
            self.f = None


class Board:
    """The root shell of a board over `ssh -T`: commands, and answers to the questions they ask."""

    def __init__(self, host, transcript, timeouts, who_stops):
        self.host = host
        self.t = transcript
        self.idle_question = timeouts["idle"]
        self.who_stops = who_stops          # () -> True after a Ctrl-C
        self.ch = None

    def connect(self):
        self.close()
        ch = LoggedSsh(self.host, "root", new_session=True)
        ch.sink = self.t.feed
        try:
            ch.login()
        except Exception:
            ch.close()
            raise
        self.ch = ch

    def alive(self):
        return self.ch is not None and self.ch.proc.poll() is None

    def close(self):
        if self.ch:
            self.ch.close()
            self.ch = None

    def cmd(self, line, timeout=SHORT_S, allow=None, honor_stop=True):
        """Sends `line` and returns (its output, whether an answer 'yes' was given). `allow(text)`
        says whether the question the command is waiting at is the expected one: 'yes' if so,
        'no' (and Unexpected, once the prompt is back) if not, and always when there is no `allow`.
        Ctrl-C (honor_stop) or a timeout sends the shell a Ctrl-C and waits for the prompt."""
        ch = self.ch
        ch.drain(quiet=0.2, limit=2.0)
        ch.buf = ""
        ch.write(line + "\r")
        t0 = time.monotonic()
        end = t0 + timeout
        scan_from = 0
        yes = False
        refused = None
        stopped = False
        timed_out = False
        last_data = t0
        while True:
            now = time.monotonic()
            if now >= end:
                if timed_out or stopped or refused:
                    break
                timed_out = True
                ch.write("\x03")
                self.t.note(f"no end of {line!r} after {timeout:.0f} s: Ctrl-C sent")
                end = now + STOP_WAIT_S
            if honor_stop and self.who_stops() and not stopped:
                stopped = True
                ch.write("\x03")
                self.t.note(f"Ctrl-C: asked {line!r} to stop")
                end = min(end, now + STOP_WAIT_S)
            if ch._read(0.5):
                last_data = time.monotonic()
            text = boardio.clean(ch.buf)
            if boardio.ends_with_prompt(text):
                raw = ch.buf
                ch.buf = raw + ch.drain(quiet=QUIET_S, limit=1.0)    # drain() hands the text back
                text = boardio.clean(ch.buf)
                if boardio.ends_with_prompt(text):
                    break
                continue
            tail = text[scan_from:]
            asking = QUESTION_RE.search(tail) or (
                time.monotonic() - last_data >= self.idle_question and
                IDLE_QUESTION_RE.search(tail))
            if asking:
                good = (not timed_out and not stopped and refused is None and
                        allow is not None and allow(text))
                ch.write("yes\r" if good else "no\r")
                yes = yes or good
                scan_from = len(text)
                if not good:
                    refused = refused or text.splitlines()[-1].strip()
                    end = min(end, time.monotonic() + REFUSE_WAIT_S)
                last_data = time.monotonic()
        text = boardio.clean(ch.buf)
        ch.buf = ""
        text = boardio.split_prompt(text, ch.last_prompt)[0]
        lines = text.split("\n")
        for i, l in enumerate(lines[:3]):               # the echoed command, wherever it is
            if l.rstrip().endswith(line.rstrip()):
                lines = lines[i + 1:]
                break
        out = "\n".join(lines).strip("\n")
        if refused is not None:
            raise Unexpected(f"{line!r} asked {refused!r}: answered 'no'")
        if timed_out:
            raise CmdTimeout(f"{line!r} didn't end in {timeout:.0f} s")
        if stopped:
            raise Interrupted(f"Ctrl-C during {line!r}")
        return out, yes


# --- the run -----------------------------------------------------------------------------------

class CardBench:
    def __init__(self, args, board, host, io=None):
        self.a = args
        self.board_name = board["name"]
        self.host = host
        self.serial = parse_serial(args.card)
        self.stop = False
        self.t = Transcript()
        self.io = io or Board(host, self.t, {"idle": args.idle_question}, lambda: self.stop)
        self.info = {}
        self.default_khz = None         # the board's own clock
        self.default_arg = "default"    # and `clocks sd`'s word for it
        self.touched = False
        self.runs = []                      # one dict for each bench run
        self.fmt_s = None                   # the format's own time (s), or None
        self.fmt_wall_s = None
        self.final = None                   # (clean?, why, info) after the last sd info
        self.card_dir = None
        self.log_path = None
        self.problems = []
        self.hard_stop = False

    def say(self, text):
        out_line(f"[{time.strftime('%H:%M:%S')}] {text}")

    def cmd(self, line, timeout=SHORT_S, allow=None, honor_stop=True):
        self.say(f"> {line}")
        return self.io.cmd(line, timeout, allow, honor_stop)

    def slot_ok(self):
        why, definite = boardio.slot_holder_answer(self.a.who, self.board_name, timeout=20)
        if why and definite:
            raise Failed(f"the slot: {why}")

    def check_stop(self):
        if self.stop:
            raise Interrupted("between steps")

    # step 1
    def read_info(self):
        out, _ = self.cmd("sd info")
        info = parse_info(out)
        if info.get("unmounted"):
            raise Refused("the card is unmounted by hand (sd info shows no card): `sd mount` it "
                          "first, then run this again")
        if info.get("serial") is None:
            raise Refused("sd info shows no card id: " + scrub(out.strip()[-200:]))
        return info

    def check_serial(self, info):
        if info["serial"] != self.serial:
            raise Refused(f"the card in the board is serial {serial_text(info['serial'])} "
                          f"({info.get('name', '?')}), not {serial_text(self.serial)} "
                          "(--card): nothing was changed")

    def open_card_dir(self, info):
        name = re.sub(r"[^\w.+-]", "_", info.get("name", "?")) or "?"
        self.card_dir = os.path.join(self.a.out, f"{name}-{serial_text(info['serial'])}")
        os.makedirs(self.card_dir, exist_ok=True)
        stamp = time.strftime("%Y%m%dT%H%M%SZ", time.gmtime())
        self.log_path = os.path.join(self.card_dir, f"{stamp}.log")
        self.t.open(self.log_path)
        self.t.note(f"board {self.board_name}, card {serial_text(self.serial)}, "
                    f"format {self.a.format or 'no'}, clocks {self.a.clocks or 'default only'}, "
                    f"{self.a.mb} MB")

    def read_default_clock(self, info):
        out, _ = self.cmd("clocks")
        m = re.search(r"^sd +(default|([\d.]+) MHz) ", out, re.M)
        if not m:
            raise Refused("can't tell the board's SPI clock (`clocks` says "
                          f"{scrub(out.strip()[-100:])!r}): it couldn't be put back")
        # `clocks sd` saves: what is put back is the setting, "default" if there is none.
        self.default_arg = "default" if m[1] == "default" else m[2]
        khz = DEFAULT_KHZ if m[1] == "default" else round(float(m[2]) * 1000)
        return khz

    # step 2
    def do_format(self):
        enc = self.a.format == "encrypted"
        line = "sd format" if enc else "sd format plain"
        self.slot_ok()
        self.check_stop()
        self.touched = True
        t0 = time.monotonic()
        out, yes = self.cmd(line, self.a.timeout,
                            lambda text: format_question_ok(text, self.serial, enc))
        self.fmt_wall_s = time.monotonic() - t0
        if not yes:
            raise Failed(f"{line}: the question never came: {scrub(out[-200:])!r}")
        m = re.search(r"^formatted in (\d+(?:\.\d+)?) s", out, re.M)
        if not m:
            raise Failed(f"{line} didn't say 'formatted in': {scrub(out[-300:])!r}")
        self.fmt_s = float(m[1])
        self.say(f"formatted {self.a.format} in {self.fmt_s} s (board), {self.fmt_wall_s:.0f} s "
                 "(here, with the question)")
        # The format mounts the card and shows `sd info`; asked again, so the check is on a mount
        # of its own, not on the format's last words.
        info = parse_info(self.cmd("sd info")[0])
        if info.get("serial") != self.serial:
            raise Failed("the card after the format has another serial")
        if info.get("volume") is None or info.get("state") != "writable":
            raise Failed(f"the card didn't mount, writable, after the format: "
                         f"{card_clean(info)[1]}")
        want = "encrypted" if enc else "plain"
        if info.get("crypt") != want:
            raise Failed(f"formatted, but sd info says crypt: {info.get('crypt')} (asked {want})")
        self.info = info

    # steps 3 and 4
    def bench_run(self, khz):
        """One `sd bench`, at the clock the board has (khz None) or after `clocks sd`."""
        self.slot_ok()
        self.check_stop()
        label = "default clock" if khz is None else f"{khz} kHz"
        run = {"khz_asked": "" if khz is None else khz, "status": "FAILED: not finished",
               "res": None, "table": None, "label": label}
        self.runs.append(run)
        try:
            self.bench_at(run, khz)
        except (Failed, Interrupted, boardio.Error, OSError) as e:
            run["status"] = f"FAILED: {e or 'interrupted'}"
            raise

    def bench_at(self, run, khz):
        if khz is not None:
            out, _ = self.cmd(f"clocks sd {mhz_arg(khz)}")
            if not clock_set_ok(out, khz):
                self.fail_run(run, f"clocks sd {mhz_arg(khz)} refused: {scrub(out.strip()[:150])!r}")
                return
        out, yes = self.cmd(f"sd bench {self.a.mb}", self.a.timeout,
                            lambda text: bench_question_ok(text, self.serial))
        res = parse_result_line(out)
        run["res"], run["table"] = res, parse_table(out)
        if res:
            line = [l for l in out.splitlines() if l.startswith("sd bench: ")][-1]
            with open(os.path.join(self.card_dir, "results.txt"), "a") as f:
                f.write(line + "\n")
        if res and khz is not None and res.get("khz") and int(res["khz"]) != khz:
            # the divider gives 150 MHz / even numbers only, rounded down
            run["label"] = f"{khz} kHz (ran at {res['khz']})"
            self.say(f"asked for {khz} kHz; the card ran at {res['khz']} kHz")
        why = result_problem(res)
        if res is None:
            why = f"no result line: {scrub(out.strip()[-150:])!r}"
        elif not yes and res.get("enc") != "plain":
            # a plain card's bench asks nothing (sd_bench.c); any other card must have asked
            why = f"no bench question to answer: {scrub(out.strip()[-150:])!r}"
        else:
            psn = res.get("cid_psn")
            try:
                same = psn is not None and int(psn, 16) == self.serial
            except ValueError:
                same = False
            if not same:
                why = f"the bench ran on card {psn}, not {self.a.card}"
        if why:
            self.fail_run(run, why)
        else:
            run["status"] = "ok"
            self.say(f"bench at {run['label']}: ok")

    def fail_run(self, run, why):
        run["status"] = f"FAILED: {why}"
        self.problems.append(f"{run['label']}: {why}")
        self.say(f"bench at {run['label']}: FAILED: {why}")

    def write_rows(self):
        os.makedirs(self.a.out, exist_ok=True)
        for run in self.runs:
            fmt_s = self.fmt_s if self.a.format else None
            row = csv_row(self.board_name, self.info, run["res"], run["table"], run["khz_asked"],
                          self.a.format, fmt_s, run["status"])
            append_csv(os.path.join(self.a.out, "all.csv"), row)

    # step 5 and 6, whatever happened
    def restore(self):
        """The clock back to the board's own, then `sd mount` and `sd info`. A card job that still
        holds the card (a format that can't be stopped) is waited for."""
        if not self.io.alive():
            self.io.connect()
        busy = re.compile(r"the card is in use|core 1 is running|card is held")

        def retry(line):
            deadline = time.monotonic() + self.a.restore_wait
            while True:
                out, _ = self.cmd(line, honor_stop=False)
                if not busy.search(out) or time.monotonic() >= deadline:
                    return out
                self.say(f"{line}: the card is busy, trying again in {self.a.restore_poll:g} s")
                time.sleep(self.a.restore_poll)

        if self.default_khz:
            try:
                out = retry(f"clocks sd {self.default_arg}")
                if not clock_set_ok(out, self.default_khz):
                    self.problems.append(f"the clock wasn't put back to {self.default_khz} kHz: "
                                         f"{scrub(out.strip()[:150])!r}")
            except Exception as e:  # still mount: an unmounted card is worse than a slow one
                self.problems.append(f"the clock wasn't put back: {e}")
        retry("sd mount")
        out, _ = self.cmd("sd info", honor_stop=False)
        info = parse_info(out)
        ok, why = card_clean(info)
        self.final = (ok, why, info)
        if self.a.swap:
            out, _ = self.cmd("sd unmount", honor_stop=False)
            if "safe to remove" in out:
                self.say("unmounted: safe to swap the card")
            else:
                self.problems.append(f"the card wasn't unmounted for the swap: {scrub(out.strip()[:150])!r}")
        if not ok:
            self.problems.append(f"the card at the end: {why}")

    def go(self):
        status = 1
        try:
            self.say(f"board {self.board_name} ({self.host}), card {serial_text(self.serial)}")
            self.io.connect()
            self.info = self.read_info()
            self.check_serial(self.info)
            self.open_card_dir(self.info)
            self.default_khz = self.read_default_clock(self.info)
            self.say(f"card {self.info.get('name')} {serial_text(self.serial)}, "
                     f"{self.info.get('size_mb')} MB, SPI clock {self.default_khz} kHz")
            if self.a.no_default and self.a.clock_list == [self.default_khz]:
                raise Refused(f"--no-default with --clocks {self.default_khz} only: that is the "
                              "board's own clock, the default run: drop --no-default")
            if self.a.format:
                self.do_format()
            self.slot_ok()
            self.touched = True
            out, _ = self.cmd("sd unmount")
            if "unmounted" not in out:
                raise Failed(f"sd unmount: {scrub(out.strip()[:150])!r}")
            if not self.a.no_default:
                self.bench_run(None)
            for khz in self.a.clock_list:
                # the default's own run was the first; under --no-default there was none
                if self.a.no_default or khz != self.default_khz:
                    self.bench_run(khz)
            status = 1 if self.problems else 0
        except Refused as e:
            self.say(f"refused: {e}")
            status = 2
        except Interrupted:
            self.problems.append("interrupted (Ctrl-C)")
            self.say("interrupted")
        except KeyboardInterrupt:
            self.hard_stop = True
            self.problems.append("a second Ctrl-C: the card was not put back")
        except (Failed, boardio.Error, OSError) as e:
            self.problems.append(str(e))
            self.say(f"FAILED: {e}")
        finally:
            status = self.finish(status)
        return status

    def finish(self, status):
        slot_lost = False
        if self.touched and not self.hard_stop:
            try:
                why, definite = boardio.slot_holder_answer(self.a.who, self.board_name, timeout=20)
                slot_lost = bool(why and definite)
                if slot_lost:
                    self.problems.append(f"the slot is no longer ours, so the card was left "
                                         f"as it is: {why}")
                else:
                    self.restore()
            except KeyboardInterrupt:
                self.hard_stop = True
                self.problems.append("a second Ctrl-C while putting the card back")
            except (Failed, boardio.Error, OSError) as e:
                self.problems.append(f"putting the card back failed: {e}")
        if self.touched and (self.hard_stop or self.final is None):
            self.say("the card may be left unmounted or at another clock: on the board, "
                     f"`clocks sd {self.default_arg}` and `sd mount`")
        try:
            self.io.close()
        except OSError:
            pass
        if self.card_dir and self.runs:
            try:
                self.write_rows()
            except OSError as e:
                self.problems.append(f"the rows weren't all written: {e}")
        self.t.close()
        if self.t.error:
            self.problems.append(f"the log is cut short: {self.t.error}")
        if self.card_dir:
            self.summary()
        return 2 if status == 2 else (1 if self.problems else 0)

    def summary(self):
        i = self.info
        out_line(f"\ncard {i.get('name', '?')} {serial_text(self.serial)}, {i.get('size_mb', '?')} MB, "
              f"on {self.board_name}; default SPI clock {self.default_khz} kHz")
        if self.a.format:
            fs = "not finished" if self.fmt_s is None else f"{self.fmt_s} s on the board"
            out_line(f"  format {self.a.format}: {fs}")
        for run in self.runs:
            res, table = run["res"] or {}, run["table"] or {}
            if run["status"] != "ok":
                out_line(f"  {run['label']:>14}: {run['status']}")
                continue

            def v(key, what="mbps"):
                return table.get(key, {}).get(what, "?")
            out_line(f"  {run['label']:>14} (khz={res.get('khz')}): seq write 1 MB {v('seq_w_1m')}, "
                     f"seq read 1 MB {v('seq_r_1m')}, rand write 4 KB {v('rnd_w_4k')} "
                     f"(p99 {v('rnd_w_4k', 'p99_us')} us), rand read 4 KB {v('rnd_r_4k')} MB/s")
        if self.final:
            ok, why, info = self.final
            out_line(f"  card at the end: {'mounted, writable, 0 errors since init' if ok else why}"
                     f" (since boot: {info.get('boot_failed')} failed, {info.get('boot_retried')} "
                     f"retried, {info.get('boot_timeouts')} timeouts)")
        for p in self.problems:
            out_line(f"  PROBLEM: {p}")
        out_line(f"  log {self.log_path or 'not written'}\n  csv {os.path.join(self.a.out, 'all.csv')}")


def parse_clocks(text):
    """--clocks: kHz values separated by commas or spaces, each one `clocks sd` takes
    (1 to 75 MHz, in tenths). Returns (list, None) or (None, why)."""
    out = []
    for w in re.split(r"[,\s]+", text.strip()) if text and text.strip() else []:
        if not w.isdigit() or not CLOCK_MIN_KHZ <= int(w) <= CLOCK_MAX_KHZ \
                or int(w) % 100:
            return None, (f"--clocks: {w!r} is not a multiple of 100 kHz from {CLOCK_MIN_KHZ} to "
                          f"{CLOCK_MAX_KHZ} (`clocks sd` takes 1 to 75 MHz, in tenths)")
        if int(w) not in out:
            out.append(int(w))
    return out, None


def parse_args(argv=None):
    ap = argparse.ArgumentParser(description="Benchmark one SD card on a dev board over SSH.")
    ap.add_argument("--who", help="your name in the board slot (tools/board/lock.sh): required")
    ap.add_argument("--board", help="the board's name in boards.conf (default: its one shared board)")
    ap.add_argument("--card", help="the card's serial as `sd info` prints it (0x00005948): required; "
                    "the run stops unless the card in the board has it")
    ap.add_argument("--format", choices=("plain", "encrypted"),
                    help="format the card first (erases all of it)")
    ap.add_argument("--clocks", default="", help="more SPI clocks in kHz to bench at, comma "
                    "separated (1000 to 75000); each gets its own run after the default clock's")
    ap.add_argument("--no-default", action="store_true",
                    help="skip the bench at the board's own clock (only --clocks are run)")
    ap.add_argument("--swap", action="store_true",
                    help="at the end, after the mount check, unmount the card so it can be swapped")
    ap.add_argument("--mb", type=int, default=64, help="MB the bench writes (default 64)")
    ap.add_argument("--out", default="~/slop/card-bench", help="where the results go "
                    "(default ~/slop/card-bench)")
    ap.add_argument("--timeout", type=float, default=LONG_S, help=argparse.SUPPRESS)
    ap.add_argument("--idle-question", type=float, default=IDLE_QUESTION_S, help=argparse.SUPPRESS)
    ap.add_argument("--restore-wait", type=float, default=RESTORE_WAIT_S, help=argparse.SUPPRESS)
    ap.add_argument("--restore-poll", type=float, default=10.0, help=argparse.SUPPRESS)
    return ap.parse_args(argv)


def main(argv=None):
    a = parse_args(argv)
    if not a.who:
        print("card-bench: --who is required: the name you hold the board's slot under",
              file=sys.stderr)
        return 2
    if not a.card or parse_serial(a.card) is None:
        print("card-bench: --card is required, as `sd info` prints the serial (0x00005948)",
              file=sys.stderr)
        return 2
    if not 1 <= a.mb <= 4096:
        print("card-bench: --mb is 1 to 4096", file=sys.stderr)
        return 2
    a.clock_list, why = parse_clocks(a.clocks)
    if not why and a.no_default and not a.clock_list:
        why = "--no-default needs --clocks: there would be nothing to bench"
    if why:
        print(f"card-bench: {why}", file=sys.stderr)
        return 2
    a.out = os.path.expanduser(a.out)
    why = check_csv_header(os.path.join(a.out, "all.csv"))
    if why:
        print(f"card-bench: {why}", file=sys.stderr)
        return 2
    board, host, why = boardio.pick_target(a.board, None)
    if why:
        print(f"card-bench: {why}", file=sys.stderr)
        return 2
    why = boardio.slot_holder_check(a.who, board["name"], timeout=20)
    if why:
        print(f"card-bench: {why}", file=sys.stderr)
        return 2
    run = CardBench(a, board, host)

    def on_sigint(*_):
        if run.stop:
            raise KeyboardInterrupt
        run.stop = True
        out_line("card-bench: Ctrl-C: asking the running command to stop, then putting the card "
                 "back (again: at once)", err=True)
    signal.signal(signal.SIGINT, on_sigint)
    signal.signal(signal.SIGTERM, on_sigint)  # TaskStop / kill: put the card back too
    signal.signal(signal.SIGHUP, on_sigint)
    return run.go()


if __name__ == "__main__":
    sys.exit(main())
