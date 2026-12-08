#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of tools/board/bench.py without a board: its modules as a set (tools/board/bench.d/), the
# comparison's verdicts (better, worse, noise, same, new, a figure one run lacks), the report of
# a run, the test data being the same every time, the guards before a run (the slot, an unknown
# group), and the card modules against a board that isn't there (tools/test/bench-fake.py),
# with the check that what a run writes names neither the board nor its network. Exits with the
# number of failed checks.
#
# Usage: tools/test/bench-test.sh

# The expected rows are literal text: backquotes and all, in single quotes on purpose.
# shellcheck disable=SC2016

set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
bench=$root/tools/board/bench.py
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
export SOS_BOARD_SLOTS=$tmp/slots SOS_BOARDS_CONF=$tmp/boards.conf
printf '[CCCCCCCCCCCCCCCC]\nname = bench\nshared = yes\nopen = yes\n' > "$SOS_BOARDS_CONF"
failed=0
fail() { echo "FAIL: $*"; failed=$((failed + 1)); }

# --- list: every module loads, and the figures of the first list are there ----------------------
out=$(python3 -I "$bench" list) || fail "list: exit $?"
for id in boot.ssh idle.heap ssh.login ssh.echo.p90 net.fetch.https.card lua.loop sftp.put \
          fs.cp hash.sha512 pipes.grep dir.create dir.rm mail.sync.first mail.list end.heap; do
    [[ $out == *"  $id "* ]] || fail "list doesn't name $id"
