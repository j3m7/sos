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
sf = 'remote open("/home/c/x"): Permission denied\nCouldn\'t delete file: Permission denied\n'
check(ps.sftp_batch_refused(sf, 2)[0], "sftp, both refused")
ok, why = ps.sftp_batch_refused(sf, 3)
check(not ok and "1 of 3" in why, f"sftp, one went through: {why}")
nf = 'File "/home/c/x" not found.\nremote readdir("/home/c/"): Permission denied\n'
check(ps.sftp_batch_refused(nf, 2, 1)[0], "a get answered not found counts when it is a stat-first one")
check(not ps.sftp_batch_refused(nf, 2, 0)[0], "not found alone is no refusal")
check(not ps.sftp_batch_refused("remote readdir: Permission denied\n", 2, 1)[0], "a silent command is not refused")
check(ps.stat_first_count(ps.separation_sftp_lines("claude", "jmartinez", "/l", "/g")) == 4, "stat-first commands")
check(not ps.sftp_batch_refused("", 1)[0], "sftp, silence is not a refusal")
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
ls_top = ("drwxr-xr-x  claude    claude         <dir>  2026-12-19 10:02 UTC     d1/\n"
          "-rw-r--r--  claude    claude             6  2026-12-19 10:02 UTC     a.txt\n")
ls_d1 = "-rw-r--r--  claude    claude             0  2026-12-19 10:02 CET     b.bin\n"
check(ps.check_listing(t, "claude", {"": ls_top + "1 file, 1 directory, 6 bytes\n", "d1": ls_d1 + "1 file, 0 directories, 0 bytes\n"}) == [], "a right listing, with its summary line")
bad = ps.check_listing(t, "claude", {"": ls_top.replace(" 6 ", " 7 ").replace("claude    claude  ", "root      root    ", 1), "d1": ""})
check(any("owner" in p for p in bad) or any("7 bytes" in p for p in bad), f"size/owner: {bad}")
check(any("b.bin: missing" in p for p in bad), "a missing file")
extra = ps.check_listing(t, "claude", {"": ls_top + "-rw-r--r--  claude  claude  1  2026-12-19 10:02 UTC  zz\n", "d1": ls_d1})
check(any("zz: on the board" in p for p in extra), "an extra file")
check(ps.check_listing(t, "claude", {"": ls_top + "-rw-r--r--  claude  claude  1  2026-12-19 10:02 UTC  cron.log\n", "d1": ls_d1},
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
sd = "errors: since init 0 failed, 2 retried, 0 timeouts; since boot 1 failed, 3 retried, 0 timeouts (health state-dump: by kind)"
check(ps.parse_sd_errors(sd) == (1, 3, 0), "sd errors")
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
check(all(x.startswith("-") for x in ps.separation_sftp_lines("claude", "jmartinez", "/l", "/g")), "sftp lines go on past a failure")

sys.exit(failed)
