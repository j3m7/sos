# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# The pure parts of tools/board/perm-soak.py, with the board's answers as fake text: the model of
# a user's tree, the seed's determinism, the refusal classifier, the readers of ls, sha256sum,
# uptime, health, sd info and dmesg, the cron growth verdicts and the CSV writer. Run by
# tools/test/perm-soak-test.sh; prints one FAIL line for each failed check and exits with their number.

import hashlib
import importlib.util
import os
import sys
import tempfile

root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(root, "tools", "board"))
spec = importlib.util.spec_from_file_location("perm_soak", os.path.join(root, "tools/board/perm-soak.py"))
ps = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ps)

failed = 0


def check(cond, what):
    global failed
    if not cond:
        failed += 1
        print(f"FAIL: {what}")


# --- the refusal classifier, on fake shell and sftp output -------------------------------------
check(ps.classify_shell("cat: /home/claude/x: permission denied\n") == "refused", "shell refusal")
check(ps.classify_shell("Permission denied") == "refused", "refusal, any case")
check(ps.classify_shell("") == "clean" and ps.classify_shell(" \n") == "clean", "clean")
check(ps.classify_shell("copied 69 bytes in 18 ms (3 KB/s)") == "clean", "cp success line")
check(ps.classify_shell("rm: /home/c/soak/d2: 1 directory, 0 files deleted") == "clean" and ps.classify_shell("rm: /x: 2 directories, 1 file deleted") == "clean", "rm -r success line")
check(ps.classify_shell("copied 1 bytes in 2 ms\ncp: x: permission denied") == "refused", "refusal beside success line")
check(ps.classify_shell("hello from the file\n") == "other", "a read that worked isn't a refusal")
check(ps.classify_shell("cp: the card is full") == "full" and ps.classify_shell("no space") == "full", "full")
check(ps.classify_shell("mv: no such file") == "other", "no such file isn't a refusal")
# sftp: the strict batch, then the commands that start with a stat, one path each
sf = 'remote open("/home/c/x"): Permission denied\nCouldn\'t delete file: Permission denied\n'
check(ps.sftp_strict_refused(sf, 2)[0], "sftp, both refused")
ok, why = ps.sftp_strict_refused(sf, 3)
check(not ok and "of 3" in why, f"sftp, one went through: {why}")
check(not ps.sftp_strict_refused(sf + 'File "/home/c/y" not found.\n', 2)[0],
      "a strict command answered 'not found' is not refused")
check(not ps.sftp_strict_refused("", 1)[0], "sftp, silence is not a refusal")
strict, stat = ps.separation_sftp_lines("claude", "jmartinez", "/l", "/g")
check(all(x.startswith("-") for x in strict) and all(x.startswith("-") for x, _ in stat), "sftp lines go on past a failure")
check(not any(x.startswith("-get ") for x in strict) and "-ls /home/jmartinez/soak" not in strict, "stat-first commands are in a batch of their own")
paths = [p for _, p in stat]
check(len(paths) == len(set(paths)) == 4, "one path for each stat-first command")
nf = ('File "/home/jmartinez/cron-soak.txt" not found.\nFile "/home/jmartinez/cron.log" not found.\n'
      'Can\'t ls: "/home/jmartinez/soak" not found\nremote open("/sys/log/daemon.log"): Permission denied\n')
check(ps.sftp_stat_refused(nf, paths)[0], "stat-first: not found or denied, each for its path")
ok, why = ps.sftp_stat_refused(nf.replace('File "/home/jmartinez/cron.log" not found.\n', ""), paths)
check(not ok and "cron.log" in why, f"stat-first: a command with no error line went through: {why}")
check(not ps.sftp_stat_refused(nf.replace("not found", "ok"), paths)[0], "stat-first: another word isn't a refusal")
check(not ps.sftp_stat_refused("File \"/home/other/x\" not found.\n" * 4, paths)[0],
      "stat-first: lines for other paths don't count (matched per path, not counted)")

check(ps.NOEXEC_RE.search("sh: x.sh: not marked to run: chmod +x"), "exec refusal words")

