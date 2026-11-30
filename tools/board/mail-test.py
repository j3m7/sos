#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# A scripted board run of `mail` with a dedicated test account (docs/development.md, "Mail board
# run"): add the account on the console (the app password typed at the hidden prompt), check
# and list it, its folders, optionally a sync, the console-only refusals over SSH, and that the
# password appears nowhere: not in any output, the account file, dmesg or the logs. Then the
# account is removed again.
#
#   SOS_CONSOLE_PASSWORD=... tools/board/mail-test.py --who NAME [--folders] [--sync [--cap N]]
#
# The test account comes from a file of three lines, MAIL_TEST_HOST=, MAIL_TEST_USER= and
# MAIL_TEST_APP_PASSWORD=, at ~/.config/sos/mail-test.env (or $MAIL_TEST_ENV), mode 600, outside
# any repository. Without it the run is skipped (exit 0, "skipped"). Rules for that file (the
# user's): only this script reads it; the password is never printed, logged or put on a command
# line (it goes to the board only as typed console input), every transcript line has it masked,
# and the leak checks say only whether a piece of it was found. Never give it to CI. A login
# refused may mean the app password was revoked: it is reported, not retried.
#
# The slot must be yours (tools/board/lock.sh take --who NAME --expect T), and the board on an
# image with `mail`. It changes the card (the account file while it runs; with --sync, the
# account's mail in /var/mail/<account>, which `rm` can't remove and is left for the next run)
# and nothing else: no settings, no flashing. Exits 0 when every step passes (or skipped), 1 when
# one fails, 2 when it couldn't run.

import argparse
import os
import re
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import boardio  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
DEFAULT_PORT = "/dev/serial/by-id/usb-Raspberry_Pi_Pico_F94525FD61D9A1CC-if00"
ACCOUNT = "t1"                                  # the account name used on the board
ACCTS = "/var/conf/mail"                        # core/cardpaths.h CARD_MAIL_ACCOUNTS
MAILROOT = "/var/mail"                          # CARD_MAIL
PROMPT = re.escape(boardio.PROMPT) + r"$"


def load_env(path):
    cfg = {}
    with open(path) as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith("#") or "=" not in line:
                continue
            k, v = line.split("=", 1)
            k = k.strip()
            if k.startswith("export "):
                k = k[7:].strip()
            v = v.strip()
            if len(v) >= 2 and v[0] == v[-1] and v[0] in "'\"":
                v = v[1:-1]
            cfg[k] = v
    return cfg


class Run:
    def __init__(self, secrets, pieces):
        self.secrets = sorted((s for s in secrets if s), key=len, reverse=True)
        self.pieces = pieces
        self.results = []

    def mask(self, text):
        # The whole secrets, then every piece the leak checks look for: a board that echoed part
        # of the password shows a FAIL with ****, never the part.
        for s in self.secrets:
            text = text.replace(s, "****")
        for p in self.pieces:
            text = text.replace(p, "****")
        return text

    def leaks(self, text):
        return any(p in text for p in self.pieces)

    def show(self, text):
        sys.stdout.write(self.mask(text) + ("" if text.endswith("\n") else "\n"))
        sys.stdout.flush()

    def check(self, name, ok, note=""):
        self.results.append((name, ok))
        print(f"  {'PASS' if ok else 'FAIL'}  {name}{('  ' + note) if note else ''}", flush=True)

    def note(self, text):
        print(f"  NOTE  {self.mask(text)}", flush=True)


def answer(ch, run, text, until, timeout=30):
    """Answers a question: types text, returns the output up to `until` (a regex)."""
    ch.write(text + "\r")
    out = ch.wait_for(until, timeout)
    run.show(out)
    return out


def cmd(ch, run, line, timeout=30, until=None):
    if until:                                   # a command that asks a question
        ch.drain(quiet=0.3, limit=2.0)
        ch.write(line + "\r")
        out = ch.wait_for(until, timeout)
    else:
        out = ch.run(line, timeout=timeout)
    run.show(f"> {line}\n{out}")
    return out


def add_account(ch, run, host, user, cap, password):
    """mail add up to the password prompt, then the password; the output after it."""
    cmd(ch, run, f"mail add {ACCOUNT}", until=r"IMAP server: $")
    answer(ch, run, host, r"Port \[993\]: $")
    answer(ch, run, "", r"User name: $")
    answer(ch, run, user, r"From address \[[^\]]*\]: $")
    answer(ch, run, "", r"Messages to keep per folder \[\d+\]: $")
    out = answer(ch, run, str(cap) if cap else "", r"App password: $")
    ch.write(password + "\r")                   # typed, never echoed by the board
    out += ch.wait_for(PROMPT, 90)
    run.show(out)
    return out


