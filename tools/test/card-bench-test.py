#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of tools/board/card-bench.py without a board: its readers on the lines of a real board's
# transcript (tools/test/card-bench-fixtures/), and whole runs against a fake board
# (tools/test/card-bench-fake-ssh.py, put first in PATH as `ssh`). The runs cover the serial
# refusal, the questions answered 'no', a clock that fails, a command that never ends and Ctrl-C:
# the default clock and the mount come back after each, and 'yes' is only ever given to the
# question that was expected. Run by tools/test/card-bench-test.sh, which sets the board slot
# files; prints one FAIL line for each failed check and exits with their number.

import concurrent.futures
import csv
import importlib.util
import os
import signal
import subprocess
import sys
import tempfile
import time
import types

root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
tool = os.path.join(root, "tools/board/card-bench.py")
fake = os.path.join(root, "tools/test/card-bench-fake-ssh.py")
fix = os.path.join(root, "tools/test/card-bench-fixtures")
sys.path.insert(0, os.path.join(root, "tools", "board"))
spec = importlib.util.spec_from_file_location("card_bench", tool)
cb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(cb)

failed = 0


def check(cond, what):
    global failed
    if not cond:
        failed += 1
        print(f"FAIL: {what}")


def read(name):
    with open(os.path.join(fix, name)) as f:
        return f.read()


# --- output that can't be written never raises ---------------------------------------------------
class Broken:
    def __init__(self, e):
        self.e = e

    def write(self, text):
        raise self.e

    def flush(self):
        raise self.e

    close = flush

    def fileno(self):
        raise ValueError("no file")


out = sys.stdout
for e in (RuntimeError("reentrant call"), OSError(5, "EIO"), ValueError("closed")):
    sys.stdout = Broken(e)
    try:
        cb.out_line("x")
        raised = None
    except Exception as got:
        raised = got
    finally:
        sys.stdout = out
    check(raised is None, f"out_line raised {raised!r}")

# a log on a full disk: every line goes on, and the run says that its log is cut short
t = cb.Transcript()
with open("/dev/full", "w") as full:
    t.f = full
    try:
        t.note("a line")
        t.feed("more\n")
        t.close()
        raised = None
    except Exception as got:
        raised = got
    check(raised is None and "No space" in (t.error or ""), f"a full disk: raised {raised!r}, error {t.error!r}")
    try:
        full.close()                        # what it still holds fails again
    except OSError:
        pass

# the output directory can't be made (a file has its name): the run ends with its problems and exit 1
class NoIo:
    def close(self):
        pass


with tempfile.NamedTemporaryFile() as f:
    cb_run = cb.CardBench(types.SimpleNamespace(card="0x00005948", out=f.name, format=None, who="Alice"),
                          {"name": "dev-9"}, "nohost", NoIo())
    status = None
    try:
        cb_run.open_card_dir({"name": "SDU1", "serial": 0x5948})
        check(False, "a directory under a file")
    except OSError:
        cb_run.runs = [{"label": "default clock", "status": "FAILED: x", "res": None, "table": None, "khz_asked": ""}]
        status = cb_run.finish(1)
    check(status == 1 and any("rows weren't all written" in p for p in cb_run.problems),
          f"no output directory: {status} {cb_run.problems}")

# --- the readers, on a real transcript's lines -------------------------------------------------
info = cb.parse_info(read("info.txt"))
check(info["name"] == "SDU1" and info["serial"] == 0x5948 and info["mid"] == "0x74"
      and info["oem"] == "JE" and info["rev"] == "0.2" and info["made"] == "2015-01", f"id line: {info}")
check(info["size_mb"] == 7712 and info["clock_khz"] == 25000, f"card line: {info}")
check(info["init_failed"] == info["boot_timeouts"] == 0 and info["state"] == "writable"
      and info["volume"] == "ext4" and info["crypt"] == "encrypted", f"the other lines: {info}")
check(cb.card_clean(info) == (True, ""), "a clean card")
check(not cb.card_clean({**info, "state": "read-only"})[0], "read-only is not clean")
check(not cb.card_clean({**info, "init_retried": 2})[0], "a retry is not clean")
check(cb.parse_info("card:   unmounted by hand ('sd mount' mounts it again)\n")["unmounted"], "unmounted by hand")
check(cb.parse_serial("0x00005948") == 0x5948 and cb.parse_serial("0X5948") == 0x5948
      and cb.parse_serial("5948") is None and cb.parse_serial("0xzz") is None, "serials")

