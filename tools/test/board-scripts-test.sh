#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of the board scripts' guards (#550), without a board: the slot check smoke.py and
# mail-test.py share (tools/board/boardio.py slot_holder_check(): the holder's name exactly, as
# tools/board/boards.sh compares it for flash.sh), against a slot directory and a boards.conf of
# the test's own (one shared board, "bench", lock.sh's default without --board); and
# mail-test.py refusing a test-account file others can read, before any network or board access.
# Exits with the number of failed checks.
#
# Usage: tools/test/board-scripts-test.sh

set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
lock=$root/tools/board/lock.sh
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
export SOS_BOARD_SLOTS=$tmp/slots SOS_BOARDS_CONF=$tmp/boards.conf
printf '[CCCCCCCCCCCCCCCC]\nname = bench\nshared = yes\nopen = yes\n' > "$SOS_BOARDS_CONF"
unset SOS_BOARD_LOCK_NOW
failed=0
fail() { echo "FAIL: $*"; failed=$((failed + 1)); }

# check <who>: slot_holder_check()'s answer ("ok", or why not).
check() {
    python3 -I -c 'import sys; sys.path.insert(0, sys.argv[1]); import boardio
why = boardio.slot_holder_check(sys.argv[2], "bench")
print(why or "ok")' "$root/tools/board" "$1"
}

[[ $(check Alice) == *"is free"* ]] || fail "a free slot: $(check Alice)"
"$lock" take --who "Alice Smith" --expect 5 --note t >/dev/null
[[ $(check Alice) == *"held by 'Alice Smith', not 'Alice'"* ]] ||
    fail "Alice passed while Alice Smith holds it: $(check Alice)"
[[ $(check A) != ok ]] || fail "A passed while Alice Smith holds it"
[[ $(check "Alice Smith") == ok ]] || fail "the holder refused: $(check "Alice Smith")"
"$lock" release --who "Alice Smith" >/dev/null
"$lock" take --who Alice --expect 5 --note t >/dev/null
[[ $(check Alice) == ok ]] || fail "Alice refused while holding it: $(check Alice)"
[[ $(check "Alice Smith") != ok ]] || fail "Alice Smith passed while Alice holds it"

# mail-test.py with a test-account file others can read: exit 2, said, nothing else done.
printf 'MAIL_TEST_HOST=imap.example.com\nMAIL_TEST_USER=u\nMAIL_TEST_APP_PASSWORD=x\n' >"$tmp/env"
chmod 644 "$tmp/env"
out=$(MAIL_TEST_ENV=$tmp/env timeout 30 python3 -I "$root/tools/board/mail-test.py" --who Alice 2>&1)
status=$?
[[ $status -eq 2 && $out == *"readable by others"* ]] ||
    fail "a 644 account file: status $status, output: $out"
chmod 600 "$tmp/env"
out=$(MAIL_TEST_ENV=$tmp/env SOS_BOARD_SLOTS=$tmp/other timeout 30 \
      python3 -I "$root/tools/board/mail-test.py" --who Alice 2>&1)
[[ $out != *"readable by others"* && $out == *"is free"* ]] ||
    fail "a 600 account file should pass that check and stop at the slot: $out"

# mail-test.py's #915 options need the steps they extend: refused up front (argparse, exit 2).
out=$(timeout 30 python3 -I "$root/tools/board/mail-test.py" --send --reply-kept 2>&1)
status=$?
[[ $status -eq 2 && $out == *"--reply-kept goes with --reply"* ]] ||
    fail "--reply-kept without --reply: status $status, output: $out"
out=$(timeout 30 python3 -I "$root/tools/board/mail-test.py" --send --reply --sync-edge 2>&1)
status=$?
[[ $status -eq 2 && $out == *"--sync-edge goes with --reply-kept"* ]] ||
    fail "--sync-edge without --reply-kept: status $status, output: $out"

