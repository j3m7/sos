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
"$lock" take --who "Alice Smith" --expect 5 >/dev/null
[[ $(check Alice) == *"held by 'Alice Smith', not 'Alice'"* ]] ||
    fail "Alice passed while Alice Smith holds it: $(check Alice)"
[[ $(check A) != ok ]] || fail "A passed while Alice Smith holds it"
[[ $(check "Alice Smith") == ok ]] || fail "the holder refused: $(check "Alice Smith")"
"$lock" release --who "Alice Smith" >/dev/null
"$lock" take --who Alice --expect 5 >/dev/null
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
"$lock" status >/dev/null 2>&1; [[ $? -eq 2 ]] || fail "lock.sh with two shared boards and no --board"
[[ $("$lock" status --board two) == "two: free" ]] || fail "lock.sh --board two"
SOS_BOARDS_CONF=$tmp/absent "$lock" status >/dev/null 2>&1
[[ $? -eq 2 ]] || fail "lock.sh with no boards.conf and no --board"
"$lock" take --board two --who Bo --expect 7 >/dev/null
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
            "(146 KB needed, 142 KB free)\nsos> ")
want("the sync's refusal", mt.refusal(seen_707),
     "not enough free memory for a sync (146 KB needed, 142 KB free)")
want("send's refusal", mt.refusal("mail send: not enough free memory for a connection (not sent)\n"),
     "not enough free memory for a connection (not sent)")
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

if [[ $failed -eq 0 ]]; then
    echo "board scripts: all passed"
fi
exit "$failed"