run = read("bench-run.txt")
res = cb.parse_result_line(run)
table = cb.parse_table(run)
check(res and res["v"] == "1" and res["cid_name"] == "SDU1" and res["khz"] == "25000"
      and res["enc"] == "encrypted" and res["mode"] == "free" and res["region_mb"] == "64"
      and res["region_at"] == "811008" and res["fw"] == "c156ec6d4f5f", f"result line: {res}")
check(cb.result_problem(res) is None, "a whole run has no problem")
check("run=failed" in cb.result_problem({**res, "run": "failed"}), "a failed run")
check("bad=3" in cb.result_problem({**res, "bad": "3"}), "bad sectors")
check(cb.result_problem(None) == "no result line", "no result line")
check(set(table) == {k for k, _ in cb.PATTERNS}, f"table rows: {sorted(table)}")
# The table's figures agree with the result line's (the table rounds the latencies down).
for key, t in table.items():
    check(t["mbps"] == res[f"{key}_mbps"], f"{key} MB/s: table {t['mbps']}, line {res[key + '_mbps']}")
    for what, field in (("p99_us", "p99"), ("max_us", "max")):
        exact = int(res[f"{key}_{field}"])
        slack = 0 if exact < 1000 else 100 if exact < 100000 else 1000 if exact < 1000000 else 100000
        check(0 <= exact - t[what] <= slack, f"{key} {field}: table {t[what]}, line {exact}")
check(table["seq_w_1m"]["mbps"] == "2.24" and table["seq_w_1m"]["max_us"] == 453000
      and table["seq_r_512"]["p99_us"] == 767 and table["seq_w_512"]["max_us"] == 18000, f"{table['seq_w_1m']}")
check(cb.parse_us("1.9ms") == 1900 and cb.parse_us("575us") == 575 and cb.parse_us("2.5s") == 2500000
      and cb.parse_us("x") is None, "latency words")

# The questions: the card and the kind of question have to be the expected ones.
ask_card = read("bench-question.txt").replace("serial 0x00005948", "serial 0x00005948")
bench_q = ask_card + "Benchmark the card? Type 'yes': "
check(cb.bench_question_ok(bench_q, 0x5948), "sd bench's own question")
check(not cb.bench_question_ok(bench_q, 0x1111), "the question of another card")
check(not cb.bench_question_ok(bench_q.replace("Benchmark the card?", "Erase the card?"), 0x5948),
      "another question for the card")
check(not cb.bench_question_ok(bench_q + "yes\n", 0x5948), "an answered question isn't one waiting")
check(not cb.bench_question_ok(bench_q.replace("The card: SDU1", "The card: SDU1 (a), serial 0x1, x\nThe card: SDU1"), 0x5948),
      "two cards named")
fmt_head = ("The card: SDU1 (maker 0x74, OEM JE, rev 0.2), serial 0x00005948, made 2015-01, 8.0 GB (1 sectors).\n")
enc_q = ("This erases the whole card (all partitions) and formats it as ext4,\n"
         "encrypted with a new key that this device keeps. A PC can't read it.\n" + fmt_head +
         "Erase the card? Type 'yes': ")
plain_q = ("This erases the whole card (all partitions) and formats it as ext4, not\n"
           "encrypted: anyone with the card can read it.\n" + fmt_head + "Erase the card? Type 'yes': ")
check(cb.format_question_ok(enc_q, 0x5948, True) and not cb.format_question_ok(enc_q, 0x5948, False),
      "the encrypted format's question is not the plain one's")
check(cb.format_question_ok(plain_q, 0x5948, False) and not cb.format_question_ok(plain_q, 0x5948, True),
      "the plain format's question is not the encrypted one's")
check(not cb.format_question_ok(enc_q, 0x7, True), "a format question for another card")

check([cb.mhz_arg(k) for k in (25000, 1000, 75000, 12500, 10100)] ==
      ["25", "1", "75", "12.5", "10.1"], "clocks sd's MHz word")
check(cb.parse_clocks("1001")[0] is None, "clocks sd takes tenths of a MHz only")
check(cb.parse_clocks("10000, 50000,10000") == ([10000, 50000], None), "clocks")
check(cb.parse_clocks("")[0] == [] and cb.parse_clocks("999")[0] is None
      and cb.parse_clocks("75001")[0] is None and cb.parse_clocks("fast")[0] is None, "clock limits")