# boards.conf, as the scripts read it (tools/board/boards.sh): the shared board by default, a
# board by name or serial, its console by its serial; lock.sh needs --board without exactly one
# shared board.
boards=$root/tools/board/boards.sh
[[ $("$boards" default) == bench ]] || fail "boards.sh default: $("$boards" default 2>&1)"
[[ $("$boards" serial bench) == CCCCCCCCCCCCCCCC ]] || fail "boards.sh serial bench"
[[ $("$boards" serial cccccccccccccccc) == CCCCCCCCCCCCCCCC ]] || fail "boards.sh serial by serial"
"$boards" serial nosuch >/dev/null 2>&1; [[ $? -eq 3 ]] || fail "boards.sh serial of an unlisted board"
pick() {
    python3 -I -c 'import sys; sys.path.insert(0, sys.argv[1]); import boardio
b, why = boardio.pick_board(sys.argv[2] or None)
print(why or (b and b["name"] + " " + str(boardio.console_port(b))) or "none")' "$root/tools/board" "${1:-}"
}
[[ $(pick) == "bench /dev/serial/by-id/usb-Raspberry_Pi_Pico_CCCCCCCCCCCCCCCC-if00" ]] ||
    fail "pick_board default: $(pick)"
[[ $(pick nosuch) == *"no board 'nosuch'"* ]] || fail "pick_board unlisted: $(pick nosuch)"
[[ $(SOS_BOARDS_CONF=$tmp/absent pick) == none ]] || fail "pick_board, no file: $(SOS_BOARDS_CONF=$tmp/absent pick)"
printf '[DDDDDDDDDDDDDDDD]\nname = two\nshared = yes\nopen = yes\n' >> "$SOS_BOARDS_CONF"
[[ $(pick) == *"several boards"* ]] || fail "pick_board, two shared: $(pick)"
out=$("$lock" status 2>&1) st=$?           # reading: every board (tools/test/board-lock-test.sh)
[[ $st -eq 3 && $out == "bench: held by Alice"*"two: free"* ]] ||      # Alice holds bench
    fail "lock.sh status with two shared boards: status $st, output: $out"
"$lock" take --who A --expect 5 --note t >/dev/null 2>&1; [[ $? -eq 2 ]] ||
    fail "lock.sh take with two shared boards and no --board"
[[ $("$lock" status --board two) == "two: free" ]] || fail "lock.sh --board two"
SOS_BOARDS_CONF=$tmp/absent "$lock" status >/dev/null 2>&1
[[ $? -eq 2 ]] || fail "lock.sh with no boards.conf and no --board"
"$lock" take --board two --who Bo --expect 7 --note t >/dev/null
[[ $("$lock" holder --board two --times) == $'Bo\t0\t7' ]] ||
    fail "holder --times: $("$lock" holder --board two --times | od -c | head -2)"

# mail-test.py and a mail command the board refuses up front for want of memory (#712): its
# refusal() reads the reason, a refused sync is REFUSED (not a timeout or a FAIL) with the steps
# that need it skipped, and the exit code is 3 when nothing failed but something was refused.
# No board and no account file: the steps run against a fake console.
out=$(python3 -I - "$root/tools/board/mail-test.py" <<'PY' 2>&1
import importlib.util, sys, types
spec = importlib.util.spec_from_file_location("mailtest", sys.argv[1])
mt = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mt)
bad = []
def want(name, got, expected):
    if got != expected:
        bad.append(f"{name}: got {got!r}, expected {expected!r}")

seen_707 = ("mail sync t1 INBOX\nmail sync: t1: not enough free memory for a sync "
            "(146 KB needed, 142 KB free)\nsos# ")
want("the sync's refusal", mt.refusal(seen_707),
     "not enough free memory for a sync (146 KB needed, 142 KB free)")
want("send's refusal", mt.refusal("mail send: not enough free memory for a connection (not sent)\n"),
     "not enough free memory for a connection (not sent)")