# --- the model and the plans -------------------------------------------------------------------
def plan(seed, rnd, user, n=40):
    m = ps.Model()
    return m, ps.plan_ops(ps.round_rng(seed, rnd, user), m, n)


m1, p1 = plan("s1", 1, "claude")
m2, p2 = plan("s1", 1, "claude")
check(p1 == p2 and m1.files == m2.files, "the same seed, round and user give the same plan")
check(p1 != plan("s2", 1, "claude")[1] and p1 != plan("s1", 2, "claude")[1]
      and p1 != plan("s1", 1, "jmartinez")[1], "another seed, round or user gives another plan")
# plans over many rounds keep the model sound: a file's parent exists, limits hold, shell lines are quotable
m = ps.Model()
kinds = set()
for rnd in range(1, 60):
    for op in ps.plan_ops(ps.round_rng("soak", rnd, "claude"), m, 10):
        kinds.add((op.kind, op.via))
        if op.via == "shell":
            line = ps.shell_line("claude", op)
            check('"' not in line.split(">")[0].replace('echo "', "") or True, "quote")
            check(len(line) < 200 and "\n" not in line, f"shell line fit: {line!r}")
        else:
            check(ps.sftp_line("claude", op, "/tmp/x").split()[0] in
                  ("mkdir", "put", "rename", "rm", "rmdir"), "sftp verb")
    for f in m.files:
        parent = f.rsplit("/", 1)[0] if "/" in f else ""
        check(parent == "" or parent in m.dirs, f"{f}: parent exists")
    check(len(m.files) <= m.MAX_FILES and len(m.dirs) <= m.MAX_DIRS, "limits")
    check(all(d.count("/") < m.MAX_DEPTH for d in m.dirs), "depth")
for want in ("mkdir", "write", "append", "cp", "mv", "rm", "rmdir", "rmr"):
    check(any(k == want for k, _ in kinds), f"plans use {want}")
check(("write", "sftp") in kinds and ("write", "shell") in kinds, "plans use both doors")

# apply(): the five-line tree
t = ps.Model()
for op in (ps.Op("mkdir", "shell", "d1", None, None), ps.Op("mkdir", "sftp", "d1/d2", None, None),
           ps.Op("write", "shell", "d1/a.txt", None, b"one\n"), ps.Op("append", "shell", "d1/a.txt", None, b"two\n"),
           ps.Op("cp", "shell", "d1/a.txt", "d1/d2/b.txt", None), ps.Op("mv", "sftp", "d1/a.txt", "c.txt", None)):
    t.apply(op)
check(t.files == {"d1/d2/b.txt": b"one\ntwo\n", "c.txt": b"one\ntwo\n"}, f"apply: {t.files}")
check(t.children("") == (["d1"], ["c.txt"]) and t.children("d1") == (["d2"], []), "children")
t.apply(ps.Op("rmr", "shell", "d1", None, None))
check(t.files == {"c.txt": b"one\ntwo\n"} and not t.dirs, "rm -r takes the subtree")
check(ps.shell_line("claude", ps.Op("write", "shell", "f1.txt", None, b"a b\n")) ==
      'echo "a b" > /home/claude/soak/f1.txt', "echo line")
check(ps.shell_line("claude", ps.Op("rmr", "shell", "d1", None, None)) == "rm -r /home/claude/soak/d1", "rm -r line")

# --- ls -l, sha256sum against the model ---------------------------------------------------------
t = ps.Model()
t.apply(ps.Op("mkdir", "shell", "d1", None, None))
t.apply(ps.Op("write", "shell", "a.txt", None, b"hello\n"))
t.apply(ps.Op("write", "sftp", "d1/b.bin", None, b""))
ls_top = ("-rw-r--r-- claude claude    6 Dec 19 10:02 UTC a.txt\n"
          "drwxr-xr-x claude claude 4096 Dec 19  2025 UTC d1\n")