# the restore's clock check: what the reply says is the clock asked, not just some clock
check(cb.clock_set_ok("sd: 18.8 MHz (asked for 20.0 MHz)\n", 20000), "asked-for form: the asked rate counts")
check(not cb.clock_set_ok("sd: 25.0 MHz (asked for 10.0 MHz)\n", 25000), "asked-for form: another asked rate")
check(not cb.clock_set_ok("sd: 25.0 MHz (asked for 125.0 MHz)\n", 25000), "asked-for form: no prefix match")
check(cb.clock_set_ok("warning: over\nsd: 37.5 MHz from the next mount ('sd mount')\n", 37500), "next-mount form")
check(not cb.clock_set_ok("sd: 12.0 MHz from the next mount ('sd mount')\n", 25000), "next-mount form: another rate")
check(not cb.clock_set_ok("sd: 125.0 MHz from the next mount\n", 25000), "next-mount form: no suffix match")
check(not cb.clock_set_ok("sd: the card is in use by sd format\n", 25000), "no clock line")

# the question is the whole prompt: a read that ends inside it isn't one
check(cb.QUESTION_RE.search("x\nErase the card? Type 'yes': ") and cb.QUESTION_RE.search("Go on? [y/N] ")
      and cb.QUESTION_RE.search("Go on? (yes/no)"), "whole prompts are questions")
check(not cb.QUESTION_RE.search("Erase the card? Type 'yes'") and not cb.QUESTION_RE.search("Erase the card? Type 'yes':")
      and not cb.QUESTION_RE.search("Erase the card? Type 'yes': yes\n") and not cb.QUESTION_RE.search("Go on? [y/"),
      "a prompt cut short, or answered, isn't a question yet")

# the CSV's latencies are the result line's exact ones; the table's when the line lacks them
exact = cb.csv_row("dev-9", info, res, table, "", None, None, "ok")
check(exact["seq_w_1m_p99_us"] == 453127 and exact["seq_w_1m_max_us"] == 453127
      and exact["seq_w_512_max_us"] == 18092 and exact["seq_r_512_p99_us"] == 767, f"exact latencies: {exact['seq_w_1m_p99_us']}")
short = {k: v for k, v in res.items() if k != "seq_w_1m_p99"}
check(cb.csv_row("dev-9", info, short, table, "", None, None, "ok")["seq_w_1m_p99_us"] == 453000
      and cb.csv_row("dev-9", info, None, table, "", None, None, "FAILED")["seq_w_1m_max_us"] == 453000,
      "the table's latency when the line has none")

r = cb.Redactor()
key = "data key: " + "ab" * 32 + "\n"
got = "".join(r.feed(key[i:i + 7]) for i in range(0, len(key), 7)) + r.flush()
check(got == "data key: <redacted>\n", f"a key in pieces: {got!r}")
check(r.feed("card id:  00ff\nroot@sos# ") == "card id:  00ff\nroot@sos# " and r.flush() == "", "other lines pass at once")
check("ab" * 8 not in cb.scrub("data key: " + "ab" * 32), "scrub")

# all.csv: one header, rows appended, another header refused
with tempfile.TemporaryDirectory() as d:
    p = os.path.join(d, "all.csv")
    check(cb.check_csv_header(p) is None, "no csv yet")
    row = cb.csv_row("dev-9", info, res, table, "", "plain", 12.3, "ok")
    cb.append_csv(p, row)
    cb.append_csv(p, cb.csv_row("dev-9", info, None, None, 10000, None, None, "FAILED: x"))
    rows = list(csv.DictReader(open(p)))
    check(len(rows) == 2 and open(p).read().count("utc,board") == 1, "csv header once")
    check(rows[0]["cid_name"] == "SDU1" and rows[0]["seq_w_1m_mbps"] == "2.24"
          and rows[0]["rnd_w_4k_p99_us"] == "40959" and rows[0]["region_at"] == "811008"
          and rows[0]["enc"] == "encrypted" and rows[0]["fw"] == "c156ec6d4f5f"
          and rows[0]["format"] == "plain" and rows[0]["format_s"] == "12.3", f"row 1: {rows[0]}")
    check(rows[1]["status"] == "FAILED: x" and rows[1]["khz_asked"] == "10000"
          and rows[1]["cid_psn"] == "0x00005948" and rows[1]["seq_w_1m_mbps"] == "", f"row 2: {rows[1]}")
    check(cb.check_csv_header(p) is None, "this tool's csv can be appended to")
    with open(p, "w") as f:
        f.write("a,b\n")
    check(cb.check_csv_header(p) is not None, "another csv is refused")