want("an admission's refusal", mt.refusal("mail send: not enough free memory to send (104 KB needed, "
     "90 KB free; closing an SSH session may help); not sent\n"), "not enough free memory to send "
     "(104 KB needed, 90 KB free; closing an SSH session may help)")
for text, figures in (("(142 KB needed, 130 KB free; closing an SSH session may help)", ("142", "130")),
                      ("(30 KB needed in one piece, 20 KB the largest free; closing an SSH session "
                       "may help)", ("30", "20"))):
    m = mt.FIGURES.search("mail sync: t1: not enough free memory for a sync " + text)
    want("an admission's figures " + text, m and m.groups(), figures)
want("TLS's refusal", mt.refusal("http: not enough free memory for a TLS connection\nsos> "),
     "not enough free memory for a TLS connection")
want("a sync that runs", mt.refusal("mail sync t1 INBOX\nlogging in to imap.example.com...\n"), None)

class FakeConsole:
    """Answers wait_for() from a script of outputs; records what was typed."""
    def __init__(self, outputs):
        self.outputs, self.typed = list(outputs), []
    def drain(self, **kw):
        pass
    def write(self, text):
        self.typed.append(text)
    def wait_for(self, pattern, timeout):
        return self.outputs.pop(0)
    def run(self, line, timeout=30):
        raise AssertionError(f"ran {line!r} after a refused sync")

run = mt.Run(["pw"], set())
# The refusal arrives in two reads: the reason's figures come with the prompt.
ch = FakeConsole(["mail sync t1 INBOX\nmail sync: t1: not enough free memory for a sync ",
                  "(146 KB needed, 142 KB free)\nsos> "])
mt.sync_steps(ch, run, types.SimpleNamespace(sync_timeout=60, refetch=False, changes=False), {})
want("typed", ch.typed, ["mail sync t1 INBOX\r"])
want("refused", run.refused,
     [("mail sync", "not enough free memory for a sync (146 KB needed, 142 KB free)")])
want("no pass or fail", run.results, [])
want("exit: refused only", run.exit_code(), mt.EXIT_REFUSED)
if "refused: mail sync: not enough free memory for a sync (146 KB needed" not in run.summary():
    bad.append(f"summary: {run.summary()!r}")
run.check("a step", True)
want("exit: passed and refused", run.exit_code(), 3)
run.check("another", False)
want("exit: a failure wins", run.exit_code(), 1)
want("exit: all passed", mt.Run([], set()).exit_code(), 0)
print("\n".join(bad) if bad else "ok")
PY
)
[[ $out == *ok ]] || fail "mail-test.py refusals: $out"

# Each board's SSH address (boards.conf `host`): boards.sh reads it, and boardio.pick_target()
# takes the address from the board named, refuses a --host that isn't that board's, and guesses
# "sos" only when the file lists at most one board. smoke.py and echo-latency.py refuse a
# mismatch before reaching any board.
one=$tmp/one.conf
printf '[CCCCCCCCCCCCCCCC]\nname = bench\nshared = yes\nopen = yes\n' > "$one"
conf2=$tmp/boards2.conf
printf '[AAAAAAAAAAAAAAAA]\nname = one\nshared = yes\nopen = yes\nhost = sos\n[BBBBBBBBBBBBBBBB]\nname = two\nopen = yes\nhost = user@sos2\n[CCCCCCCCCCCCCCCC]\nname = three\nopen = yes\n' \
    > "$conf2"
listed=$(SOS_BOARDS_CONF=$conf2 "$root/tools/board/boards.sh" list | cut -f2,6 | tr '\t\n' ':,')
[[ $listed == "one:sos,two:user@sos2,three:," ]] || fail "boards.sh list hosts: $listed"
printf '[DDDDDDDDDDDDDDDD]\nname = four\nopen = yes\nboard = pimoroni_pico_plus2_w_rp2350\n' >> "$conf2"
listed=$(SOS_BOARDS_CONF=$conf2 "$root/tools/board/boards.sh" list | cut -f2,7 | tr '\t\n' ':,')
[[ $listed == "one:pico2_w,two:pico2_w,three:pico2_w,four:pimoroni_pico_plus2_w_rp2350," ]] ||
    fail "boards.sh list board types: $listed"