done
for mod in "$root"/tools/board/bench.d/*.py; do
    group=$(basename "$mod" .py)
    grep -q "^$group (" <<<"$out" || fail "list has no group $group (bench.d/$group.py)"
done

# The mail module reads the account file only through mail-test.py, and changes no mailbox.
mail=$root/tools/board/bench.d/mail.py
grep -q 'mt.load_env(env)' "$mail" || fail "mail.py doesn't take the account from mail-test.py"
# (The password is named twice: that the file has it, and as mail-test.py's add_account() argument.)
[[ $(grep -c 'open(' "$mail") -eq 0 && $(grep -c 'MAIL_TEST_APP_PASSWORD' "$mail") -eq 2 ]] ||
    fail "mail.py opens a file, or uses the password beyond handing it to mail-test.py"
! grep -qE '"mail (read|flag|move|delete|send|reply|compose|save)' "$mail" ||
    fail "mail.py runs a mail command that isn't check, sync or list"

# --- compare ------------------------------------------------------------------------------------
# result <file> <label> <board> <figures>: a result file; figures: "id v1,v2,...;id ...".
result() {
    python3 -I - "$root" "$@" <<'EOF'
import json, statistics, sys
sys.path.insert(0, sys.argv[1] + "/tools/board")
import benchlib
figures = benchlib.catalog(benchlib.load_modules())
path, label, board, given = sys.argv[2:6]
results = {}
for line in given.split(";"):
    bid, values = line.split()
    samples = [float(v) for v in values.split(",")]
    group, unit, better, title = figures[bid]
    results[bid] = {"group": group, "unit": unit, "better": better, "title": title,
                    "samples": samples, "value": statistics.median(samples)}
doc = {"schema": benchlib.SCHEMA, "label": label, "started": "2026-12-07 10:00 UTC",
       "seconds": 1500, "board": {"name": board, "card": None},
       "image": {"version": "SOS " + label, "commit": "0123456789ab"},
       "options": {"repeat": 3, "size_kb": 4096, "text_kb": 1024, "files": 1000, "small": 50,
                   "messages": 250, "quick": False, "groups": ["sftp", "ssh"]},
       "group_seconds": {"sftp": 95.2, "ssh": 41.0},
       "results": results, "skipped": {"lua.loop": "this image has no Lua"}, "failed": {}}
json.dump(doc, open(path, "w"))
EOF
}
# old: sftp.put 100 KB/s; new 150, apart: better. ssh.login 200 ms -> 300, apart: worse.
# fs.cp 500 -> 560 with samples that overlap: noise. hash.sha256 +2 %: same. lua.loop: only the
# old run has it (the new one says why). mail.list: only the new run has it, no reason: new.
# boot.checks 25 -> 30 with one sample each: worse?, since nothing says how much it moves.
result "$tmp/old.json" v1 "Pico 2 W" \
    "sftp.put 99,100,101;ssh.login 190,200,210;fs.cp 400,500,600;hash.sha256 500,500,500;lua.loop 900,900,900;boot.checks 25"
result "$tmp/new.json" v2 "Pico 2 W" \
    "sftp.put 149,150,151;ssh.login 290,300,310;fs.cp 450,560,650;hash.sha256 510,510,510;mail.list 800,810,820;boot.checks 30"
out=$(python3 -I "$bench" compare "$tmp/old.json" "$tmp/new.json") || fail "compare: exit $?"
row() { grep -E "^$1 " <<<"$out"; }
[[ $(row sftp.put) == *"+50.0 %"*better ]] || fail "sftp.put row: $(row sftp.put)"
[[ $(row ssh.login) == *"+50.0 %"*worse ]] || fail "ssh.login row: $(row ssh.login)"
[[ $(row fs.cp) == *"+12.0 %"*noise ]] || fail "fs.cp row: $(row fs.cp)"
[[ $(row hash.sha256) == *"+2.0 %" ]] || fail "hash.sha256 row: $(row hash.sha256)"
[[ $(row lua.loop) == *"only v1: this image has no Lua"* ]] || fail "lua.loop row: $(row lua.loop)"
[[ $(row mail.list) == *" new" ]] || fail "mail.list row: $(row mail.list)"
[[ $(row boot.checks) == *"+20.0 %"*"worse?" ]] || fail "boot.checks row: $(row boot.checks)"
[[ $out == *"1 better, 1 worse, 1 worse?, 1 noise, 1 same, 1 new, 1 one-sided"* ]] ||
    fail "summary: $(tail -3 <<<"$out")"
[[ $out != *"different boards"* ]] || fail "a note about boards for the same board"
# The rows come in the order of a run: ssh before sftp before fs.
[[ $(grep -nE '^(ssh.login|sftp.put|fs.cp) ' <<<"$out" | cut -d' ' -f1 | cut -d: -f2 | tr '\n' ' ') \
    == "ssh.login sftp.put fs.cp " ]] || fail "rows out of the run's order"

# A higher threshold turns the 12 % into "same"; markdown is a table.
out=$(python3 -I "$bench" compare --threshold 20 --markdown "$tmp/old.json" "$tmp/new.json")
[[ $out == *'| `fs.cp` | KB/s | 500 | 560 | +12.0 % |  |'* ]] || fail "threshold 20, markdown: $out"
[[ $out == *'| `sftp.put` | KB/s | 100 | 150 | +50.0 % | **better** |'* ]] || fail "markdown: $out"

# Another board is said.
result "$tmp/other.json" v2 "Pico Plus 2 W" "sftp.put 149,150,151"
out=$(python3 -I "$bench" compare "$tmp/old.json" "$tmp/other.json")
[[ $out == *"note: different boards (Pico 2 W; Pico Plus 2 W)"* ]] ||
    fail "no note about different boards: $out"

# Not a result file: exit 2.
echo '{"schema": 0}' >"$tmp/bad.json"
python3 -I "$bench" compare "$tmp/bad.json" "$tmp/new.json" >/dev/null 2>&1
[[ $? -eq 2 ]] || fail "compare took a file of another schema"
python3 -I "$bench" compare "$tmp/none.json" "$tmp/new.json" >/dev/null 2>&1
[[ $? -eq 2 ]] || fail "compare took a missing file"

# --- report: a run as a page, with how long it took ---------------------------------------------
out=$(python3 -I "$bench" report "$tmp/old.json") || fail "report: exit $?"
[[ $out == "# Benchmarks: v1"* ]] || fail "report's title: $(head -1 <<<"$out")"
[[ $out == *"- Run: 2026-12-07 10:00 UTC; it took 25 min"* ]] || fail "report: no run time"
[[ $out == *"| sftp | 1.6 min |"* ]] || fail "report: no time per group"
[[ $out == *'| `sftp.put` | KB/s | 100 | 99.0 | 101 | 3 | higher |'* ]] || fail "report: figures"
[[ $out == *'- `lua.loop`: this image has no Lua'* ]] || fail "report: what was left out"

# --- the test data: the same bytes every time ---------------------------------------------------
out=$(python3 -I - "$root" "$tmp" <<'EOF'
import hashlib, os, sys
sys.path.insert(0, sys.argv[1] + "/tools/board")
import benchlib
seen = []
for name in ("d1", "d2"):
    d = os.path.join(sys.argv[2], name)
    os.mkdir(d)
    facts = benchlib.make_data(d, 64, 32, 30, 5)
    h = hashlib.sha256()
    for root, _, files in sorted(os.walk(d)):
        for f in sorted(files):
            h.update(f.encode() + open(os.path.join(root, f), "rb").read())
    seen.append((facts, h.hexdigest()))
text = open(os.path.join(sys.argv[2], "d1", "text.txt"), "rb").read()
facts = seen[0][0]
print("same" if seen[0] == seen[1] else "differ",
      len(text) == 32 * 1024 and facts["text"] == len(text),
      facts["text_hits"] == sum(b"needle" in l for l in text.split(b"\n")),
      facts["text_lines"] == text.count(b"\n"), facts["big"] == 64 * 1024, facts["lookups"])
EOF
)
[[ $out == "same True True True True 20" ]] || fail "test data: $out"

# --- guards before a run ------------------------------------------------------------------------
out=$(timeout 30 python3 -I "$bench" run --who Alice 2>&1)
status=$?
[[ $status -eq 2 && $out == *"is free"* ]] || fail "a run without the slot: status $status: $out"
out=$(timeout 30 python3 -I "$bench" run 2>&1)
status=$?
[[ $status -eq 2 && $out == *"--who is required"* ]] || fail "a run without --who: $status: $out"
out=$(timeout 30 python3 -I "$bench" run --who Alice --only nosuch 2>&1)
status=$?
[[ $status -eq 2 && $out == *"no group nosuch"* ]] || fail "an unknown group: $status: $out"

# --- the card modules on a board that isn't there; nothing identifying in what is written -------
out=$(timeout 120 python3 -I "$root/tools/test/bench-fake.py" 2>&1)
status=$?
[[ $status -eq 0 && $(tail -1 <<<"$out") == ok ]] ||
    fail "bench-fake.py: status $status: $(grep -E '^FAIL|Error|Traceback' <<<"$out" | head -5)"

if [[ $failed -eq 0 ]]; then echo "all bench.py checks passed"; fi
exit "$failed"