def remove_account(ch, run):
    cmd(ch, run, f"mail remove {ACCOUNT}", until=r"\[y/N\] $")
    return answer(ch, run, "y", PROMPT)


def console_steps(ch, run, a, cfg):
    host, user, pw = cfg["MAIL_TEST_HOST"], cfg["MAIL_TEST_USER"], cfg["MAIL_TEST_APP_PASSWORD"]
    print("== console")
    # Mail refuses to log in while certificate dates can't be checked: the clock first. NTS
    # takes a few seconds, sometimes more.
    cmd(ch, run, "time sync")
    out = ""
    for _ in range(10):
        time.sleep(3)
        out = cmd(ch, run, "time")
        if re.search(r"^sync: +nts \d+s ago", out, re.M):
            break
    run.check("clock synced", re.search(r"^sync: +nts \d+s ago", out, re.M) is not None)

    out = cmd(ch, run, "mail accounts")
    if re.search(rf"^{ACCOUNT} ", out, re.M):    # a cut-short earlier run's account
        remove_account(ch, run)
        out = cmd(ch, run, "mail accounts")
    run.check("no test account before", not re.search(rf"^{ACCOUNT} ", out, re.M))

    out = add_account(ch, run, host, user, a.cap, pw)
    run.check("mail add logs in and saves", f"account '{ACCOUNT}' added" in out)
    if "login refused" in out:
        run.note("login refused: the app password may have been revoked; not retrying")
        return
    run.check("the password isn't echoed", not run.leaks(out))

    out = cmd(ch, run, "mail accounts")
    run.check("mail accounts lists it",
              re.search(rf"^{ACCOUNT} +\S+:993 +user \S+ +from \S+ +keep \d+\s*$", out, re.M)
              is not None)
    run.check("mail accounts shows no password", not run.leaks(out))
    run.check("the password opens", "won't open" not in out)

    out = cmd(ch, run, f"mail check {ACCOUNT}", timeout=90)
    run.check("mail check", "logged in to" in out and "and out again" in out)

    if a.folders:
        out = cmd(ch, run, f"mail folders {ACCOUNT}", timeout=180)
        run.check("mail folders lists folders",
                  re.search(rf"^{ACCOUNT} \(\S+\): \d+ folder\(s\)", out, re.M) is not None)
        run.check("mail folders: INBOX with counts",
                  re.search(r"^ +\d+ +\d+  INBOX\s*$", out, re.M) is not None)
        run.check("mail folders shows no password", not run.leaks(out))

    if a.sync:
        # Ctrl-C during a first sync: how long until the prompt (the state is saved on the way).
        ch.drain(quiet=0.3, limit=2.0)
        ch.write(f"mail sync {ACCOUNT} INBOX\r")
        ch.wait_for(r"logging in to", 60)
        time.sleep(6)
        t0 = time.monotonic()
        ch.write("\x03")
        out = ch.wait_for(PROMPT, 60)
        run.show(out)
        run.check("Ctrl-C during a sync returns to the prompt", True,
                  f"{time.monotonic() - t0:.2f} s after Ctrl-C")
        if "stopped" not in out:
            run.note("the sync ended before Ctrl-C (nothing new to download): Ctrl-C wasn't "
                     "exercised this time")
        out = cmd(ch, run, f"ls {MAILROOT}/{ACCOUNT}/tmp")
        run.check("no tmp/ leftovers after Ctrl-C", "0 files" in out or "no such file" in out)
        t0 = time.monotonic()
        out = cmd(ch, run, f"mail sync {ACCOUNT}", timeout=a.sync_timeout)
        run.check("mail sync: an INBOX line",
                  re.search(r"^INBOX: \d+ new.*kept of \d+ on the server", out, re.M) is not None,
                  f"{time.monotonic() - t0:.0f} s")
        run.check("mail sync shows no password", not run.leaks(out))
        out = cmd(ch, run, f"mail list {ACCOUNT}", timeout=300)
        run.check("mail list: numbered lines", re.search(r"^ +1 [N ][F ][A ]  ", out, re.M)
                  is not None)
        run.check("mail list shows no password", not run.leaks(out))
        out = cmd(ch, run, f"ls {MAILROOT}/{ACCOUNT}/cur", timeout=60)
        run.check("Maildir files in cur/", re.search(r"\.sos;2,[DFRST]*\s*$", out, re.M)
                  is not None)
        out = cmd(ch, run, f"mail sync {ACCOUNT}", timeout=300)
        run.check("a second sync: nothing new", re.search(r"^INBOX: 0 new", out, re.M) is not None)
        out = cmd(ch, run, f"mail read {ACCOUNT} 99999")
        run.check("mail read: no such message", "no message 99999" in out)
        if a.changes:
            # 2d, reversible only: flag the newest message, sync, then unflag it and sync again,
            # so the account is left as it was. (Deletes and moves change the account; they
            # need a test folder the owner agreed to, and aren't run here.)
            out = cmd(ch, run, f"mail list {ACCOUNT}", timeout=300)
            was = re.search(r"^ +1 ([N ])([F ])", out, re.M)
            if was and was.group(2) == " ":
                out = cmd(ch, run, f"mail flag {ACCOUNT} 1 flagged")
                run.check("mail flag: recorded", "flagged; sent at the next sync" in out)
                out = cmd(ch, run, f"mail list {ACCOUNT}", timeout=300)
                run.check("mail list shows the local flag", re.search(r"^ +1 [N ]F", out, re.M)
                          is not None)
                out = cmd(ch, run, f"mail sync {ACCOUNT} INBOX", timeout=300)
                run.check("mail sync sends the flag", "1 flag change(s) sent" in out)
                out = cmd(ch, run, f"mail flag {ACCOUNT} 1 unflagged")
                out = cmd(ch, run, f"mail sync {ACCOUNT} INBOX", timeout=300)
                run.check("mail sync sends the unflag (account as it was)",
                          "1 flag change(s) sent" in out)
            else:
                run.note("the newest message is already flagged: flag steps skipped")
            out = cmd(ch, run, f"mail delete {ACCOUNT} 99999")
            run.check("mail delete: no such message", "no message 99999" in out)
        out = cmd(ch, run, 'dmesg | grep "mail: sync"', timeout=30)
        for line in out.splitlines():
            if f"mail: sync {ACCOUNT}" in line:
                run.note(line.strip())

    out = cmd(ch, run, f"mail add {ACCOUNT}")
    run.check("adding it again is refused", "the account exists" in out)

    cmd(ch, run, "mail add t2", until=r"IMAP server: $")
    answer(ch, run, host, r"Port \[993\]: $")
    answer(ch, run, "", r"User name: $")
    answer(ch, run, user, r"From address \[[^\]]*\]: $")
    answer(ch, run, "", r"Messages to keep per folder \[\d+\]: $")
    answer(ch, run, "", r"App password: $")
    ch.write("not-the-password-0000\r")
    out = ch.wait_for(PROMPT, 90)
    run.show(out)
    run.check("a wrong password is refused", "login refused" in out)
    out = cmd(ch, run, "mail accounts")
    run.check("...and not saved", not re.search(r"^t2 ", out, re.M))

    cmd(ch, run, "mail add t3", until=r"IMAP server: $")
    ch.write("\x03")
    out = ch.wait_for(PROMPT, 10)
    run.show(out)
    run.check("Ctrl-C at a question cancels", "cancelled" in out)

    out = cmd(ch, run, f"cat {ACCTS}/{ACCOUNT}")
    run.check("the account file holds a sealed secret",
              re.search(r"^secret=[0-9a-f]{60,}$", out, re.M) is not None)
    run.check("the account file holds no password", not run.leaks(out))
    out = cmd(ch, run, "dmesg", timeout=30)
    run.check("dmesg: the account's addition logged", f"mail: account {ACCOUNT} added" in out)
    run.check("dmesg holds no password", not run.leaks(out))
    for f in ("auth.log", "daemon.log", "messages"):
        out = cmd(ch, run, f"cat /sys/log/{f}", timeout=30)
        run.check(f"/sys/log/{f} holds no password", not run.leaks(out))