printf '[AAAAAAAAAAAAAAAA]\nhost = a host\n' > "$tmp/bad.conf"
out=$(SOS_BOARDS_CONF=$tmp/bad.conf "$root/tools/board/boards.sh" list 2>&1)
[[ $out == *"line 2:"* ]] || fail "a host with a space taken: $out"
printf '[AAAAAAAAAAAAAAAA]\nhots = sos\n' > "$tmp/bad.conf"
out=$(SOS_BOARDS_CONF=$tmp/bad.conf "$root/tools/board/boards.sh" list 2>&1)
[[ $out == *"unknown field 'hots'"*"host, board)"* ]] || fail "unknown field message: $out"

# target <conf> [board] [host]: pick_target()'s "board address" or "refused: why".
target() {
    SOS_BOARDS_CONF=$1 python3 -I -c 'import sys; sys.path.insert(0, sys.argv[1]); import boardio
b, h, why = boardio.pick_target(sys.argv[2] or None, sys.argv[3] or None)
print(f"refused: {why}" if why else b["name"] + " " + h)' "$root/tools/board" "${2:-}" "${3:-}"
}
want_target() {     # want_target <what> <expected> <target args...>
    local what=$1 want=$2 got
    shift 2
    got=$(target "$@")
    # shellcheck disable=SC2053  # $want is a pattern: a refusal's text ends in *
    [[ $got == $want ]] || fail "$what: got '$got', want '$want'"
}
want_target "one board, no host" "bench sos" "$one"
want_target "one board, --host" "bench 10.0.0.9" "$one" "" 10.0.0.9
want_target "no boards.conf" "the board sos" "$tmp/none.conf"
want_target "no boards.conf, --host" "the board h" "$tmp/none.conf" "" h
want_target "default board's host" "one sos" "$conf2"
want_target "named board's host" "two user@sos2" "$conf2" two
want_target "by serial" "two user@sos2" "$conf2" BBBBBBBBBBBBBBBB
want_target "--host the same as the board's" "two user@sos2" "$conf2" two user@sos2
want_target "--host another board's" "refused: --host sos, but boards.conf gives two host = user@sos2*" \
    "$conf2" two sos
want_target "several boards, none for this one" "refused: no SSH address for three*" "$conf2" three
want_target "several boards, --host for one without" "three 10.0.0.3" "$conf2" three 10.0.0.3
# The one shared board without `host` (dev-1 before boards.conf had hosts): still "sos"; another
# board without one is refused, and with two shared boards neither is guessed.
printf '[AAAAAAAAAAAAAAAA]\nname = one\nshared = yes\nopen = yes\n[BBBBBBBBBBBBBBBB]\nname = two\nopen = yes\n' \
    > "$tmp/nohost.conf"
want_target "the one shared board, no host" "one sos" "$tmp/nohost.conf"
want_target "the one shared board by name, no host" "one sos" "$tmp/nohost.conf" one
want_target "an unshared board, no host" "refused: no SSH address for two*" "$tmp/nohost.conf" two
want_target "an unshared board, --host" "two sos2" "$tmp/nohost.conf" two sos2
sed -i 's/^name = two$/name = two\nshared = yes/' "$tmp/nohost.conf"
want_target "two shared, no host" "refused: no SSH address for one*" "$tmp/nohost.conf" one
out=$(SOS_BOARDS_CONF=$conf2 SOS_BOARD_SLOTS=$tmp/slots2 timeout 30 \
    python3 "$root/tools/board/smoke.py" --board two --host sos --no-console 2>&1) st=$?
[[ $st -eq 2 && $out == *"boards.conf gives two host = user@sos2"* ]] ||
    fail "smoke.py --board two --host sos: status $st, output: $out"