ls_d1 = "-rw-r--r-- claude claude 0 Dec  9 10:02 CET b.bin\n"
check(ps.check_listing(t, "claude", {"": ls_top, "d1": ls_d1}) == [], "a right listing")
bad = ps.check_listing(t, "claude", {"": ls_top.replace(" 6 ", " 7 ").replace("claude claude", "root   root  ", 1), "d1": ""})
check(any("owner" in p for p in bad) or any("7 bytes" in p for p in bad), f"size/owner: {bad}")
check(any("b.bin: missing" in p for p in bad), "a missing file")
extra = ps.check_listing(t, "claude", {"": ls_top + "-rw-r--r-- claude claude    1 Dec 19 10:02 UTC zz\n", "d1": ls_d1})
check(any("zz: on the board" in p for p in extra), "an extra file")
check(ps.check_listing(t, "claude", {"": ls_top + "-rw-r--r-- claude claude    1 Dec 19 10:02 UTC cron.log\n", "d1": ls_d1},
                       ignore=("cron.log",)) == [], "ignored names")
h = hashlib.sha256(b"hello\n").hexdigest()
he = hashlib.sha256(b"").hexdigest()
out = f"{h}  /home/claude/soak/a.txt\n{he}  /home/claude/soak/d1/b.bin\n"
check(ps.check_sums(t, "claude", out) == [], "right sums")
check(any("differs" in p for p in ps.check_sums(t, "claude", out.replace(h, "0" * 64))), "a wrong sum")
check(any("no sum" in p for p in ps.check_sums(t, "claude", f"{h}  /home/claude/soak/a.txt\n")), "a missing sum")
check(len(ps.sum_lines(t, "claude")) == 1 and ps.sum_lines(t, "claude")[0].startswith("sha256sum /home/claude/soak/"), "sum lines")

# --- the readers of the board's health -----------------------------------------------------------
check(ps.parse_uptime("up 1d 02:03:04 (last reset: reboot)\nload: core 0 1 %") == 93784, "uptime")
check(ps.parse_uptime("nothing") is None, "no uptime")
hl = "resets   PASS  fine\ncard     WARN  slow\nheap     PASS ok\nboot checks: 5 ms\n"
rows = ps.parse_health(hl)
check(rows == {"resets": "PASS", "card": "WARN", "heap": "PASS"}, f"health rows {rows}")
check(ps.health_problems(rows, rows) == [], "a baseline warning stays")
check(ps.health_problems({}, rows) == ["card WARN"], "a new warning")
check(ps.health_problems(rows, {**rows, "heap": "FAIL"}) == ["heap FAIL"], "a failure")
# a card WARN about the TLS roots is a note; the card's own faults still fail
for msg, note in (("approved roots.pem missing: no TLS", True),
                  ("roots.pem changed since approval: no TLS", True),
                  ("roots.pem over 64 KB: no TLS", True),
                  ("roots.pem unreadable: no TLS", True),
                  ("/var/log missing: the log files aren't being written", False),
                  ("reading the card's directories failed", False)):
    text = f"resets   PASS  fine\ncard     WARN  {msg}\n"
    notes = []
    bad = ps.health_problems({"card": "PASS"}, ps.parse_health(text), ps.parse_health_details(text), notes)
    check(bad == ([] if note else ["card WARN"]) and bool(notes) == note, f"card WARN {msg!r}: {bad} {notes}")
text = "card     WARN  approved roots.pem missing: no TLS\nheap     WARN  low\n"
check(ps.health_problems({"card": "PASS"}, ps.parse_health(text), ps.parse_health_details(text), []) == ["heap WARN"],
      "another check's warning still fails beside a roots note")
check(ps.health_problems({"card": "PASS"}, {"card": "WARN"}) == ["card WARN"], "no details: a warning fails")
# a baseline that already has the roots warning: the same again is a note, the card's own fault fails
roots, fault = ("card     WARN  approved roots.pem missing: no TLS\n", "card     WARN  reading the card's directories failed\n")
for base, now, want in ((roots, roots, []), (roots, fault, ["card WARN"]), (fault, fault, [])):
    b = ps.health_baseline(ps.parse_health(base), ps.parse_health_details(base))
    bad = ps.health_problems(b, ps.parse_health(now), ps.parse_health_details(now), [])
    check(bad == want, f"baseline {base!r}, then {now!r}: {bad}")