def ssh_steps(run, a):
    print("== ssh")
    ch = boardio.Ssh(a.host, a.user)
    try:
        ch.login()
        out = cmd(ch, run, "mail accounts")
        run.check("ssh: mail accounts lists it", re.search(rf"^{ACCOUNT} ", out, re.M) is not None)
        out = cmd(ch, run, f"mail check {ACCOUNT}", timeout=90)
        run.check("ssh: mail check works", "and out again" in out)
        out = cmd(ch, run, "mail add x")
        run.check("ssh: mail add is refused", "only on the serial console" in out)
        out = cmd(ch, run, f"mail remove {ACCOUNT}")
        run.check("ssh: mail remove is refused", "mail remove: only on the serial console" in out)
        out = cmd(ch, run, f"rm {ACCTS}/{ACCOUNT}")
        run.check("ssh: rm in the accounts directory is refused", "not allowed" in out)
        out = cmd(ch, run, f"echo x > {ACCTS}/{ACCOUNT}")
        run.check("ssh: writing there is refused", "not allowed" in out)
        out = cmd(ch, run, "mail accounts")
        run.check("ssh: ...and the account is as it was",
                  re.search(rf"^{ACCOUNT} ", out, re.M) is not None)
        run.check("ssh: nothing shows the password", not run.leaks(out))
    finally:
        ch.close()