out=$(SOS_BOARDS_CONF=$conf2 timeout 30 python3 "$root/tools/board/echo-latency.py" --board two \
    --host sos 2>&1) st=$?
[[ $st -eq 2 && $out == *"boards.conf gives two host = user@sos2"* ]] ||
    fail "echo-latency.py --board two --host sos: status $st, output: $out"

# A background health check read just after a boot (#1066): boardio.health_row() reads `health`
# again while the check's row says "never (not run yet)", returns the row once it has run (any
# status: the caller judges it), and gives up with "not run after N s" at its limit. Against a
# fake SSH channel and clock. And the limit covers the firmware's latest first run
# (src/core/health_board.c checks[]: first_s, else the period) with 30 s to spare.
out=$(python3 -I - "$root/tools/board" "$root/src/core/health_board.c" <<'PY' 2>&1
import re, sys
sys.path.insert(0, sys.argv[1])
import boardio
bad = []
def want(name, got, expected):
    if got != expected:
        bad.append(f"{name}: got {got!r}, expected {expected!r}")

HDR = "check       status  when       result\n"
NEVER = "load        -       never      (not run yet)\n"
RAN = "load        PASS    4 s ago    core 0 9 %, core 1 2 %, pass max 121 ms\n"
FAILED = "load        FAIL    4 s ago    pass max 900 ms\n"
CARD_NEVER = "card        -       never      (not run yet)\n"

class Fake:
    """`health` answers from a list (the last one repeats); a clock the sleeps move."""
    def __init__(self, answers):
        self.answers, self.reads, self.now = list(answers), 0, 0.0
    def run(self, cmd, timeout=30.0, keys=None):
        assert cmd == "health", cmd
        self.reads += 1
        return HDR + (self.answers.pop(0) if len(self.answers) > 1 else self.answers[0])
    def clock(self):
        return self.now
    def sleep(self, s):
        self.now += s

def row(fake, check="load", limit=180):
    return boardio.health_row(fake, check, limit=limit, poll=5, clock=fake.clock, sleep=fake.sleep)

f = Fake([RAN])
want("a check that has run", (row(f), f.reads), ((RAN.rstrip("\n"), None), 1))
f = Fake([NEVER + CARD_NEVER, NEVER + CARD_NEVER, RAN + CARD_NEVER])
want("a check that runs on the third read", (row(f), f.reads, f.now),
     ((RAN.rstrip("\n"), None), 3, 10.0))
f = Fake([NEVER, FAILED])
want("a check that runs and fails: its row, at once", (row(f), f.reads),
     ((FAILED.rstrip("\n"), None), 2))
f = Fake([NEVER])
want("a check that never runs", (row(f, limit=12), f.reads, f.now),
     ((None, "load: not run after 12 s"), 4, 12.0))
f = Fake([RAN + CARD_NEVER])
want("another check's row doesn't count", row(f, "card", limit=5),
     (None, "card: not run after 5 s"))
f = Fake([RAN])
r, why = row(f, "loa")
want("a name that is only a prefix", r, None)

# health_step(), as smoke runs it: patterns on the row, once it has run.
boardio.HEALTH_POLL_S = 5
f = Fake([NEVER, RAN])
step = boardio.health_step("load", [r"^load +PASS +.*pass max \d+ ms"])
orig = boardio.health_row
boardio.health_row = lambda ssh, check: orig(ssh, check, clock=f.clock, sleep=f.sleep)
want("health_step, PASS after a wait", step(f), (True, ""))
f = Fake([FAILED])
ok, detail = step(f)
want("health_step, FAIL at once", (ok, f.reads, "no match" in detail), (False, 1, True))
boardio.health_row = orig

# The limit against the firmware's table.
src = open(sys.argv[2]).read()
defs = dict(re.findall(r"^#define (\w+)\s+\(?(\d+)", src, re.M))
val = lambda t: int(defs.get(t, t))
firsts = {name: val(first) or val(period) for name, period, first in re.findall(
    r'\{"([\w-]+)",\s*HEALTH_BACKGROUND,\s*(\w+),\s*(\w+),', src)}
if len(firsts) < 15:
    bad.append(f"read only {len(firsts)} background checks from health_board.c: {firsts}")
else:
    last = max(firsts.values())
    if boardio.HEALTH_FIRST_RUN_S < last + 30:
        bad.append(f"HEALTH_FIRST_RUN_S {boardio.HEALTH_FIRST_RUN_S} s doesn't cover the latest "
                   f"first run ({last} s, {max(firsts, key=firsts.get)}) plus 30 s")
print("\n".join(bad) if bad else "ok")
PY
)
[[ $out == ok ]] || fail "health_row(): $out"