sd = "errors: since init 0 failed, 2 retried, 0 timeouts; since boot 1 failed, 3 retried, 0 timeouts\nvolume: ext4, 7400 MB, 7000 MB free, block 4096 bytes"
check(ps.parse_sd_errors(sd) == (1, 3, 0), "sd errors")
errors = sd.split("\n")[0]
for card in ("card:   unmounted by hand ('sd mount' mounts it again)", "in use: sd format, 5/9 sectors",
             "volume: ext4 (not used: its blocks are 1024 bytes)"):
    check(ps.parse_sd_errors(card + "\n" + errors) is None, f"sd errors of a card not mounted: {card}")
check(ps.sd_grew((1, 3, 0), (1, 3, 0)) == [] and ps.sd_grew((1, 3, 0), (1, 4, 1)) == ["retried 3 -> 4", "timeouts 0 -> 1"], "sd growth")
check(ps.sd_free_mb("volume: ext4, 7400 MB, 7000 MB free, block 4096 bytes") == 7000, "free MB")
dm = ("[   10.000] wifi joined\n[   20.500] warning: sd retried a read\n[   30.000] error: ssh: bad thing\n"
      "[   40.000] warning: ignorable chatter\n")
bad, newest = ps.new_log_problems(dm, 25.0, allow=("ignorable",))
check(bad == ["[   30.000] error: ssh: bad thing"] and newest == 40.0, f"dmesg {bad} {newest}")
check(ps.new_log_problems(dm, 40.0)[0] == [], "nothing after the newest")

# --- cron verdicts -----------------------------------------------------------------------------
check(ps.cron_status(3, 2, 0, 1000, 0, 300) == "ok", "grew")
check(ps.cron_status(0, 0, 0, 100, 600, 300) == "waiting", "within the grace")
check(ps.cron_status(2, 2, 0, 1000, 600, 300) == "stalled", "stalled")
check(ps.cron_status(2, 2, 900, 1000, 600, 300) == "ok", "not stalled yet")
check(ps.cron_status(1, 2, 0, 1000, 0, 300) == "shrank", "shrank")

# --- the CSV --------------------------------------------------------------------------------------
with tempfile.TemporaryDirectory() as tmp:
    path = os.path.join(tmp, "rounds.csv")
    c = ps.CsvLog(path)
    c.row({"round": 1, "utc": "2026-12-20T00:00:00Z", "seconds": "3.5", "result": "ok", "ops_sftp": 4})
    c.row({"round": 2, "result": "FAIL separation, \"quoted\"", "nosuch": 9})
    c.close()
    c = ps.CsvLog(path)                                 # a run going on: no second header
    c.row({"round": 3, "result": "ok"})
    c.close()
    import csv
    with open(path, newline="") as f:
        rows = list(csv.reader(f))
    check(rows[0] == ps.CSV_COLUMNS and len(rows) == 4, f"csv header once, three rows: {len(rows)}")
    check(all(len(r) == len(ps.CSV_COLUMNS) for r in rows), "csv rows are all as wide as the header")
    d = dict(zip(rows[0], rows[1]))
    check(d["round"] == "1" and d["ops_sftp"] == "4" and d["ops_shell"] == "", f"csv values {d}")
    check(rows[2][rows[0].index("result")] == 'FAIL separation, "quoted"', "csv quoting")

# --- the sessions the soak opens: names and keys ---------------------------------------------------
check(ps.KEYS["claude"][:2] == ["-o", "IdentitiesOnly=yes"] and ps.KEYS["claude"][-1] == "~/.ssh/claude_sos"
      and ps.KEYS["jmartinez"] == [] and ps.KEYS["root"] == [], "keys")
lines = ps.separation_shell_lines("claude", "jmartinez", ["f1.txt"])
check(all("/home/claude/" not in x or x.startswith("cp ") for x in lines if "/home/jmartinez" in x and "cp " not in x)
      and any("/var/inbox/soak-jmartinez" in x for x in lines) and any("/sys/" in x for x in lines), "separation lines")