# --- whole runs against the fake board ---------------------------------------------------------
tmp = tempfile.mkdtemp(prefix="card-bench-test-")
bindir = os.path.join(tmp, "bin")
os.makedirs(bindir)
with open(os.path.join(bindir, "ssh"), "w") as f:
    f.write(f'#!/bin/sh\nexec python3 -I "{fake}" "$@"\n')
os.chmod(os.path.join(bindir, "ssh"), 0o755)
base_env = {**os.environ, "PATH": bindir + os.pathsep + os.environ["PATH"]}
for k in ("SOS_BOARD_LOCK_NOW", "SOS_CONSOLE_PASSWORD"):
    base_env.pop(k, None)
if "SOS_BOARD_SLOTS" not in base_env or "SOS_BOARDS_CONF" not in base_env:
    print("FAIL: run through tools/test/card-bench-test.sh (it sets the board slot files)")
    sys.exit(1)


class Result:
    pass


def scenario(name, env=None, args=(), interrupt=False, who="Alice", card="0x00005948", broken_stdout=False):
    """Runs the tool on the fake board; returns what it left: status, output, the lines the board
    was sent, and the out directory."""
    d = os.path.join(tmp, name)
    os.makedirs(d)
    r = Result()
    r.out_dir, r.fake_log = os.path.join(d, "out"), os.path.join(d, "fake.log")
    e = {**base_env, "FAKE_STATE": os.path.join(d, "state.json"), "FAKE_LOG": r.fake_log, **(env or {})}
    cmd = ["python3", "-I", tool, "--who", who, "--board", "bench", "--card", card,
           "--out", r.out_dir, "--idle-question", "1", "--restore-wait", "8", "--restore-poll", "0.5",
           "--timeout", "60", *args]
    p = subprocess.Popen(cmd, env=e, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if interrupt:
        end = time.monotonic() + 40
        while time.monotonic() < end and "ANSWER yes" not in (open(r.fake_log).read() if os.path.exists(r.fake_log) else ""):
            time.sleep(0.2)
        time.sleep(1)
        if broken_stdout:       # the terminal is gone: the reader of stdout and stderr closes first
            p.stdout.close()
            time.sleep(0.5)
        p.send_signal(interrupt if isinstance(interrupt, signal.Signals) else signal.SIGINT)
    try:
        if broken_stdout:
            p.wait(timeout=120)
            r.output = ""
        else:
            r.output, _ = p.communicate(timeout=120)
    except subprocess.TimeoutExpired:
        p.kill()
        p.wait()
        r.output = getattr(r, "output", "") + "\n(killed by the test)"
    r.status = p.returncode
    r.sent = open(r.fake_log).read().splitlines() if os.path.exists(r.fake_log) else []
    return r


def commands(r):
    """What the board was sent, without the answers."""
    return [l for l in r.sent if not l.startswith(("ANSWER", "CTRL-C")) and l != "logout"]


def ends_restored(r, clock="clocks sd default"):
    c = commands(r)
    return c[-3:] == [clock, "sd mount", "sd info"]


def card_dir(r):
    ds = [x for x in os.listdir(r.out_dir)] if os.path.isdir(r.out_dir) else []
    ds = [x for x in ds if x != "all.csv"]
    return os.path.join(r.out_dir, ds[0]) if len(ds) == 1 else None


def rows(r):
    p = os.path.join(r.out_dir, "all.csv")
    return list(csv.DictReader(open(p))) if os.path.exists(p) else []


plan = {
    "good": dict(args=["--format", "encrypted", "--clocks", "10000,12500,25000"]),
    "plain": dict(args=["--format", "plain", "--mb", "16"]),
    "serial": dict(env={"FAKE_SERIAL": "0x00001111"}, args=["--format", "encrypted"]),
    "ask-serial": dict(env={"FAKE_ASK_SERIAL": "0x00009999"}),
    "ask-format": dict(env={"FAKE_ASK_SERIAL": "0x00009999"}, args=["--format", "plain"]),
    "other-question": dict(env={"FAKE_BENCH_QUESTION": "Wipe the whole card? Type 'yes': "}),
    "idle-question": dict(env={"FAKE_IDLE_QUESTION": "1"}),
    "bad-clock": dict(env={"FAKE_FAIL_CLOCK": "10000"}, args=["--clocks", "10000,50000"]),
    "hang": dict(env={"FAKE_HANG": "1"}, args=["--timeout", "4", "--clocks", "10000"]),
    "ctrl-c": dict(env={"FAKE_HANG": "1"}, interrupt=True, args=["--clocks", "10000"]),
    "busy": dict(env={"FAKE_BUSY_MOUNTS": "2"}),
    "wrong-kind": dict(env={"FAKE_FORMAT_CRYPT": "plain"}, args=["--format", "encrypted"]),
    "unmounted": dict(env={"FAKE_UNMOUNTED": "1"}),
    "bench-psn": dict(env={"FAKE_BENCH_PSN": "0x00007777"}),
    "no-default": dict(args=["--no-default", "--clocks", "10000", "--swap"]),
    "no-default-own": dict(args=["--no-default", "--clocks", "25000"]),
    "no-default-both": dict(args=["--no-default", "--clocks", "25000,10000"]),
    "clock-back": dict(env={"FAKE_SPEED_WRONG": "default:12000"}),
    "split-question": dict(env={"FAKE_SPLIT_QUESTION": "1"}, args=["--format", "plain", "--mb", "16"]),
    "hup": dict(env={"FAKE_HANG": "1"}, interrupt=signal.SIGHUP, broken_stdout=True, args=["--clocks", "10000"]),
    "term": dict(env={"FAKE_HANG": "1"}, interrupt=signal.SIGTERM, broken_stdout=True, args=["--clocks", "10000"]),
    "term-ok": dict(env={"FAKE_HANG": "1"}, interrupt=signal.SIGTERM, args=["--clocks", "10000"]),
}
# Each holds the slot as Alice (lock.sh take, below); the runs are independent: side by side.
lock = os.path.join(root, "tools/board/lock.sh")
subprocess.run([lock, "take", "--who", "Alice", "--expect", "10", "--note", "t", "--board", "bench"], env=base_env,
               capture_output=True, check=True)
with concurrent.futures.ThreadPoolExecutor(max_workers=len(plan)) as ex:
    futs = {n: ex.submit(scenario, n, **kw) for n, kw in plan.items()}
    R = {n: f.result() for n, f in futs.items()}

# the whole run: format, three clocks (the default's among them: run once), results kept
r = R["good"]
check(r.status == 0, f"good run: status {r.status}: {r.output[-600:]}")
c = commands(r)
check(c[:3] == ["sd info", "clocks", "sd format"] and "sd format plain" not in c, f"good run's start: {c[:5]}")
check(c[3:6] == ["sd info", "sd unmount", "sd bench 64"], f"good run's middle: {c[3:8]}")
check(c[6:] == ["clocks sd 10", "sd bench 64", "clocks sd 12.5", "sd bench 64", "clocks sd default", "sd mount", "sd info"],
      f"good run's clocks (25000 is the default: no run of its own), then back: {c[6:]}")
check(r.sent.count("ANSWER yes") == 4 and "ANSWER no" not in r.sent, f"answers: {r.sent}")
d = card_dir(r)
check(d and os.path.basename(d) == "SDU1-0x00005948", f"card dir: {d}")
logs = [x for x in os.listdir(d) if x.endswith(".log")] if d else []
check(len(logs) == 1 and logs[0].endswith("Z.log") and len(logs[0]) == len("20261221T000000Z.log"), f"log name: {logs}")
text = open(os.path.join(d, logs[0])).read() if logs else ""
for want in ("data key: <redacted>", "Benchmark the card? Type 'yes': yes", "seq write 1 MB", "sd bench: v=1",
             "Erase the card? Type 'yes': yes"):
    check(want in text, f"the transcript has {want!r}")
check("abab" not in text, "the transcript has no key")
lines = open(os.path.join(d, "results.txt")).read().splitlines() if d else []
check(len(lines) == 3 and all(l.startswith("sd bench: v=1 ") for l in lines), f"results.txt: {len(lines)} lines")
rs = rows(r)
check([x["khz_asked"] for x in rs] == ["", "10000", "12500"] and [x["khz"] for x in rs] == ["25000", "10000", "12500"]
      and all(x["status"] == "ok" and x["format"] == "encrypted" and x["format_s"] == "12.3" for x in rs)
      and rs[0]["seq_w_1m_mbps"] == "2.24" and rs[0]["rnd_w_4k_max_us"] == "67239", f"csv: {rs}")
check("format encrypted: 12.3 s" in r.output and "mounted, writable, 0 errors since init" in r.output
      and "SDU1 0x00005948" in r.output, f"summary: {r.output[-700:]}")

r = R["plain"]
check(r.status == 0 and commands(r)[:3] == ["sd info", "clocks", "sd format plain"]
      and "sd bench 16" in commands(r) and ends_restored(r), f"plain format: {r.status} {commands(r)}")

# a different card in the board: refused after `sd info`, nothing sent, nothing written
r = R["serial"]
check(r.status == 2 and "not 0x00005948" in r.output and "0x00001111" in r.output, f"serial mismatch: {r.status} {r.output[-300:]}")
check(commands(r) == ["sd info"], f"serial mismatch: only sd info was sent: {commands(r)}")
check(not os.path.exists(r.out_dir), "serial mismatch: nothing written")

# a question about another card, or another question: 'no', stop, put the card back
for name in ("ask-serial", "other-question", "idle-question"):
    r = R[name]
    check(r.status == 1 and "ANSWER no" in r.sent and "ANSWER yes" not in r.sent,
          f"{name}: status {r.status}, sent {r.sent}: {r.output[-300:]}")
    check(ends_restored(r) and commands(r).count("sd bench 64") == 1, f"{name}: stopped, clock and mount back: {commands(r)}")
    check([x["status"].startswith("FAILED") for x in rows(r)] == [True], f"{name}: the run is on record as failed")
r = R["ask-format"]
check(r.status == 1 and "ANSWER yes" not in r.sent and "ANSWER no" in r.sent and "sd unmount" not in r.sent
      and ends_restored(r), f"a format question about another card: {r.status} {r.sent}")

r = R["bad-clock"]
rs = rows(r)
check(r.status == 1 and [x["khz_asked"] for x in rs] == ["", "10000", "50000"]
      and rs[1]["status"].startswith("FAILED") and "run=failed" in rs[1]["status"] and rs[2]["status"] == "ok"
      and rs[0]["status"] == "ok" and ends_restored(r), f"a clock that fails: {r.status} {[x['status'] for x in rs]} {commands(r)}")
check("PROBLEM: 10000 kHz" in r.output, "the failed clock is in the summary")

r = R["hang"]
check(r.status == 1 and "CTRL-C" in r.sent and ends_restored(r) and "clocks sd 10" not in r.sent
      and [x["status"].startswith("FAILED") for x in rows(r)] == [True], f"a bench that never ends: {r.status} {r.sent} {r.output[-300:]}")

r = R["ctrl-c"]
check(r.status == 1 and "CTRL-C" in r.sent and ends_restored(r) and "clocks sd 10" not in r.sent
      and r.sent.count("ANSWER yes") == 1 and "interrupted" in r.output, f"Ctrl-C: {r.status} {r.sent} {r.output[-400:]}")

r = R["busy"]
check(r.status == 0 and commands(r)[-5:] == ["clocks sd default", "sd mount", "sd mount", "sd mount", "sd info"],
      f"a card still in use at the end: tried again until it mounted: {r.status} {commands(r)}")
r = R["wrong-kind"]
check(r.status == 1 and "crypt: none" in r.output.replace("crypt: plain", "crypt: none") or "asked encrypted" in r.output,
      f"a format of the other kind: {r.output[-300:]}")
check(r.status == 1 and ends_restored(r), f"a format of the other kind: restored: {commands(r)}")
r = R["unmounted"]
check(r.status == 2 and commands(r) == ["sd info"] and "unmounted by hand" in r.output, f"unmounted at the start: {r.status} {commands(r)}")

# the slot: not held, or held by someone else; nothing is sent
r = scenario("other-who", who="Bob")
check(r.status == 2 and "held by 'Alice'" in r.output and not r.sent, f"another holder: {r.status} {r.output}")
subprocess.run([lock, "release", "--who", "Alice", "--board", "bench"], env=base_env, capture_output=True)
r = scenario("free", who="Alice")
check(r.status == 2 and "is free" in r.output and not r.sent and not os.path.exists(r.out_dir), f"free slot: {r.status} {r.output}")
r = scenario("no-who", who="")
check(r.status == 2 and "--who" in r.output and not r.sent, f"no --who: {r.status} {r.output}")
r = scenario("bad-card", who="Alice", card="5948")
check(r.status == 2 and "--card" in r.output and not r.sent, f"a card without 0x: {r.status} {r.output}")
r = scenario("bad-clocks", who="Alice", args=["--clocks", "500"])
check(r.status == 2 and "--clocks" in r.output and not r.sent, f"a clock under 1 MHz: {r.status} {r.output}")

# a plain card's bench asks nothing, and is still a good run; the result line names the card
r = R["plain"]
check(r.status == 0 and "ANSWER yes" in r.sent and r.sent.count("ANSWER yes") == 1,
      f"plain: one yes (the format's), none for the bench: status {r.status}, {r.sent}")
check(all(x["status"] == "ok" for x in rows(r)), f"plain rows ok: {rows(r)}")
# a result line from another card than --card fails the run
r = R["bench-psn"]
check(r.status != 0 and "the bench ran on card 0x00007777" in r.output, f"bench-psn: {r.status} {r.output[-400:]}")

# --no-default runs only the --clocks; --swap ends with the card unmounted, after the mount check
r = R["no-default"]
c = commands(r)
check(r.status == 0 and c.count("sd bench 64") == 1 and c[-4:] == ["clocks sd default", "sd mount", "sd info", "sd unmount"]
      and "safe to swap" in r.output, f"no-default + swap: {r.status} {c} {r.output[-300:]}")
r = scenario("no-default-alone", who="Alice", args=["--no-default"])
check(r.status == 2 and "--no-default needs --clocks" in r.output and not r.sent, f"--no-default alone: {r.status} {r.output}")

# --no-default never skips a clock; its own clock alone is the default run: refused, nothing changed
r = R["no-default-own"]
check(r.status == 2 and "drop --no-default" in r.output and commands(r) == ["sd info", "clocks"]
      and not rows(r), f"--no-default with the board's own clock only: {r.status} {commands(r)} {r.output[-300:]}")
r = R["no-default-both"]
c = commands(r)
check(r.status == 0 and c.count("sd bench 64") == 2 and "clocks sd 25" in c[:8] and "clocks sd 10" in c
      and [x["khz"] for x in rows(r)] == ["25000", "10000"] and [x["khz_asked"] for x in rows(r)] == ["25000", "10000"]
      and ends_restored(r), f"--no-default with the board's own clock and another: {r.status} {c}")

# a board that says another clock than the one asked at the end: said, and exit 1
r = R["clock-back"]
check(r.status == 1 and "PROBLEM: the clock wasn't put back to 25000 kHz" in r.output
      and commands(r)[-3:] == ["clocks sd default", "sd mount", "sd info"], f"clock not put back: {r.status} {r.output[-400:]}")

# a question that arrives in two reads waits for its end: one 'yes' for the format, none 'no'
r = R["split-question"]
check(r.status == 0 and "ANSWER no" not in r.sent and r.sent.count("ANSWER yes") == 1 and ends_restored(r),
      f"a split question: {r.status} {r.sent} {r.output[-300:]}")

# SIGHUP and SIGTERM with stdout and stderr gone: the command stops, the clock and mount come back,
# the exit is 1 (not Python's 120 for a stdout that can't be flushed)
for name in ("hup", "term"):
    r = R[name]
    check(r.status == 1 and "CTRL-C" in r.sent and ends_restored(r) and "clocks sd 10" not in r.sent
          and [x["status"].startswith("FAILED") for x in rows(r)] == [True],
          f"{name} with a broken stdout: {r.status} {r.sent}")
r = R["term-ok"]
check(r.status == 1 and "CTRL-C" in r.sent and ends_restored(r) and "interrupted" in r.output,
      f"SIGTERM: {r.status} {r.sent} {r.output[-300:]}")

subprocess.run(["rm", "-rf", tmp])
if failed == 0:
    print("card-bench: all passed")
sys.exit(min(failed, 100))