# trng-dump.py (#936) refuses a capture that isn't whole, and unpacks one that is bit 0 first.
out=$(python3 -I - "$root/tools/board" <<'PY' 2>&1
import importlib.util, sys
spec = importlib.util.spec_from_file_location("td", sys.argv[1] + "/trng-dump.py")
sys.path.insert(0, sys.argv[1])
td = importlib.util.module_from_spec(spec)
spec.loader.exec_module(td)
hdr = ("trng dump: 768 samples in 2 lines of 384 (the seed's setup); fresh raw samples to "
       "measure, never used for a key")
l0 = "trng 000000 " + "01" + "00" * 47                # sample 0 is 1, the rest 0
l1 = "trng 000001 " + "80" * 48                       # bit 7 of each byte
done = ("trng dump: done: 768 samples in 2 lines; blocks thrown away: 1 by the CRNGT, 0 by the "
        "corrector; 3 ms sampling")
bad = []
good = "\n".join(["sos> health trng-dump 700", hdr, l0, "[ 1.0] a log line", l1, done, ""])
data, info = td.parse(good)
if len(data) != 768 or data[0] != 1 or sum(data[1:384]) != 0 or data[384 + 7] != 1 \
        or sum(data) != 1 + 48 or info["crngt"] != 1:
    bad.append(f"unpacked wrong: {len(data)} samples, {sum(data)} ones, {info}")
cases = {
    "short": [hdr, l0],
    "missing line": [hdr, l1, done],
    "repeated line": [hdr, l0, l0, l1, done],
    "garbled": [hdr, l0, l1[:-3] + "zz" + l1[-1:], done],
    "cut line": [hdr, l0, l1[:50], done],
    "stopped": [hdr, l0, "trng dump: stopped: the TRNG gave too few blocks after 1 of 2 lines"],
    "counts": [hdr.replace("768", "769"), l0, l1, done],
    "no header": [l0, l1, done],
}
for name, lines in cases.items():
    try:
        td.parse("\n".join(lines))
        bad.append(f"{name}: accepted")
    except td.Refused:
        pass
print("\n".join(bad) if bad else "ok")
PY
)
[[ $out == ok ]] || fail "trng-dump.py: $out"