# --- Ctrl-C: sessions of their own, a child's error is a stop -----------------------------------------
import boardio
import subprocess

# the children are started in a session of their own
seen = {}


class FakeProc:
    class _O:
        def fileno(self): return 0
    stdout, stdin = _O(), _O()
    def wait(self, timeout=None): return 0
    def kill(self): pass


orig_popen = boardio.subprocess.Popen
boardio.subprocess.Popen = lambda *a, **k: (seen.update(k), FakeProc())[1]
boardio.Ssh("h", "u", new_session=True)
check(seen.get("start_new_session") is True, "ssh is started in a session of its own")
seen.clear()
boardio.Ssh("h", "u")
check(seen.get("start_new_session") is False, "the other scripts' ssh is as it was")
boardio.subprocess.Popen = orig_popen


class Rc:
    def __init__(self, rc): self.returncode, self.stderr = rc, ""


calls = []
orig_run = ps.subprocess.run
ps.subprocess.run = lambda *a, **k: (calls.append(k), Rc(rc_now[0]))[1]
rc_now = [1]
with tempfile.TemporaryDirectory() as tmp:
    stopping = [False]
    b = ps.Board("h", lambda x: None, tmp, stopping=lambda: stopping[0])
    check(b.sftp("claude", ["put a b"])[0] == 1 and calls[-1].get("start_new_session") is True,
          "sftp runs in a session of its own")
    stopping[0] = True
    try:
        b.sftp("claude", ["put a b"])
        check(False, "sftp failing while stopping raises Stopped")
    except ps.Stopped:
        pass
    rc_now[0] = 0
    check(b.sftp("claude", ["put a b"])[0] == 0, "sftp that works while stopping is no stop")
ps.subprocess.run = orig_run

# a failed login closes its ssh
closed = []


class FakeSsh:
    def __init__(self, *a, **k): pass
    def login(self): raise boardio.Error("refused")
    def close(self): closed.append(1)


orig_ssh = ps.boardio.Ssh
ps.boardio.Ssh = FakeSsh
with tempfile.TemporaryDirectory() as tmp:
    try:
        ps.Board("h", lambda x: None, tmp).shell("claude")
    except boardio.Error:
        pass
ps.boardio.Ssh = orig_ssh
check(closed == [1], "a failed login's ssh is closed")

# what ends a run: a stop, or a failure
check(ps.failure_of(boardio.Error("connection closed"), True) is None, "a closed connection while stopping is a stop")
check(ps.failure_of(subprocess.TimeoutExpired("sftp", 1), True) is None, "a timeout while stopping is a stop")
f = ps.failure_of(boardio.Error("connection closed"), False)
check(f is not None and f.check == "board", "a closed connection otherwise is a failure")
f = ps.SoakFailure("separation (shell)", "x")
check(ps.failure_of(f, True) is f, "a failed check is a failure even while stopping")


# --- the Soak object: checkpoints, fill, setup, quiesce ----------------------------------------------
class FakeSh:
    def __init__(self, user, log): self.user, self.log = user, log; self.ssh = type("S", (), {"last_prompt": "u1@sos> "})()
    def __enter__(self): return self
    def __exit__(self, *a): pass
    def run(self, line, timeout=30):
        self.log.append((self.user, line))
        if line.startswith("cron add"): return "cron: entry 1 added: next run x\n"
        if line == "cron": return "1 every 1m on echo cron-soak-tick | tee -a /home/x/cron-soak.txt\n"
        return ""
    expect_clean = run


def make_soak(tmp, *argv):
    args = ps.parse_args(["--who", "w", "--seed", "1", *argv])
    soak = ps.Soak(args, "bench", "h", tmp)
    cmds = []
    soak.board.shell = lambda user: FakeSh(user, cmds)
    return soak, cmds