def cleanup(ch, run, port, console_pw):
    """Whatever happened before: no test account left behind. A question a failed step left
    open is cancelled; a console that died is opened again."""
    print("== cleanup")
    for attempt in range(2):
        try:
            if ch is None or attempt == 1:
                if ch is not None:
                    try:
                        ch.close()
                    except Exception:           # noqa: BLE001
                        pass
                ch = boardio.Console(port, console_pw)
                ch.login()
            ch.write("\x03")
            ch.drain(quiet=0.5, limit=3.0)
            out = cmd(ch, run, "mail accounts")
            if re.search(rf"^{ACCOUNT} ", out, re.M):
                out = remove_account(ch, run)
                run.check("mail remove", f"account '{ACCOUNT}' removed" in out)
            out = cmd(ch, run, "mail accounts")
            run.check("no test account after", not re.search(rf"^{ACCOUNT} ", out, re.M))
            break
        except Exception as e:                  # noqa: BLE001
            print(f"mail-test: cleanup: {run.mask(f'{type(e).__name__}: {e}')}", file=sys.stderr)
            if attempt == 1:
                run.check("cleanup", False)
    if ch is not None:
        try:
            ch.close()
        except Exception:                       # noqa: BLE001
            pass


def main():
    ap = argparse.ArgumentParser(description="Scripted mail run on a test board.")
    ap.add_argument("--who", required=True, help="your name in the board slot (lock.sh)")
    ap.add_argument("--board", default="dev-1", help="the slot's board name (default dev-1)")
    ap.add_argument("--host", default="sos", help="the board's SSH address (default sos)")
    ap.add_argument("--user", default=None, help="SSH user (default: ssh's own choice)")
    ap.add_argument("--port", default=DEFAULT_PORT, help="the console's serial port")
    ap.add_argument("--folders", action="store_true", help="also mail folders")
    ap.add_argument("--sync", action="store_true", help="also mail sync, list and read")
    ap.add_argument("--changes", action="store_true",
                    help="with --sync: mail flag and unflag, each sent by a sync (2d)")
    ap.add_argument("--cap", type=int, default=30,
                    help="messages kept per folder for the test account (default 30)")
    ap.add_argument("--sync-timeout", type=int, default=1500,
                    help="seconds a full sync may take (default 1500)")
    a = ap.parse_args()

    env = os.environ.get("MAIL_TEST_ENV", os.path.expanduser("~/.config/sos/mail-test.env"))
    if not os.path.exists(env):
        print(f"mail-test: skipped: no test account file ({env})")
        return 0
    cfg = load_env(env)
    missing = [k for k in ("MAIL_TEST_HOST", "MAIL_TEST_USER", "MAIL_TEST_APP_PASSWORD")
               if not cfg.get(k)]
    if missing:
        print(f"mail-test: {env} lacks {', '.join(missing)}", file=sys.stderr)
        return 2

    lock = os.path.join(ROOT, "tools", "board", "lock.sh")
    st = subprocess.run([lock, "status", "--board", a.board], capture_output=True, text=True)
    if f"held by {a.who}" not in st.stdout:
        print(f"mail-test: take the slot first: tools/board/lock.sh take --who {a.who!r} "
              f"--expect 20m\n  {st.stdout.strip()}", file=sys.stderr)
        return 2
    console_pw = os.environ.get("SOS_CONSOLE_PASSWORD")
    if not console_pw:
        print("mail-test: set SOS_CONSOLE_PASSWORD", file=sys.stderr)
        return 2
    if subprocess.run(["fuser", "-s", a.port]).returncode == 0:
        print(f"mail-test: {a.port} is open in another program (picocom?)", file=sys.stderr)
        return 2

    pw = cfg["MAIL_TEST_APP_PASSWORD"]
    pieces = {s[i:i + 4] for s in (pw, pw.replace(" ", "")) for i in range(max(0, len(s) - 3))
              if s[i:i + 4].strip() == s[i:i + 4]}
    run = Run([pw, pw.replace(" ", ""), console_pw], pieces)

    ch = None
    try:
        ch = boardio.Console(a.port, console_pw)
        ch.login()
        console_steps(ch, run, a, cfg)
        if not any(n == "mail add logs in and saves" and not ok for n, ok in run.results):
            ssh_steps(run, a)
    except Exception as e:                      # noqa: BLE001 - any error: masked, no traceback
        print(f"mail-test: {run.mask(f'{type(e).__name__}: {e}')}", file=sys.stderr)
        run.check("the run finished", False)
    finally:
        cleanup(ch, run, a.port, console_pw)

    failed = [n for n, ok in run.results if not ok]
    print(f"\n{len(run.results) - len(failed)} of {len(run.results)} passed"
          + (f"; failed: {failed}" if failed else ""))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