# tools/board/rootrun.py (what tools/man-install.sh and tz-install.sh run as root over `ssh -T`):
# every line is typed, in order, even after one that failed; the status says whether each printed
# what was expected; a login that isn't root's is refused before any connection; and both prompts
# end a command (boardio.PROMPT_RE: "alice@sos> " for a user, "root@sos# " for root).
out=$(python3 -I - "$root/tools/board" <<'PY'
import importlib.util, io, sys, contextlib
sys.path.insert(0, sys.argv[1])
import boardio
spec = importlib.util.spec_from_file_location("rootrun", sys.argv[1] + "/rootrun.py")
rr = importlib.util.module_from_spec(spec)
spec.loader.exec_module(rr)
bad = []
def want(name, got, expected):
    if got != expected:
        bad.append(f"{name}: got {got!r}, expected {expected!r}")
class Fake:
    typed = []
    answers = {}
    def __init__(self, host, user=None, extra=()):
        Fake.host, Fake.user = host, user
    def login(self):
        pass
    def run(self, line, timeout=30):
        Fake.typed.append(line)
        return Fake.answers.get(line, "")
    def close(self):
        Fake.typed.append("(closed)")
boardio.Ssh = Fake
def run(args):
    Fake.typed = []
    err = io.StringIO()
    with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(err):
        rc = rr.main(["rootrun.py"] + args)
    return rc, err.getvalue()
Fake.answers = {"man install --from /var/conf/man.tgz": "man install: 74 pages installed in /sys/man"}
rc, _ = run(["root@sos", "man install --from /var/conf/man.tgz", r"pages? installed in /sys/man$",
             "rm /var/conf/man.tgz", ""])
want("all as expected", rc, 0)
want("the lines, in order", Fake.typed, ["man install --from /var/conf/man.tgz",
                                          "rm /var/conf/man.tgz", "(closed)"])
want("as root on the host", (Fake.host, Fake.user), ("sos", "root"))
Fake.answers = {"man install --from /var/conf/man.tgz": "man install --from: needs root: log in as root"}
rc, err = run(["root@sos", "man install --from /var/conf/man.tgz", r"pages? installed", "rm /x", ""])
want("a wrong answer: status 1", rc, 1)
want("the cleanup line still ran", Fake.typed, ["man install --from /var/conf/man.tgz", "rm /x", "(closed)"])
Fake.answers = {"rm /x": "rm: /x: no such file"}
rc, err = run(["root@sos", "rm /x", ""])
want("an empty expectation refuses an error's words", rc, 1)
for said in ["rm: /x: not allowed to change this path (needs root)", "permission denied",
             "rm: only on the serial console", "not permitted", "anything else"]:
    Fake.answers = {"rm /x": said}
    rc, err = run(["root@sos", "rm /x", ""])
    want("an empty expectation refuses any output: " + said, rc, 1)
Fake.answers = {"rm /x": ""}
rc, err = run(["root@sos", "rm /x", ""])
want("and takes none", rc, 0)
rc, err = run(["alice@sos", "rm /x", ""])
want("a login that isn't root's: status 2", rc, 2)
want("and nothing typed", Fake.typed, [])
want("prompts", [boardio.ends_with_prompt("a\nsos> "), boardio.ends_with_prompt("a\nsos# "),
                 boardio.ends_with_prompt("a\nsos"), boardio.ends_with_prompt("sos> a")],
     [True, True, False, False])
want("user@host prompts", [boardio.split_prompt(t) for t in
                           ("a\nalice@my-board> ", "a\nroot@sos# ", "a\nroot@sos#", "x@y> a", "a > ")],
     [("a\n", "alice@my-board> "), ("a\n", "root@sos# "), ("a\nroot@sos#", None),
      ("x@y> a", None), ("a > ", None)])
want("output right before a known prompt", boardio.split_prompt("doneroot@sos# ", "root@sos# "),
     ("done", "root@sos# "))
want("who is root", [boardio.is_root_prompt(p) for p in ("root@sos# ", "sos# ", "al@sos> ", None)],
     [True, True, False, False])
print("\n".join(bad) if bad else "ok")
PY
)
[[ $out == ok ]] || fail "rootrun.py: $out"

# man-install.sh and tz-install.sh say that root is needed, and touch nothing, for any other login
# (the name is read from `ssh -G`: no connection is made).
for tool in man-install tz-install; do
    out=$("$root/tools/$tool.sh" nobody@board.invalid 2>&1); rc=$?
    [[ $rc -eq 2 && $out == *"only root may install"* && $out == *"$tool.sh root@board.invalid"* ]] ||
        fail "$tool.sh with another login: rc $rc: $out"
done