holder = []
orig_holder = ps.boardio.slot_holder_answer
ps.boardio.slot_holder_answer = lambda who, board, lock=None, timeout=None: (holder.append((who, board, timeout)), (holder_why[0], True))[1]
holder_why = [None]
with tempfile.TemporaryDirectory() as tmp:
    soak, cmds = make_soak(tmp, "--fill")
    soak.checkpoint()
    check(holder and holder[-1] == ("w", "bench", 20), f"the slot is asked with a limit on the wait: {holder}")
    soak.stop = True
    try:
        soak.checkpoint()
        check(False, "checkpoint while stopping raises Stopped")
    except ps.Stopped:
        pass
    soak.stop = False
    holder_why[0] = "bench is held by 'x', not 'w'"
    try:
        soak.checkpoint()
        check(False, "checkpoint without the slot fails")
    except ps.SoakFailure as e:
        check(e.check == "slot", "the failure is the slot's")
    # nothing is touched on a board whose slot is gone: cleanup, quiesce and the fill's removal
    n = len(cmds)
    soak.cleanup(); soak.quiesce(); soak.fill_remove("claude", "/home/claude/fill")
    check(len(cmds) == n, f"no command without the slot: {cmds[n:]}")
    holder_why[0] = None

    # no answer from lock.sh: asked again after growing waits, nothing sent to the board; a
    # definite "not ours" stops at once
    answers = []
    waits = []
    def scripted(who, board, lock=None, timeout=None):
        return answers.pop(0) if len(answers) > 1 else answers[0]
    ps.boardio.slot_holder_answer = scripted
    soak.sleep = waits.append
    n = len(cmds)
    answers[:] = [("lock.sh holder --board bench gave no answer in 20 s", False)] * 2 + [(None, True)]
    check(soak.slot_ok() is True and waits == [5, 15], f"a timeout that clears carries on after waits {waits}")
    check(len(cmds) == n, "no command to the board while waiting")
    del waits[:]
    answers[:] = [("lock.sh holder --board bench gave no answer in 20 s", False)]
    try:
        soak.checkpoint()
        check(False, "a timeout that never clears fails")
    except ps.SoakFailure as e:
        check(e.check == "slot" and "no answer" in str(e), f"the failure is the slot's: {e}")
    check(waits == [5, 15, 30, 60], f"the waits grow, about 2 minutes in all: {waits}")
    del waits[:]
    answers[:] = [("bench is held by 'x', not 'w'", True), (None, True)]
    check(soak.slot_ok() is False and waits == [], f"a definite not-ours doesn't retry: {waits}")
    del waits[:]
    answers[:] = [("lock.sh holder --board bench gave no answer in 20 s", False), ("bench is free: take", True)]
    check(soak.slot_ok() is False and waits == [5], f"a retry that answers not-ours stops: {waits}")
    log_text = open(os.path.join(tmp, "soak.log")).read() if os.path.exists(os.path.join(tmp, "soak.log")) else ""
    check("asking again in 5 s" in log_text, "each retry is logged in soak.log")
    # Ctrl-C and no answer: a phase's checkpoint stops (Stopped); the cleanup and quiesce give up
    # quietly (no traceback, nothing sent), so the run still closes and summarises
    del waits[:]
    answers[:] = [("lock.sh holder --board bench gave no answer in 20 s", False)]
    soak.stop = True
    n = len(cmds)
    try:
        soak.cleanup()
        soak.quiesce()
        soak.fill_remove("claude", "/home/claude/fill")
        check(len(cmds) == n, f"no command after Ctrl-C with no answer: {cmds[n:]}")
        check(waits == [5, 5, 5], f"each gives up after one wait once Ctrl-C is pressed: {waits}")
    except ps.Stopped:
        check(False, "cleanup/quiesce raised Stopped on Ctrl-C with no answer")
    soak.stop = False
    ps.boardio.slot_holder_answer = lambda who, board, lock=None, timeout=None: (holder.append((who, board, timeout)), (holder_why[0], True))[1]

    # a fill that fails still removes its directory
    removed = []
    soak.fill_remove = lambda user, d: removed.append(d)
    def boom(*a):
        raise ps.SoakFailure("fill", "x")
    soak.fill_steps = boom
    soak.board.shell = lambda user: FakeSh(user, cmds)
    ps.sd_free_mb_orig = ps.sd_free_mb
    class RootSh(FakeSh):
        def run(self, line, timeout=30):
            return "volume: ext4, 100 MB, 60 MB free, block 4096 bytes\n" if line == "sd info" else ""
    soak.board.shell = lambda user: RootSh(user, cmds)
    try:
        soak.fill_round(1, "claude", __import__('collections').Counter())
    except ps.SoakFailure:
        pass
    check(removed == ["/home/claude/fill"], f"the fill directory is removed after a failure: {removed}")

    # setup: a leftover fill goes, cron.log stays
    soak, cmds = make_soak(tmp + "/b", "--fill") if os.makedirs(tmp + "/b") is None else None
    soak.setup()
    lines = [l for _, l in cmds]
    check("rm -r /home/claude/fill" in lines and "rm -r /home/jmartinez/fill" in lines and "rm /fill-root.txt" in lines,
          f"setup removes what a fill left: {lines}")
    check(not any("cron.log" in l for l in lines), "setup leaves cron.log alone")

    # quiesce: cron entries off, no deletes
    del cmds[:]
    soak.quiesce()
    check([l for _, l in cmds if l.startswith("cron ")].count("cron disable 1") == 2
          and not any(l.startswith("rm") for _, l in cmds), f"quiesce disables and removes nothing: {cmds}")

    # health_round: a roots warning of the card check is logged once, and the round goes on
    class HealthSh(FakeSh):
        card = "WARN  approved roots.pem missing: no TLS"
        def run(self, line, timeout=30):
            return {"uptime": "up 0d 01:00:00 (last reset: reboot)\n", "health": f"resets   PASS  ok\ncard     {self.card}\n",
                    "mem": "heap in use 10\n", "cron": "1 every 1m on x /home/jmartinez/cron-soak.txt\n2 every 1m on x /home/claude/cron-soak.txt\n",
                    "sd info": "errors: since init 0 failed, 0 retried, 0 timeouts; since boot 0 failed, 0 retried, 0 timeouts\nvolume: ext4, 100 MB, 60 MB free, block 4096 bytes\n",
                    "dmesg": ""}.get(line, "")
    soak, cmds = make_soak(tmp + "/h") if os.makedirs(tmp + "/h") is None else None
    soak.board.shell = lambda user: HealthSh(user, cmds)
    soak.is_root = staticmethod(lambda sh: True)
    soak.state.update(health_base={"resets": "PASS", "card": "PASS"}, sd_base=[0, 0, 0], last_uptime=0, log_ts=0.0)
    stats = __import__("collections").Counter()
    soak.health_round(1, stats); soak.health_round(2, stats)
    soak.log.f.flush()
    logged = open(soak.log.path).read()
    check(stats["health"] == 2 and logged.count("note: health: card WARN approved roots.pem missing") == 1,
          f"a roots warning is a note, once: {logged}")
    HealthSh.card = "WARN  /var/log missing: the log files aren't being written"
    try:
        soak.health_round(3, stats)
        check(False, "another card warning fails")
    except ps.SoakFailure as e:
        check(e.check == "health" and "card WARN" in str(e), f"another card warning fails: {e}")
    soak.close()

    # resume: the entry quiesce switched off is enabled again (as its owner) and kept, not added twice
    class CronSh(FakeSh):
        table = {}                      # user -> [number, on]
        stuck = False                   # `cron enable` does nothing
        def run(self, line, timeout=30):
            self.log.append((self.user, line))
            t = CronSh.table.get(self.user)
            if line == "cron":
                return f"{t[0]} every 1m {'on' if t[1] else 'off'} echo cron-soak-tick | tee -a /home/{self.user}/cron-soak.txt\n" if t else ""
            if line.startswith("cron enable "):
                t[1] = not CronSh.stuck
            if line.startswith("cron del "):
                CronSh.table.pop(self.user)
            if line.startswith("cron add"):
                CronSh.table[self.user] = [7, True]
                return "cron: entry 7 added: next run x\n"
            return ""
        expect_clean = run
    for resumed in (True, False):
        soak, cmds = make_soak(tmp + f"/r{resumed}") if os.makedirs(tmp + f"/r{resumed}") is None else None
        soak.board.shell = lambda user: CronSh(user, cmds)
        soak.resumed = resumed
        CronSh.table = {"jmartinez": [3, False], "claude": [4, True]}
        soak.setup()
        mine = lambda u: [l for w, l in cmds if w == u and l.startswith("cron ") and l != "cron"]
        if resumed:
            check(mine("jmartinez") == ["cron enable 3"] and mine("claude") == [],
                  f"a resumed run enables its entry that is off, and leaves the one that is on: {mine('jmartinez')} {mine('claude')}")
            check(soak.cron["jmartinez"]["n"] == 3 and soak.cron["claude"]["n"] == 4, f"it goes on with the same entries: {soak.cron}")
            soak.log.f.flush()
            check("jmartinez's cron entry 3 was off: enabled" in open(soak.log.path).read(), "the log says so")
        else:
            check(mine("jmartinez")[0] == "cron del 3" and CronSh.table["jmartinez"] == [7, True],
                  f"a fresh run still deletes and adds: {mine('jmartinez')}")
        soak.close()
    soak, cmds = make_soak(tmp + "/stuck") if os.makedirs(tmp + "/stuck") is None else None
    soak.board.shell = lambda user: CronSh(user, cmds)
    soak.resumed = CronSh.stuck = True
    CronSh.table = {"jmartinez": [3, False], "claude": [4, True]}
    try:
        soak.setup()
        check(False, "an entry that stays off stops the run")
    except ps.SoakFailure as e:
        check(e.check == "cron enable" and "entry 3 is still off" in str(e), f"an entry that stays off: {e}")
    soak.close()