# man-install.sh and tz-install.sh, with a fake ssh, sftp and rootrun in a copy of the tree: a
# failing `ssh -G` says so; a put that fails leaves no `.part`; a second login that fails leaves no
# archive (man) or bundle (tz) in /var/conf; and a good run touches nothing more.
fake=$(mktemp -d)
mkdir -p "$fake/tree/tools/board" "$fake/tree/man" "$fake/tree/tz" "$fake/bin"
cp "$root/tools/man-install.sh" "$root/tools/tz-install.sh" "$fake/tree/tools/"
cat >"$fake/tree/tools/man-bundle.sh" <<'FAKE'
#!/bin/sh
[ "$1" = --out ] && echo data >"$2"
FAKE
printf '#!/bin/sh\nexit 0\n' >"$fake/tree/tools/tz-bundle.sh"
cat >"$fake/tree/tools/board/rootrun.py" <<'FAKE'
#!/bin/sh
exit "${FAKE_ROOTRUN:-0}"
FAKE
chmod +x "$fake/tree/tools/"*.sh "$fake/tree/tools/board/rootrun.py"
echo data >"$fake/tree/tz/zones.bundle"; echo 2026f >"$fake/tree/tz/VERSION"
cat >"$fake/bin/ssh" <<'FAKE'
#!/bin/sh
[ -n "$FAKE_SSH_FAIL" ] && { echo "ssh: fake failure" >&2; exit 255; }
echo "user root"
FAKE
cat >"$fake/bin/sftp" <<'FAKE'
#!/bin/sh
batch=$(cat)
printf '%s\n--\n' "$batch" >>"$FAKE_LOG"
case $batch in *put*)
    [ -n "$FAKE_PUT_FAIL" ] && exit 1
    src=$(printf '%s\n' "$batch" | sed -n 's/^put "*\([^" ]*\)"* .*/\1/p')
    [ -s "$src" ] || exit 1 ;;
esac
exit 0
FAKE
chmod +x "$fake/bin/ssh" "$fake/bin/sftp"
fakerun() {     # tool, env settings...: the status, the sftp batches in $fake/log
    local tool=$1; shift
    : >"$fake/log"
    env "$@" FAKE_LOG="$fake/log" PATH="$fake/bin:$PATH" "$fake/tree/tools/$tool.sh" root@board.invalid \
        >"$fake/out" 2>&1
    echo $?
}
for tool in man-install tz-install; do
    file=man.tgz; [[ $tool == tz-install ]] && file=zones.bundle
    rc=$(fakerun $tool FAKE_SSH_FAIL=1)
    if [[ $rc -ne 2 ]] || ! grep -q 'ssh -G root@board.invalid failed' "$fake/out"; then
        fail "$tool with a failing ssh -G: rc $rc: $(cat "$fake/out")"
    fi
    rc=$(fakerun $tool FAKE_PUT_FAIL=1)
    if [[ $rc -ne 1 ]] || ! grep -q -- "-rm /var/conf/$file.part" "$fake/log"; then
        fail "$tool with a put that fails: rc $rc, no .part removed: $(cat "$fake/log")"
    fi
    rc=$(fakerun $tool FAKE_ROOTRUN=2)
    if [[ $rc -ne 2 || $(grep -c -- "-rm /var/conf/$file\$" "$fake/log") -lt 2 ]]; then
        fail "$tool with a second login that fails: rc $rc, $file left: $(cat "$fake/log")"
    fi
    rc=$(fakerun $tool FAKE_ROOTRUN=0)
    if [[ $rc -ne 0 || $(grep -c -- '^--$' "$fake/log") -ne 1 ]]; then
        fail "$tool as it should go: rc $rc, more than the put: $(cat "$fake/log")"
    fi
done
rc=$(fakerun man-install FAKE_ROOTRUN=1)
if [[ $rc -ne 1 || $(grep -c -- '^--$' "$fake/log") -ne 2 ]]; then
    fail "man-install with a failed install: rc $rc, the archive not removed after: $(cat "$fake/log")"
fi
rm -rf "$fake"

if [[ $failed -eq 0 ]]; then
    echo "board scripts: all passed"
fi
exit "$failed"