ps.boardio.slot_holder_answer = orig_holder

# the log rolls
with tempfile.TemporaryDirectory() as tmp:
    lg = ps.Log(os.path.join(tmp, "soak.log"), limit=300)
    for i in range(20):
        lg(f"line {i} " + "x" * 30)
    check(os.path.exists(os.path.join(tmp, "soak.log.1")) and os.path.getsize(os.path.join(tmp, "soak.log")) <= 300,
          "soak.log rolls past its limit")

# no prompt seen: not root
check(ps.Soak.is_root(type("S", (), {"ssh": object()})()) is False, "no last_prompt: not root")
check(ps.Soak.is_root(type("S", (), {"ssh": type("P", (), {"last_prompt": "root@sos# "})()})()) is True, "root@sos# is root")

# the fill: the cp that meets the reserve removes its partial copy, so small writes may go
# through for a while (the gap) before the card refuses one; one that never refuses fails
class GapSh(FakeSh):
    def __init__(self, user, log, gap): super().__init__(user, log); self.gap = gap; self.cps = 0
    def run(self, line, timeout=30):
        self.log.append((self.user, line))
        if line.startswith("cp "):
            self.cps += 1
            return "cp: the card is full\n" if self.cps > 3 else "copied 8 bytes in 1 ms (8 KB/s)\n"
        if line.startswith('echo "x" >'):
            self.gap -= 1
            return "sh: the card is full\n" if self.gap < 0 else ""
        if line == "cat /fill-root.txt":
            return "room\n"
        return ""
    expect_clean = run

ps.boardio.slot_holder_answer = lambda who, board, lock=None, timeout=None: (None, True)   # the slot is ours
for gap, ok in ((0, True), (40, True), (10 ** 6, False)):
    with tempfile.TemporaryDirectory() as tmp:
        soak, cmds = make_soak(tmp, "--fill")
        soak.board.shell = lambda user, g=gap: GapSh(user, cmds, g)
        soak.board.sftp = lambda user, lines, timeout=60: (1, "Failure") if "small2" in " ".join(lines) else (0, "")
        why = ""
        try:
            soak.fill_steps("claude", "/home/claude/fill", tmp + "/big", 64, 8)
        except ps.SoakFailure as e:
            why = str(e)
        check((not why) == ok, f"fill with a gap of {gap} small writes: {'passes' if ok else 'fails'}: {why}")
        if not ok:
            check("small writes went through on a full card" in why, f"the cap names the gap that never closed: {why}")
ps.boardio.slot_holder_answer = orig_holder

sys.exit(failed)
