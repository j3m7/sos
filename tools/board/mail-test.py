#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# A scripted board run of `mail` with a dedicated test account (docs/development.md, "Mail board
# run"): add the account on the console (the app password typed at the hidden prompt), check
# and list it, its folders, optionally a sync, the refusals over SSH (what needs root, for an
# ordinary login; what stays on the console, for root), and that the
# password appears nowhere: not in any output, the account file, dmesg or the logs. Then the
# account is removed again.
#
#   SOS_CONSOLE_PASSWORD=... tools/board/mail-test.py --who NAME [--folders] [--sync [--cap N]
#                            [--sync-stack]]
#
# --sync-stack, on a SOS_TEST_COMMANDS image (docs/design/ext4.md §12, decision 27): `mem stack
# sync` before the run's `mail sync`, so that sync counts core 0's stack peak from the end of its
# login (the TLS login's depth left out) and prints it at its end; the run reports that peak
# against decision 27's 4 KB. Without it the run and its checks are as before.
#
# The test account comes from a file of three lines, MAIL_TEST_HOST=, MAIL_TEST_USER= and
# MAIL_TEST_APP_PASSWORD= (and MAIL_TEST_SMTP_HOST= when it isn't the host mail add offers), at
# ~/.config/sos/mail-test.env (or $MAIL_TEST_ENV), mode 600, outside any repository. Without it the run is skipped (exit 0, "skipped"). Rules for that file (the
# user's): only this script reads it; the password is never printed, logged or put on a command
# line (it goes to the board only as typed console input), every transcript line has it masked,
# and the leak checks say only whether a piece of it was found. Never give it to CI. A login
# refused may mean the app password was revoked: it is reported, not retried.
#
# The slot must be yours (tools/board/lock.sh take --who NAME --expect T --note TEST), and the board on an
# image with `mail`. It changes the card (the account file while it runs; with --sync, the
# account's mail in /var/mail/0/<account>, which `rm` can't remove and is left for the next run)
# and nothing else: no settings, no flashing. (--script leaves empty directories in /var/mail/<uid>
# of the user it gave the account to.) Exits 0 when every step passes (or skipped), 1 when
# one fails, 2 when it couldn't run, 3 when none failed but the board refused a step up front for
# want of memory ("not enough free memory ..."): a clean refusal under load, reported as
# "REFUSED  <step>: <reason>", with the steps that needed it skipped and the rest run (#712).

import argparse
import base64
import email
import email.policy
import email.utils
import imaplib
import os
import re
import secrets
import ssl
import subprocess
import sys
import tempfile
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import boardio  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
ACCOUNT = "t1"                                  # the account name used on the board
# The account is root's (the console adds it, as uid 0): per user since permissions.md §9, so its
# file is /var/conf/mail/0/<name> and the rest of it in /var/mail/0/ (mail/mailpath.h).
ACCTS = "/var/conf/mail/0"                      # core/cardpaths.h CARD_MAIL_ACCOUNTS/<uid>
MAILROOT = "/var/mail/0"                        # CARD_MAIL/<uid>
DRAFTS = MAILROOT + "/_drafts/" + ACCOUNT       # email-send.md §2
OUTS = MAILROOT + "/_out/" + ACCOUNT
PROMPT = boardio.PROMPT_RE + r"$"
# The board refusing a mail command up front for want of memory: the sync's admission (mail_cmd.c,
# "not enough free memory for a sync (142 KB needed, 130 KB free; closing an SSH session may help)"),
# mail send's ("... to send (...)") and TLS's ("... for a TLS connection"). Not a failure of the
# run (#712).
REFUSED = re.compile(r"not enough free memory (?:for|to) [^\n(]*(?:\([^)\n]*\))?")
# An admission's figures (mail_admission(), mail_cmd.c): in all, or in one piece.
FIGURES = re.compile(r"\((\d+) KB needed(?: in one piece)?, (\d+) KB (?:the largest )?free[;)]")
EXIT_FAILED, EXIT_REFUSED = 1, 3


def refusal(text):
    """The board's refusal in `text` ("not enough free memory for a sync (...)"), or None."""
    m = REFUSED.search(text)
    return m.group(0).strip() if m else None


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
        self.refused = []                       # (step, the board's reason)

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

    def refuse(self, step, reason):
        """The board refused `step` up front (refusal()): neither a pass nor a fail."""
        self.refused.append((step, reason))
        print(f"  REFUSED  {step}: {self.mask(reason)}", flush=True)

    def exit_code(self):
        """0 all passed, EXIT_FAILED a step failed, EXIT_REFUSED none failed but one was refused."""
        if any(not ok for _, ok in self.results):
            return EXIT_FAILED
        return EXIT_REFUSED if self.refused else 0

    def summary(self):
        failed = [n for n, ok in self.results if not ok]
        text = (f"{len(self.results) - len(failed)} of {len(self.results)} passed"
                + (f"; failed: {failed}" if failed else ""))
        for step, reason in self.refused:
            text += f"\nrefused: {step}: {self.mask(reason)}"
        return text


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


SMTP = {"host": "", "port": 465}       # what `mail add` is told (main()): "" takes the host it offers


def smtp_answers(ch, run):
    """The answers from the SMTP server to its security: 587 with the STARTTLS offered for it."""
    answer(ch, run, SMTP["host"], r"SMTP port \[465\]: $")
    port = SMTP["port"]
    offered = "starttls" if port == 587 else "tls"
    answer(ch, run, "" if port == 465 else str(port),
           rf"SMTP security, tls or starttls \[{offered}\]: $")
    answer(ch, run, "", r"User name: $")


def smtp_shown():
    """How `mail accounts` shows the port and its security."""
    return f"{SMTP['port']}" + (" starttls" if SMTP["port"] == 587 else "")


def add_account(ch, run, host, user, cap, password):
    """mail add up to the password prompt, then the password; the output after it."""
    cmd(ch, run, f"mail add {ACCOUNT}", until=r"IMAP server: $")
    answer(ch, run, host, r"Port \[993\]: $")
    answer(ch, run, "", r"SMTP server( \[[^\]]*\])?: $")
    smtp_answers(ch, run)
    answer(ch, run, user, r"From address \[[^\]]*\]: $")
    answer(ch, run, "", r"Messages to keep per folder \[\d+\]: $")
    out = answer(ch, run, str(cap) if cap else "", r"App password: $")
    ch.write(password + "\r")                   # typed, never echoed by the board
    out += ch.wait_for(PROMPT, 90)
    run.show(out)
    return out


def remove_account(ch, run, name=ACCOUNT):
    """mail remove <name> (the console's root names another user's account as user/t1)."""
    cmd(ch, run, f"mail remove {name}", until=r"\[y/N\] $")
    return answer(ch, run, "y", PROMPT)


ADDED = []        # the test accounts this run added, as root's `mail accounts` names them (cleanup)


def test_accounts(out):
    """The test account's names in a `mail accounts` listing: t1, and for root's listing every
    user's as <user>/t1 (permissions.md §9)."""
    return re.findall(rf"^((?:[^\s/]+/)?{ACCOUNT}) ", out, re.M)


# --- the test folder on the server, from the host (2d) --------------------------------------------
#
# The owner agreed (2026-11-29) to a folder the board tests may change: "sos-test" (and
# "sos-test/moved" under it, for mail move). This script creates them if missing and APPENDs its
# own messages there, each with a random run id in its Subject and Message-ID; the board's
# delete and move steps touch only messages the script has checked carry that id, and the
# cleanup removes exactly them (moved to Trash, then expunged by UID from Trash). No other
# folder's mail is touched.

TEST_BOX = "sos-test"
MOVED_BOX = "sos-test/moved"


class HostImap:
    def __init__(self, cfg, run):
        self.run = run
        self.trash = None
        self.m = imaplib.IMAP4_SSL(cfg["MAIL_TEST_HOST"], 993,
                                   ssl_context=ssl.create_default_context())
        self.m.login(cfg["MAIL_TEST_USER"], cfg["MAIL_TEST_APP_PASSWORD"])

    @staticmethod
    def q(name):
        return '"' + name.replace("\\", "\\\\").replace('"', '\\"') + '"'

    def folders(self):
        typ, data = self.m.list()
        out = []
        for line in data or []:
            line = line.decode("utf-8", "replace") if isinstance(line, bytes) else str(line)
            m = re.match(r'\((?P<a>[^)]*)\) "(?:[^"]*)" (?P<n>.+)$', line)
            if not m:
                continue
            name = m.group("n").strip()
            if name.startswith('"') and name.endswith('"'):
                name = name[1:-1].replace('\\"', '"').replace("\\\\", "\\")
            out.append((m.group("a"), name))
        return out

    def ensure_boxes(self):
        have = {n for _, n in self.folders()}
        for box in (TEST_BOX, MOVED_BOX):
            if box not in have:
                self.m.create(self.q(box))
        for attrs, name in self.folders():
            if "\\Trash" in attrs:
                self.trash = name
        if not self.trash and "[Gmail]/Trash" in {n for _, n in self.folders()}:
            self.trash = "[Gmail]/Trash"

    def append(self, runid, k):
        subject = f"sos-test {runid} #{k}"
        msg = (f"From: sos-test <{runid}@sos-test.invalid>\r\n"
               f"To: sos-test <{runid}@sos-test.invalid>\r\n"
               f"Subject: {subject}\r\n"
               f"Date: {email.utils.formatdate(localtime=False)}\r\n"
               f"Message-ID: <{runid}-{k}@sos-test.invalid>\r\n\r\n"
               f"A test message of SOS's mail board run {runid}.\r\n").encode()
        typ, _ = self.m.append(self.q(TEST_BOX), None, None, msg)
        return typ == "OK"

    def uids(self, box, runid, k=None):
        """UIDs in box whose Subject holds this run's marker (and #k when given)."""
        typ, _ = self.m.select(self.q(box))
        if typ != "OK":
            return []
        marker = f"sos-test {runid} #{k}" if k else f"sos-test {runid}"
        typ, data = self.m.uid("SEARCH", "SUBJECT", self.q(marker))
        return data[0].split() if typ == "OK" and data and data[0] else []

    def flags(self, box, runid, k):
        u = self.uids(box, runid, k)
        if len(u) != 1:
            return None
        typ, data = self.m.uid("FETCH", u[0], "(FLAGS)")
        return (data[0].decode() if typ == "OK" and data and data[0] else "")

    def cleanup(self, runid):
        """This run's messages, wherever they are, to Trash and then expunged from Trash by UID."""
        for box in (TEST_BOX, MOVED_BOX):
            u = self.uids(box, runid)
            if u and self.trash:
                self.m.uid("MOVE", b",".join(u).decode(), self.q(self.trash))
        if self.trash:
            for uid in self.uids(self.trash, runid):
                # Right before deleting: this UID's Message-ID is the run's own, checked again.
                typ, data = self.m.uid("FETCH", uid, "(BODY.PEEK[HEADER.FIELDS (MESSAGE-ID)])")
                head = b"".join(p[1] for p in data or [] if isinstance(p, tuple))
                if typ != "OK" or f"<{runid}-".encode() not in head:
                    continue
                self.m.uid("STORE", uid, "+FLAGS", "(\\Deleted)")
                self.m.uid("EXPUNGE", uid)

    def sent_box(self):
        for attrs, name in self.folders():
            if "\\Sent" in attrs:
                return name
        return None

    def _uids_msgid(self, box, msgid):
        typ, _ = self.m.select(self.q(box))
        if typ != "OK":
            return []
        typ, data = self.m.uid("SEARCH", "HEADER", "Message-ID", self.q(msgid))
        return data[0].split() if typ == "OK" and data and data[0] else []

    def _is_ours(self, uid, msgid, runid):
        """This UID is the run's message: its Message-ID exactly, its Subject with the run id."""
        typ, data = self.m.uid("FETCH", uid, "(BODY.PEEK[HEADER.FIELDS (MESSAGE-ID SUBJECT)])")
        head = b"".join(p[1] for p in data or [] if isinstance(p, tuple))
        if typ != "OK":
            return False
        h = email.message_from_bytes(head, policy=email.policy.default)
        return (str(h["message-id"]).strip() == msgid
                and f"sos-test {runid} send" in str(h["subject"]))

    def by_msgid(self, box, msgid, runid):
        """The run's message in box (its raw bytes), or None."""
        for uid in self._uids_msgid(box, msgid):
            if self._is_ours(uid, msgid, runid):
                typ, data = self.m.uid("FETCH", uid, "(BODY.PEEK[])")
                raw = b"".join(p[1] for p in data or [] if isinstance(p, tuple))
                return raw if typ == "OK" else None
        return None

    def remove_msgid(self, msgid, runid):
        """D-4-2's narrow exception: exactly the run's message, from INBOX and Sent, to Trash and
        expunged there by UID, each UID checked again right before its STORE."""
        if not self.trash:
            return False
        for box in ("INBOX", self.sent_box()):
            if not box:
                continue
            for uid in self._uids_msgid(box, msgid):
                if self._is_ours(uid, msgid, runid):
                    self.m.uid("MOVE", uid, self.q(self.trash))
        for uid in self._uids_msgid(self.trash, msgid):
            if self._is_ours(uid, msgid, runid):
                self.m.uid("STORE", uid, "+FLAGS", "(\\Deleted)")
                self.m.uid("EXPUNGE", uid)
        boxes = [b for b in ("INBOX", self.sent_box(), self.trash) if b]
        return not any(self._uids_msgid(b, msgid) for b in boxes)

    def flag_list(self, uid):
        """The flags of uid in the selected folder, as text."""
        typ, data = self.m.uid("FETCH", uid, "(FLAGS)")
        return b" ".join(d if isinstance(d, bytes) else d[0] for d in data or []).decode() \
            if typ == "OK" else ""

    def close(self):
        try:
            self.m.logout()
        except Exception:                       # noqa: BLE001
            pass


def list_number(out, runid, k):
    """The `mail list` number of this run's message #k, or None."""
    for line in out.splitlines():
        m = re.match(r"^ +(\d+) ", line)
        if m and f"sos-test {runid} #{k}" in line:
            return m.group(1)
    return None


def upload(a, local, remote_dir, name):
    """A file onto the board's card over SFTP (directories made as needed)."""
    target = f"{a.user}@{a.host}" if a.user else a.host
    parts, path, lines = remote_dir.strip("/").split("/"), "", []
    for p in parts:
        path += "/" + p
        lines.append(f"-mkdir {path}")
    lines.append(f"put {local} {remote_dir}/{name}")
    p = subprocess.run(["sftp", "-q", "-o", "BatchMode=yes", "-b", "-", target],
                       input="\n".join(lines) + "\n", capture_output=True, text=True, timeout=60)
    return p.returncode == 0


def set_sent(ch, run, how):
    """mail sent <account> <how>, and mail accounts showing it."""
    out = cmd(ch, run, f"mail sent {ACCOUNT} {how}")
    run.check(f"mail sent {how}", f"now has sent={how}" in out)
    out = cmd(ch, run, "mail accounts")
    run.check(f"mail accounts shows sent {how}",
              re.search(rf"^{ACCOUNT} .* sent {how}\s*$", out, re.M) is not None)
    run.check("the password still opens", "won't open" not in out)


reply_drafts = []                                  # drafts reply_steps made (for the cleanup)


def reply_steps(ch, run, a, cfg, host, runid, msgid, subject, user):
    """4c (the user's approval of 2026-11-30): mail reply to the run's self-sent message, then
    mail send of that reply (a second message, to the test account itself again), \\Answered on
    the original. Returns the reply's Message-ID (for the cleanup), or None."""
    print("== reply (to the run's own message, sent to the test account itself)")
    out = cmd(ch, run, f"mail sync {ACCOUNT}", timeout=a.sync_timeout)
    run.check("mail sync INBOX gets the run's message", "INBOX:" in out)
    lst = cmd(ch, run, f"mail list {ACCOUNT}", timeout=120)
    n = None
    for line in lst.splitlines():
        m = re.match(r"^ +(\d+) ", line)
        if m and f"sos-test {runid} send" in line and "Re:" not in line:
            n = m.group(1)
    run.check("mail list shows the run's message", n is not None)
    if n is None:
        return None
    out = cmd(ch, run, f"mail reply {ACCOUNT} {n} | grep zzz")
    run.check("mail reply refuses a line", "not in a line" in out)
    # The editor opens on the draft: Ctrl-Q (nothing changed) back to the prompt.
    line = f"mail reply {ACCOUNT} {n}"
    out = clean_run(ch, line, keys="\x11", keys_after=6.0, timeout=90)
    run.show(f"> {line}\n{out[:400]}")
    m = re.search(r"draft (draft-\d+): ", out)
    run.check("mail reply writes a draft", m is not None)
    if not m:
        return None
    name = m.group(1)
    reply_drafts.append(name)
    run.check("mail reply says how to send it", f"send it with: mail send {ACCOUNT} {name}" in out)
    run.check("mail reply: the original will be marked", "won't be marked" not in out)
    text = cmd(ch, run, f"cat {DRAFTS}/{name}")
    run.check("draft: To is the account itself (its own message)", f"To: {user}" in text)
    run.check("draft: Re: subject, decoded", f"Subject: Re: {subject} caf\u00e9" in text)
    run.check("draft: In-Reply-To is the original", f"In-Reply-To: {msgid}" in text)
    run.check("draft: References ends with it", re.search(
        rf"^References: (.* )?{re.escape(msgid)}$", text, re.M) is not None)
    run.check("draft: the attribution and the quote",
              " wrote:" in text and f"> A test message of SOS's mail send, run {runid}." in text
              and "> .a line with a dot" in text)
    mark = cmd(ch, run, f"cat {DRAFTS}/{name}.re")
    run.check("the reply mark names the original (INBOX)",
              f"id {msgid}" in mark and re.search(r"^folder $", mark, re.M) is not None)
    pager = None
    if a.reply_kept:                # INBOX.state open in a pager: its save gets FR_LOCKED (#915)
        pager = boardio.Ssh(a.host, a.user)
        pager.login()
        pager.write(f"less {STATE_DIR}/INBOX.state\r")
        time.sleep(2.0)
    try:
        out = cmd(ch, run, f"mail send {ACCOUNT} {name}", timeout=60,
                  until=r"Send\? Type yes: $")
        run.check("mail send shows the reply", f"Re: {subject}" in out)
        out = answer(ch, run, "yes", PROMPT, timeout=180)
    finally:
        if pager:
            pager.write("q")
            time.sleep(1.0)
            pager.close()
    run.check("mail send: the reply sent", "mail send: sent to 1 recipient" in out)
    if a.reply_kept:
        run.check("the mark kept for the next sync",
                  "the message answered isn't marked so yet" in out
                  and "(the next mail sync marks it)" in out)
        kept = cmd(ch, run, f"ls -1A {STATE_DIR}/answered")
        run.check("one kept mark in the state's answered/", len(re.findall(r"\.re\b", kept)) == 1)
    else:
        run.check("no answered-mark complaint", "isn't marked so" not in out)
    out = cmd(ch, run, f'dmesg | grep "mail: {ACCOUNT}"', timeout=30)
    ids = re.findall(rf"mail: {ACCOUNT} (?:may have )?sent (<[0-9a-f]{{32}}@[^>\s]+>)", out)
    reply_msgid = ids[-1] if ids and ids[-1] != msgid else None
    run.check("dmesg: the reply logged with its own Message-ID", reply_msgid is not None)
    out = cmd(ch, run, f"ls -1A {DRAFTS}")
    run.check("the draft and its mark are gone", name not in out)
    lst = cmd(ch, run, f"mail list {ACCOUNT}", timeout=120)
    flags = None
    for line in lst.splitlines():
        m = re.match(rf"^ +{n} (.)(.)(.)  ", line)
        if m and f"sos-test {runid} send" in line:
            flags = m.group(3)
    if a.reply_kept:
        run.check("mail list: the original not answered yet (the mark is kept)", flags != "A")
    else:
        run.check("mail list shows the original answered (A)", flags == "A")
    if a.sync_edge:
        out = edge_sync(ch, run, a)
    else:
        out = cmd(ch, run, f"mail sync {ACCOUNT}", timeout=a.sync_timeout)
    if a.reply_kept:
        run.check("the sync marks the kept reply",
                  "replies sent earlier: 1 marked \\Answered\n" in out.replace("\r", ""))
        kept = cmd(ch, run, f"ls -1A {STATE_DIR}/answered")
        run.check("no kept mark left", ".re" not in kept)
    run.check("the sync sends the flag", "1 flag change(s) sent" in out)
    uids = [u for u in host._uids_msgid("INBOX", msgid) if host._is_ours(u, msgid, runid)]
    run.check("host: the original is \\Answered",
              bool(uids) and all("\\Answered" in host.flag_list(u) for u in uids))
    return reply_msgid


def edge_sync(ch, run, a):
    """--sync-edge (#915, a SOS_TEST_COMMANDS image, on the console): mail sync refused with the
    heap held down, which says what it needs; then held down to just that (plus 4 KB) it must be
    admitted and run through. The heap is released afterwards in any case. The sync's output.
    Too little left and the sync fails before its admission (the account and its key are read
    first: "out of memory"), so the hold steps up until the admission is what refuses it."""
    out = ""
    try:
        m = None
        for leave in range(60, 400, 40):
            held = cmd(ch, run, f"mem hold leave {leave}", timeout=60)
            if leave == 60:
                run.check("mem hold (a SOS_TEST_COMMANDS image)", "usage" not in held.lower())
            out = cmd(ch, run, f"mail sync {ACCOUNT}", timeout=120)
            cmd(ch, run, "mem release", timeout=60)
            m = FIGURES.search(out)
            if m or "out of memory" not in out:
                break
        run.check("mail sync refused short of memory says what it needs", m is not None)
        if not m:
            return out
        # mem hold's "leave" counts the heap unallocated, the admission heap_free(): they differ
        # by a few KB (seen 8), so each refusal's own figures set the next hold, to 1-4 KB over.
        leave = int(m.group(1)) + 4
        for _ in range(4):
            cmd(ch, run, f"mem hold leave {leave}", timeout=60)
            out = cmd(ch, run, f"mail sync {ACCOUNT}", timeout=a.sync_timeout)
            r = FIGURES.search(out)
            if not r:
                break
            cmd(ch, run, "mem release", timeout=60)
            leave += int(r.group(1)) - int(r.group(2)) + 2
        run.check("mail sync at its admission's edge: admitted and done",
                  "INBOX:" in out and "not enough free memory" not in out
                  and "out of memory" not in out)
    finally:
        cmd(ch, run, "mem release", timeout=60)
    return out


def clean_run(ch, line, **kw):
    """ch.run() for a full-screen command: its output without the screen's escapes."""
    return boardio.clean(ch.run(line, **kw))


def mem_numbers(text):
    """`mem`'s heap line and the mail and ssh/tls tags: in use and peaks, as a dict."""
    out = {}
    m = re.search(r"heap:\s+(\d+) in use, (\d+) top, (\d+) total", text)
    if m:
        out.update(in_use=int(m.group(1)), top=int(m.group(2)), total=int(m.group(3)))
    for tag in ("mail", "ssh/tls", "editor"):
        # Plus 2 W: "name sram psram, N peak" (in use: both pools added up)
        m = re.search(rf"^\s+{re.escape(tag)}\s+(\d+)(?:\s+(\d+))?, (\d+) peak", text, re.M)
        if m:
            out[tag] = (int(m.group(1)) + int(m.group(2) or 0), int(m.group(3)))
    return out


STATE_DIR = MAILROOT + "/_state/" + ACCOUNT    # <uid>/_state/<account>
# A line of `ls -l`: "-rw------- alice alice 2144 Dec 19 10:02 UTC INBOX.idx".
IDX_LINE = re.compile(r"^-\S+ +\S+ +\S+ +(\d+) (\w{3} [ \d]\d +\S+ \S+) +(\S+\.idx(?:\.new)?)\s*$", re.M)


def index_files(ch, run):
    """The summary index files (#961) in the account's state directory: name -> (size, date)."""
    out = cmd(ch, run, f"ls -lA {STATE_DIR}")
    return {m.group(3): (int(m.group(1)), m.group(2).strip()) for m in IDX_LINE.finditer(out)}


def index_steps(ch, run):
    """--index (#961, with --sync): the folders' summary index after the sync, and what a sync
    with nothing new costs (timed on any image: on one from before #961 there is no index, and
    only the time is noted). With an index: each .idx is whole records and INBOX's has one per
    file in cur/; a nothing-new sync in a later minute leaves every .idx as it was (same size
    and date: not rewritten); INBOX.idx removed is backfilled by the next sync."""
    print("== index (#961)")
    idx = index_files(ch, run)
    if not idx:
        run.note("no index files: an image from before #961; only the nothing-new sync is timed")
    else:
        run.check("no .idx.new left after a complete sync",
                  not any(n.endswith(".new") for n in idx), ", ".join(sorted(idx)))
        run.check("each .idx is a header and whole 176-byte records",
                  all(s >= 32 and (s - 32) % 176 == 0 for s, _ in idx.values()),
                  ", ".join(f"{n} {s}" for n, (s, _) in sorted(idx.items())))
        out = cmd(ch, run, f"ls -1A {MAILROOT}/{ACCOUNT}/cur", timeout=60)
        files = len(re.findall(r"^\S+\.sos:2,\S*\s*$", out, re.M))
        size = idx.get("INBOX.idx", (0, ""))[0]
        run.check("INBOX.idx has a record per message in cur/", size == 32 + 176 * files,
                  f"{size} bytes, {files} files")
    # A minute boundary first: the dates `ls` shows are to the minute, and a rewrite must change
    # INBOX.idx's.
    time.sleep(62 - time.localtime().tm_sec)
    t0 = time.monotonic()
    out = cmd(ch, run, f"mail sync {ACCOUNT}", timeout=300)
    took = time.monotonic() - t0
    run.check("a nothing-new sync (all folders)", re.search(r"^INBOX: 0 new", out, re.M)
              is not None, f"{took:.1f} s")
    run.note(f"nothing-new sync of all folders: {took:.1f} s")
    log = cmd(ch, run, f'dmesg | grep "mail: sync {ACCOUNT}"', timeout=30)
    for line in log.splitlines()[-12:]:
        if f"mail: sync {ACCOUNT}" in line:
            run.note(line.strip())
    mem = mem_numbers(cmd(ch, run, "mem"))
    run.note(f"mem after: in use {mem.get('in_use')}, top {mem.get('top')}, mail {mem.get('mail')}")
    if not idx:
        return
    again = index_files(ch, run)
    run.check("a nothing-new sync leaves every .idx as it was", again == idx,
              "; ".join(f"{n} {v}" for n, v in sorted(again.items())))
    cmd(ch, run, f"rm {STATE_DIR}/INBOX.idx")
    t0 = time.monotonic()
    out = cmd(ch, run, f"mail sync {ACCOUNT} INBOX", timeout=300)
    took = time.monotonic() - t0
    log = cmd(ch, run, f'dmesg | grep "mail: sync {ACCOUNT} INBOX"', timeout=30)
    last = [l for l in log.splitlines() if f"mail: sync {ACCOUNT} INBOX" in l][-1:]
    want = (idx["INBOX.idx"][0] - 32) // 176
    m = re.search(r"index (\d+) \((\d+) made, (\d+) backfilled\)", last[0] if last else "")
    # The backfill runs for up to a minute a folder (MAIL_SYNC_BACKFILL_MS, #962): all of them, or
    # as many as that minute allowed (the sync's own time: the log line may be cut before its ms).
    run.check("INBOX.idx removed: the next sync backfills it",
              m is not None and int(m.group(1)) == want and
              (int(m.group(3)) == want or (0 < int(m.group(3)) < want and took >= 60)),
              f"{took:.1f} s; {last[0].strip() if last else 'no log line'}")
    run.check("INBOX.idx back at its size", index_files(ch, run).get("INBOX.idx", (0,))[0] ==
              idx["INBOX.idx"][0])


def refetch_steps(ch, run):
    """#531: a message's file removed from cur/ (as an rm over SSH would) comes back with the
    next mail sync. The account's own mail only; the file is the sync's to rewrite."""
    print("== refetch (#531)")
    out = cmd(ch, run, f"ls -1A {MAILROOT}/{ACCOUNT}/cur", timeout=60)
    m = re.search(r"(\d+\.\d+\.sos:2,[DFRST]*)\s*$", out, re.M)
    run.check("a message file to remove", m is not None)
    if not m:
        return
    name = m.group(1)
    out = cmd(ch, run, f"rm '{MAILROOT}/{ACCOUNT}/cur/{name}'")
    out = cmd(ch, run, f"ls -1A {MAILROOT}/{ACCOUNT}/cur", timeout=60)
    run.check("the file is gone", name not in out)
    out = cmd(ch, run, f"mail sync {ACCOUNT} INBOX", timeout=300)
    run.check("mail sync downloads it again", "1 downloaded again: their files had gone" in out)
    out = cmd(ch, run, f"ls -1A {MAILROOT}/{ACCOUNT}/cur", timeout=60)
    run.check("the file is back", name in out)


def heap_steps(ch, run, a):
    """F030 (the user's reserve-policy question, via the Reviewer): the heap while mail commands
    run with three SSH sessions open and a fetch going. Read-only on the mail: mail list, mail
    read (the pager, quit with q) and mail reply (the editor, left with Ctrl-Q; its draft is
    removed). `mem` is sampled from another session while each is open. No code change."""
    print("== heap (F030)")
    sessions = []
    rows = []
    try:
        for _ in range(3):
            s = boardio.Ssh(a.host, a.user)
            s.login()
            sessions.append(s)
        probe, fetcher = sessions[0], sessions[1]
        rows.append(("3 SSH sessions open, idle", mem_numbers(probe.run("mem"))))
        steps = [
            ("mail list", f"mail list {ACCOUNT}", None),
            ("mail read (pager open)", f"mail read {ACCOUNT} 1", "q"),
            ("mail reply (editor open, draft)", f"mail reply {ACCOUNT} 1", "\x11"),
        ]
        for label, line, key in steps:
            fetcher.write("fetch https://letsencrypt.org/ /var/tmp/f030.html\r")
            time.sleep(0.5)                         # its TLS handshake under way
            ch.drain(quiet=0.3, limit=2.0)
            ch.write(line + "\r")
            time.sleep(3.0)
            during = mem_numbers(probe.run("mem"))
            if key:
                ch.write(key)
            out = boardio.clean(ch.wait_for(PROMPT, 90))
            fetcher.wait_for(boardio.PROMPT_RE + r"$", 60)
            after = mem_numbers(probe.run("mem"))
            rows.append((label + ", fetch running", during))
            rows.append((label + ": peaks after", after))
            m = re.search(r"draft (draft-\d+): ", out)
            if m:
                reply_drafts.append(m.group(1))
        probe.run("rm /var/tmp/f030.html")
    finally:
        for s in sessions:
            try:
                s.close()
            except Exception:                   # noqa: BLE001
                pass
    print("F030 heap numbers (bytes):")
    for label, n in rows:
        tags = ", ".join(f"{t} {v[0]} (peak {v[1]})" for t, v in n.items() if isinstance(v, tuple))
        print(f"  {label}: in use {n.get('in_use')}, top {n.get('top')} of {n.get('total')}; {tags}")
    run.check("heap numbers taken", all("in_use" in n for _, n in rows))
    for name in list(reply_drafts):
        cmd(ch, run, f"rm {DRAFTS}/{name}")
        cmd(ch, run, f"rm {DRAFTS}/{name}.re")


def send_steps(ch, run, a, cfg):
    """4b on the board (D-4-2, the user's approval of 2026-11-30): ONE message from the test
    account to its own address, its Subject marked with a run id. The host then removes exactly
    that message from INBOX and Sent: found by the Message-ID the board logged, with the Subject's
    run id checked again right before each STORE. Nothing else in INBOX is ever touched."""
    print("== send (one message to the test account itself)")
    runid = secrets.token_hex(4)
    user = cfg["MAIL_TEST_USER"]
    draft = f"sostest-{runid}"
    subject = f"sos-test {runid} send"
    text = (f"To: {user}\nSubject: {subject} caf\u00e9\n\n"
            f"A test message of SOS's mail send, run {runid}.\n.a line with a dot\nend\n")
    msgid = None
    reply_msgid = None
    host = None
    try:
        with tempfile.TemporaryDirectory() as tmp:
            local = os.path.join(tmp, draft)
            with open(local, "w", encoding="utf-8") as f:
                f.write(text)
            run.check("draft uploaded over SFTP", upload(a, local, DRAFTS, draft))
        out = cmd(ch, run, f"mail drafts {ACCOUNT}")
        run.check("mail drafts lists it",
                  re.search(rf"^{draft} +\d+  to \S+", out, re.M) is not None)
        out = cmd(ch, run, f"mail send {ACCOUNT} {draft}", timeout=60, until=r"Send\? Type yes: $")
        run.check("mail send shows the envelope",
                  "From:" in out and f"To:      {user}" in out and subject in out
                  and re.search(rf"Size: +\d+ bytes, via \S+:{SMTP['port']}", out) is not None)
        run.check("mail send shows the body's first lines", ".a line with a dot" in out)
        run.check("mail send shows no password", not run.leaks(out))
        if a.cut_append:
            # Ctrl-C as soon as the Sent copy starts (#481): the copy's IMAP session fails before
            # LIST, and its cleanup closes a source never opened.
            out = answer(ch, run, "yes", r"adding the copy to Sent", timeout=180)
            ch.write("\x03")
            out += ch.wait_for(PROMPT, 60)
            run.show(out)
        else:
            out = answer(ch, run, "yes", PROMPT, timeout=180)
        run.check("mail send: sent", "mail send: sent to 1 recipient" in out)
        if a.cut_append:
            run.check("mail send: the cut copy is reported, not in Sent",
                      "no copy is in Sent: stopped" in out and "the copy is kept in" in out)
        elif a.append:
            run.check("mail send: the copy went to Sent (sent append)",
                      re.search(r"^mail send: a copy is in \S", out, re.M) is not None)
        run.check("mail send shows no password (after)", not run.leaks(out))
        out = cmd(ch, run, f"mail drafts {ACCOUNT}")
        run.check("the sent draft is gone", draft not in out)
        out = cmd(ch, run, f'dmesg | grep "mail: {ACCOUNT}"', timeout=30)
        m = re.findall(rf"mail: {ACCOUNT} (?:may have )?sent (<[0-9a-f]{{32}}@[^>\s]+>)", out)
        msgid = m[-1] if m else None
        run.check("dmesg: the send logged with its Message-ID", msgid is not None)
        run.check("dmesg holds no address of the message", user not in "".join(
            l for l in out.splitlines() if " sent " in l))
        if not msgid:
            return
        host = HostImap(cfg, run)
        host.ensure_boxes()
        found = None
        for _ in range(20):                         # delivery to one's own INBOX takes seconds
            found = host.by_msgid("INBOX", msgid, runid)
            if found:
                break
            time.sleep(3)
        run.check("host: it arrived in INBOX", bool(found))
        if found:
            msg = email.message_from_bytes(found, policy=email.policy.default)
            run.check("host: the subject decodes as written",
                      str(msg["subject"]) == f"{subject} caf\u00e9")
            body = msg.get_content() if not msg.is_multipart() else ""
            run.check("host: the body is as written",
                      ".a line with a dot" in body and runid in body)
            run.check("host: no Bcc header", msg["bcc"] is None)
        sent = host.sent_box()
        run.check("host: a copy is in Sent",
                  bool(sent and host.by_msgid(sent, msgid, runid)))
        if a.append and sent:
            # Gmail keeps its own copy too and may fold the APPENDed one into it (same
            # Message-ID): count both ways, the board's line above is the APPEND's check.
            ours = [u for u in host._uids_msgid(sent, msgid) if host._is_ours(u, msgid, runid)]
            # A self-sent message is ONE Gmail message under the INBOX and Sent labels, with one
            # set of flags: unread in INBOX means unread in Sent too, whatever the APPEND said.
            # So the flags are noted, not checked (the 2026-11-30 run: 1 copy, not \Seen).
            seen = ["\\Seen" in host.flag_list(u) for u in ours]
            run.note(f"host: {len(ours)} copies with the run's Message-ID in Sent, "
                     f"{sum(seen)} marked read")
        out = cmd(ch, run, f"ls -1A {OUTS}")
        if a.cut_append:
            run.check("the .eml is kept after the cut copy", msgid[1:33] in out)
        else:
            run.check("the .eml is removed after the send" + (" and the copy" if a.append else ""),
                      msgid[1:33] not in out)
        if a.reply and found:
            reply_msgid = reply_steps(ch, run, a, cfg, host, runid, msgid, subject, user)
    finally:
        # The card: anything the run left (a draft not sent, a "maybe" mark, the .eml). Only
        # AFTER the checks above: a cleanup that removes what the firmware should have removed
        # hides the bug (the #463 run never saw the .eml left behind, found by #466).
        try:
            cmd(ch, run, f"rm {DRAFTS}/{draft}")
            cmd(ch, run, f"rm {DRAFTS}/{draft}.maybe")
            for left in reply_drafts:
                cmd(ch, run, f"rm {DRAFTS}/{left}")
                cmd(ch, run, f"rm {DRAFTS}/{left}.re")
                cmd(ch, run, f"rm {DRAFTS}/{left}.maybe")
            if reply_msgid:
                cmd(ch, run, f"rm {OUTS}/{reply_msgid[1:33]}.eml")
            if msgid:
                cmd(ch, run, f"rm {OUTS}/{msgid[1:33]}.eml")
        except Exception:                           # noqa: BLE001
            pass
        if msgid:
            if host is None:
                host = HostImap(cfg, run)
                host.ensure_boxes()
            run.check("host: the run's message removed from INBOX and Sent",
                      host.remove_msgid(msgid, runid))
        if reply_msgid:
            run.check("host: the run's reply removed from INBOX and Sent",
                      host.remove_msgid(reply_msgid, runid))
        if a.reply and msgid:
            # The card's copies of the two: the next sync drops what the server no longer has.
            out = cmd(ch, run, f"mail sync {ACCOUNT}", timeout=a.sync_timeout)
        if host:
            host.close()


def changes_steps(ch, run, a, cfg):
    """2d on the board, confined to this run's own messages in the test folders."""
    print("== changes (sos-test)")
    runid = secrets.token_hex(4)
    host = HostImap(cfg, run)
    try:
        host.ensure_boxes()
        run.check("host: sos-test and sos-test/moved exist", True, f"Trash is {host.trash}")
        run.check("host: three marked messages appended",
                  all(host.append(runid, k) for k in (1, 2, 3)))
        out = cmd(ch, run, f"mail sync {ACCOUNT} {TEST_BOX}", timeout=300)
        run.check("mail sync sos-test", re.search(r"^sos-test: \d+ new", out, re.M) is not None)
        lst = cmd(ch, run, f"mail list {ACCOUNT} {TEST_BOX}", timeout=120)
        n1, n2, n3 = (list_number(lst, runid, k) for k in (1, 2, 3))
        run.check("the run's messages are listed", None not in (n1, n2, n3))
        if None in (n1, n2, n3):
            return
        # Flag #1, move #2, delete #3: each number checked against the marker just above.
        out = cmd(ch, run, f"mail flag {ACCOUNT} {n1} flagged {TEST_BOX}")
        run.check("mail flag #1", "flagged; sent at the next sync" in out)
        out = cmd(ch, run, f"mail move {ACCOUNT} {n2} {MOVED_BOX} {TEST_BOX}", timeout=120)
        run.check("mail move #2", "moved here" in out)
        lst = cmd(ch, run, f"mail list {ACCOUNT} {TEST_BOX}", timeout=120)
        n3 = list_number(lst, runid, 3)
        run.check("#3 still marked before its delete", n3 is not None)
        if n3 is None:
            return
        out = cmd(ch, run, f"mail delete {ACCOUNT} {n3} {TEST_BOX}")
        run.check("mail delete #3", "moved to Trash at the next sync" in out)
        out = cmd(ch, run, f"mail sync {ACCOUNT} {TEST_BOX}", timeout=300)
        run.check("the sync sends all three",
                  "1 flag change(s) sent" in out and "1 moved to Trash" in out and "1 moved" in out)
        f1 = host.flags(TEST_BOX, runid, 1)
        run.check("host: #1 is flagged", f1 is not None and "\\Flagged" in f1)
        run.check("host: #2 is in sos-test/moved", len(host.uids(MOVED_BOX, runid, 2)) == 1
                  and not host.uids(TEST_BOX, runid, 2))
        run.check("host: #3 is in Trash", host.trash is not None and
                  len(host.uids(host.trash, runid, 3)) == 1 and not host.uids(TEST_BOX, runid, 3))
        if host.trash:
            # The permanent delete, only of #3, in Trash, after checking its marker there.
            out = cmd(ch, run, f'mail sync {ACCOUNT} "{host.trash}"', timeout=600)
            lst = cmd(ch, run, f'mail list {ACCOUNT} "{host.trash}"', timeout=300)
            nt = list_number(lst, runid, 3)
            run.check("#3 is listed in Trash, marked", nt is not None)
            if nt is not None:
                out = cmd(ch, run, f'mail delete {ACCOUNT} {nt} "{host.trash}"',
                          until=r"\[y/N\] $")
                out = answer(ch, run, "y", PROMPT)
                run.check("mail delete in Trash asks and records it",
                          "deleted for good on the server at the next sync" in out)
                out = cmd(ch, run, f'mail sync {ACCOUNT} "{host.trash}"', timeout=600)
                run.check("the sync reports the permanent delete", "permanently deleted 1" in out)
                run.check("host: #3 is gone from Trash", not host.uids(host.trash, runid, 3))
    finally:
        host.cleanup(runid)
        left = sum(len(host.uids(b, runid)) for b in (TEST_BOX, MOVED_BOX) + ((host.trash,)
                                                                        if host.trash else ()))
        run.check("host: none of the run's messages left", left == 0)
        host.close()



SYNC_STACK = re.compile(r"^mail sync: stack: peak (\d+) of (\d+) bytes", re.M)


def sync_stack_arm(ch, run):
    """--sync-stack: `mem stack sync` (a SOS_TEST_COMMANDS image), for the next mail sync."""
    out = cmd(ch, run, "mem stack sync")
    run.check("mem stack sync: the next mail sync counts its own stack peak",
              "the next mail sync" in out, "" if "the next mail sync" in out else
              "is this a SOS_TEST_COMMANDS image?")


def sync_stack_report(run, out):
    """--sync-stack: the peak the sync printed at its end, against decision 27's 4 KB."""
    m = SYNC_STACK.search(out)
    run.check("mail sync: its own stack peak, from its login's end", m is not None)
    if m:
        peak = int(m.group(1))
        run.note(f"sync-only stack peak: {peak} of {m.group(2)} bytes; decision 27's 4096: "
                 + ("within" if peak <= 4096 else f"over by {peak - 4096} (rerun to confirm)"))


def sync_steps(ch, run, a, cfg):
    """--sync: Ctrl-C mid-sync, a sync, list, read and the rest. A sync the board refuses up front
    for want of memory is reported as refused, and the steps that need it are skipped (#712)."""
    # Ctrl-C during a first sync: how long until the prompt (the state is saved on the way).
    ch.drain(quiet=0.3, limit=2.0)
    ch.write(f"mail sync {ACCOUNT} INBOX\r")
    out = ch.wait_for(r"logging in to|" + REFUSED.pattern, 60)
    if refusal(out):                            # refused up front: no sync to test (#712)
        out += ch.wait_for(PROMPT, 30)          # the rest of the line: "(146 KB needed, ...)"
        run.show(out)
        run.refuse("mail sync", refusal(out))
        return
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
    out = cmd(ch, run, f"ls -A {MAILROOT}/{ACCOUNT}/tmp | wc")
    run.check("no tmp/ leftovers after Ctrl-C", re.search(r"^\s*0 0 0\s*$", out, re.M) is not None
              and ("ls:" not in out or "no such file" in out))
    if a.sync_stack:
        sync_stack_arm(ch, run)
    t0 = time.monotonic()
    out = cmd(ch, run, f"mail sync {ACCOUNT}", timeout=a.sync_timeout)
    why = refusal(out)
    if why:                                     # the steps below need this sync (#712)
        run.refuse("mail sync", why)
        return
    if a.sync_stack:
        sync_stack_report(run, out)
    run.check("mail sync: an INBOX line",
              re.search(r"^INBOX: \d+ new.*kept of \d+ on the server", out, re.M) is not None,
              f"{time.monotonic() - t0:.0f} s")
    run.check("mail sync shows no password", not run.leaks(out))
    out = cmd(ch, run, f"mail list {ACCOUNT}", timeout=300)
    run.check("mail list: numbered lines", re.search(r"^ +1 [N ][F ][A ]  ", out, re.M)
              is not None)
    run.check("mail list shows no password", not run.leaks(out))
    out = cmd(ch, run, f"ls -1A {MAILROOT}/{ACCOUNT}/cur", timeout=60)
    run.check("Maildir files in cur/", re.search(r"\.sos:2,[DFRST]*\s*$", out, re.M)
              is not None)
    out = cmd(ch, run, f"mail sync {ACCOUNT}", timeout=300)
    why = refusal(out)
    if why:
        run.refuse("a second mail sync", why)
        return
    run.check("a second sync: nothing new", re.search(r"^INBOX: 0 new", out, re.M) is not None)
    out = cmd(ch, run, f"mail read {ACCOUNT} 99999")
    run.check("mail read: no such message", "no message 99999" in out)
    if a.refetch:
        refetch_steps(ch, run)
    if a.index:
        index_steps(ch, run)
    if a.changes:
        changes_steps(ch, run, a, cfg)
        out = cmd(ch, run, f"mail delete {ACCOUNT} 99999")
        run.check("mail delete: no such message", "no message 99999" in out)
    out = cmd(ch, run, 'dmesg | grep "mail: sync"', timeout=30)
    for line in out.splitlines():
        if f"mail: sync {ACCOUNT}" in line:
            run.note(line.strip())


def console_steps(ch, run, a, cfg):
    host, user, pw = cfg["MAIL_TEST_HOST"], cfg["MAIL_TEST_USER"], cfg["MAIL_TEST_APP_PASSWORD"]
    print("== console")
    # Mail refuses to log in while certificate dates can't be checked: the clock first. NTS
    # takes a few seconds, sometimes more.
    cmd(ch, run, "timectl sync")
    out = ""
    for _ in range(10):
        time.sleep(3)
        out = cmd(ch, run, "timectl")
        if re.search(r"^sync: +nts \d+s ago", out, re.M):
            break
    run.check("clock synced", re.search(r"^sync: +nts \d+s ago", out, re.M) is not None)

    out = cmd(ch, run, "mail accounts")
    if re.search(rf"^{ACCOUNT} ", out, re.M):    # a cut-short earlier run's account
        remove_account(ch, run)
        out = cmd(ch, run, "mail accounts")
    run.check("no test account before", not re.search(rf"^{ACCOUNT} ", out, re.M))

    ADDED.append(ACCOUNT)
    out = add_account(ch, run, host, user, a.cap, pw)
    run.check("mail add logs in and saves", f"account '{ACCOUNT}' added" in out)
    if "login refused" in out:
        run.note("login refused: the app password may have been revoked; not retrying")
        return
    run.check("the password isn't echoed", not run.leaks(out))
    # dmesg now, while the add's line is among its newest: the ring is a fixed size, and by the
    # end of a run with --sync, --heap or --send the sync's lines have pushed it out (#851).
    # The whole of it, for the leak check too: the end's dmesg no longer reaches back to the add.
    out = cmd(ch, run, "dmesg", timeout=30)
    run.check("dmesg: the account's addition logged", f"mail: account {ACCOUNT} added" in out)
    run.check("dmesg holds no password (after the add)", not run.leaks(out))

    out = cmd(ch, run, "mail accounts")
    run.check("mail accounts lists it",
              re.search(rf"^{ACCOUNT} +\S+:993 +smtp \S+:{smtp_shown()} +user \S+ +from \S+ +keep \d+ +"
                        r"sent (server|append)\s*$", out, re.M) is not None)
    want_sent = "server" if host == "imap.gmail.com" else "append"
    run.check(f"sent={want_sent} for {host} (D-4-3)", f"sent {want_sent}" in out)
    run.check("mail accounts shows no password", not run.leaks(out))
    run.check("the password opens", "won't open" not in out)

    out = cmd(ch, run, f"mail check {ACCOUNT}", timeout=90)
    if refusal(out):                            # no connection under load (#712)
        run.refuse("mail check", refusal(out))
    else:
        run.check("mail check", "logged in to" in out and "and out again" in out)
        run.check("mail check logs in to SMTP too",
                  "(SMTP)..." in out
                  and re.search(r"logged in to \S+ and "
                                + (re.escape(SMTP["host"]) or r"smtp\.\S+") + " as", out) is not None)
    run.check("mail check shows no password", not run.leaks(out))

    if a.folders:
        out = cmd(ch, run, f"mail folders {ACCOUNT}", timeout=180)
        run.check("mail folders lists folders",
                  re.search(rf"^{ACCOUNT} \(\S+\): \d+ folder\(s\)", out, re.M) is not None)
        run.check("mail folders: INBOX with counts",
                  re.search(r"^ +\d+ +\d+  INBOX\s*$", out, re.M) is not None)
        run.check("mail folders shows no password", not run.leaks(out))

    if a.sync:
        sync_steps(ch, run, a, cfg)

    out = cmd(ch, run, f"mail sent {ACCOUNT} sideways")
    run.check("mail sent: a bad value is refused", "say server" in out)
    out = cmd(ch, run, f"mail sent {ACCOUNT} {want_sent}")
    run.check("mail sent: the same value changes nothing", f"already has sent={want_sent}" in out)

    if a.heap:
        heap_steps(ch, run, a)

    if a.send:
        if a.append:
            set_sent(ch, run, "append")
        try:
            send_steps(ch, run, a, cfg)
        finally:
            if a.append:
                set_sent(ch, run, want_sent)

    out = cmd(ch, run, f"mail add {ACCOUNT}")
    run.check("adding it again is refused", "the account exists" in out)

    cmd(ch, run, "mail add t2", until=r"IMAP server: $")
    answer(ch, run, host, r"Port \[993\]: $")
    answer(ch, run, "", r"SMTP server( \[[^\]]*\])?: $")
    smtp_answers(ch, run)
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
    run.check("dmesg holds no password", not run.leaks(out))
    # Only the files' mail lines, the last of them: a board's logs grow to hundreds of KB over a
    # day of runs, and printing them whole over the console outran the timeout (#613's run). The
    # lines this run wrote are mail lines and recent, which is where a password would show.
    for f in ("auth.log", "daemon.log", "user.log"):     # the board has no "messages"
        out = cmd(ch, run, f"cat /sys/log/{f} | grep mail | tail 100", timeout=60)
        run.check(f"/sys/log/{f} holds no password", not run.leaks(out))


# --- open mail files hold the card (#849) -----------------------------------------------------------
#
# `sd unmount` (root) must be refused while mail has a file open: a sync's download, a
# message being rendered (mail read, mail reply) and one a part is saved from; and work once the
# command is done. The mail commands run over SSH while the console asks; the refusal says how
# many holders there are. The message is the run's own, APPENDed by the host to sos-test (no
# send) and removed with the rest of the run's messages.

HOLDS_RX = re.compile(r"files are open \((\d+) holders?")


def big_message(runid, k):
    """The run's message #k: about 850 KB (under the 1 MB size cap, so it is stored whole), a long
    text part and a 450 KB attachment, so that each command keeps its files open a while."""
    text = "".join(f"Line {i} of the text of SOS's holds run {runid}, quoted by mail reply.\r\n"
                   for i in range(3000))
    blob = base64.encodebytes(secrets.token_bytes(450 * 1024)).decode().replace("\n", "\r\n")
    b = f"sos-{runid}"
    return (f"From: sos-test <{runid}@sos-test.invalid>\r\n"
            f"To: sos-test <{runid}@sos-test.invalid>\r\n"
            f"Subject: sos-test {runid} #{k}\r\n"
            f"Date: {email.utils.formatdate(localtime=False)}\r\n"
            f"Message-ID: <{runid}-{k}@sos-test.invalid>\r\n"
            f"MIME-Version: 1.0\r\n"
            f'Content-Type: multipart/mixed; boundary="{b}"\r\n\r\n'
            f"--{b}\r\nContent-Type: text/plain; charset=us-ascii\r\n\r\n{text}"
            f"--{b}\r\nContent-Type: application/octet-stream\r\n"
            f'Content-Disposition: attachment; filename="holds-{runid}.bin"\r\n'
            f"Content-Transfer-Encoding: base64\r\n\r\n{blob}"
            f"--{b}--\r\n").encode()


def unmount_probe(ch, run, busy, limit):
    """`sd unmount` again and again while busy() (and then once more): the holder counts of the
    refusals, and whether one worked. A working one is undone at once (sd mount). One that works
    while the SSH command is still busy is fine when it came after the command's last close
    (the prompt not yet read): whether the command was cut, its own output says."""
    counts, worked = [], False
    end = time.monotonic() + limit
    while time.monotonic() < end:
        still = busy()
        out = ch.run("sd unmount", timeout=30)
        m = HOLDS_RX.search(out)
        if m:
            counts.append(int(m.group(1)))
        elif "safe to remove" in out:
            ch.run("sd mount", timeout=60)
            worked = True
            break
        if not still:
            break
    return counts, worked


def in_thread(fn):
    box = {}
    t = threading.Thread(target=lambda: box.setdefault("out", fn()), daemon=True)
    t.start()
    return t, box


def ssh_user(s):
    """Who an SSH session is, from the board: "root" if its prompt is a root shell's, else the name in
    its home directory (pwd: /home/<name>); None if that can't be told."""
    out = s.run("pwd")
    if boardio.is_root_prompt(s.last_prompt):
        return "root"
    m = re.search(r"^/home/([^/\s]+)\s*$", out, re.M)
    return m.group(1) if m else None


def holds_steps(ch, run, a, cfg):
    print("== holds (sd unmount while mail has files open, #849)")
    runid = secrets.token_hex(4)
    host = HostImap(cfg, run)
    s = boardio.Ssh(a.host, a.user)
    saved = None
    mine = False                                # the SSH user's own t1 is on the board
    try:
        host.ensure_boxes()
        # Six: one batch of about 5 MB, so batch.part stays open long enough to be seen.
        ok = all(host.m.append(host.q(TEST_BOX), None, None, big_message(runid, k))[0] == "OK"
                 for k in range(1, 7))
        run.check("host: the run's six 850 KB messages appended to sos-test", ok)
        s.login()
        user = ssh_user(s)
        if user is None:
            run.check("holds: who the SSH session is (prompt and pwd)", False,
                      "can't tell the user: pass --user, or check the board's pwd")
            return
        # Accounts are per user (permissions.md §9). The console's t1 is root's: an SSH user who
        # isn't root adds a t1 of their own to sync, and the console, which is root, names it
        # <user>/t1 and finds its files in that user's /var/mail/<uid>.
        acct, mroot = ACCOUNT, MAILROOT
        if user != "root":
            out = cmd(s, run, "mail accounts")
            if re.search(rf"^{ACCOUNT} ", out, re.M):          # not ours to remove
                run.check(f"holds: {user} has no {ACCOUNT} before", False,
                          f"remove {user}'s {ACCOUNT} first: this run only removes what it adds")
                return
            ADDED.append(f"{user}/{ACCOUNT}")
            out = add_account(s, run, cfg["MAIL_TEST_HOST"], cfg["MAIL_TEST_USER"], a.cap,
                              cfg["MAIL_TEST_APP_PASSWORD"])
            mine = f"account '{ACCOUNT}' added" in out
            run.check(f"holds: mail add as {user} logs in and saves", mine)
            run.check("holds: the password isn't echoed", not run.leaks(out))
            if not mine:
                return
            acct = f"{user}/{ACCOUNT}"
            out = cmd(ch, run, f"ls -l {MAILROOT.rsplit('/', 1)[0]}", timeout=30)
            m = re.search(rf"^d\S+\s+{re.escape(user)}\s.*\s(\d+)/?\s*$", out, re.M)
            run.check(f"holds: {user}'s mail directory found", m is not None)
            if not m:
                return
            mroot = f"{MAILROOT.rsplit('/', 1)[0]}/{m.group(1)}"
        maildir = f"{mroot}/{ACCOUNT}/.{TEST_BOX}"     # Maildir++: a folder is .<name>

        # The sync: probed once its batch.part is open (the login and listing hold nothing).
        t, box = in_thread(lambda: s.run(f"mail sync {ACCOUNT} {TEST_BOX}", timeout=600))
        seen = False
        for _ in range(600):
            if not t.is_alive():
                break
            if "batch.part" in ch.run(f"ls -1A {maildir}/tmp", timeout=30):
                seen = True
                break
        counts, worked = unmount_probe(ch, run, t.is_alive, 600)
        t.join(600)
        out = box.get("out", "")
        run.show(f"> mail sync {ACCOUNT} {TEST_BOX}  (over SSH)\n{out}")
        run.check("sync: refused during the download", seen and bool(counts),
                  f"holders {counts}" if counts else "the download wasn't caught open")
        run.check("sync: the message downloaded", re.search(r"^sos-test: [1-9]\d* new", out, re.M)
                  is not None)
        if not worked:
            _, worked = unmount_probe(ch, run, lambda: False, 30)
        run.check("sync: sd unmount works after it", worked)

        lst = cmd(ch, run, f"mail list {acct} {TEST_BOX}", timeout=120)
        n = list_number(lst, runid, 1)
        run.check("the run's message is listed", n is not None)
        if n is None:
            return

        def command(label, line, ok_rx, keys=None):
            for attempt in range(3):            # the window is a second or two: up to 3 tries
                if keys:                        # the editor: left with Ctrl-Q once probed
                    s.drain(quiet=0.3, limit=2.0)
                    s.write(line + "\r")
                    time.sleep(0.3)
                    counts, worked = unmount_probe(ch, run, lambda: True, 30)
                    s.write(keys)               # (the editor open on the draft holds nothing)
                    out = boardio.clean(s.wait_for(boardio.PROMPT_RE + r"$", 90))
                else:
                    t, box = in_thread(lambda: s.run(line, timeout=300))
                    time.sleep(0.2)
                    counts, worked = unmount_probe(ch, run, t.is_alive, 300)
                    t.join(300)
                    out = box.get("out", "")
                run.show(f"> {line}  (over SSH, try {attempt + 1})\n{out}")
                reply_drafts.extend(re.findall(r"draft (draft-\d+): ", out))
                if counts:
                    break                       # else the console may have asked first: again
            run.check(f"{label}: refused while it runs", bool(counts), f"holders {counts}")
            run.check(f"{label}: it worked", re.search(ok_rx, out) is not None)
            if not worked:
                _, worked = unmount_probe(ch, run, lambda: False, 30)
            run.check(f"{label}: sd unmount works after it", worked)
            return out

        command("mail read", f"mail read {ACCOUNT} {n} {TEST_BOX} | grep zzzz-none", r"^$|\A\s*\Z")
        out = command("mail save", f"mail save {ACCOUNT} {n} 2 -f {TEST_BOX}",
                      r"mail save: part 2, .*written to")
        m = re.search(r"written to (\S+)", out)
        saved = m.group(1).rstrip(".") if m else None
        command("mail reply", f"mail reply {ACCOUNT} {n} {TEST_BOX}", r"draft draft-\d+",
                keys="\x11")
    finally:
        if mine:                                # the account this section added, removed on any path
            try:
                out = remove_account(s, run)
                gone = f"account '{ACCOUNT}' removed" in out
                if gone:
                    ADDED.remove(f"{user}/{ACCOUNT}")
                run.check(f"holds: mail remove as {user}", gone)
            except Exception as e:              # noqa: BLE001
                print(f"mail-test: holds: removing {user}'s {ACCOUNT}: "
                      f"{run.mask(f'{type(e).__name__}: {e}')}", file=sys.stderr)
                run.check(f"holds: mail remove as {user}", False)
        try:
            s.close()
        except Exception:                       # noqa: BLE001
            pass
        if saved:
            cmd(ch, run, f"rm {saved}")
        for name in list(reply_drafts):
            cmd(ch, run, f"rm {mroot}/_drafts/{ACCOUNT}/{name}")
            cmd(ch, run, f"rm {mroot}/_drafts/{ACCOUNT}/{name}.re")
        host.cleanup(runid)
        left = sum(len(host.uids(b, runid)) for b in (TEST_BOX,) + ((host.trash,)
                                                                   if host.trash else ()))
        run.check("host: none of the run's messages left", left == 0)
        host.close()


LIMIT_WHY = "the sync's time limit was reached; the next sync goes on"


def deadline_steps(ch, run, a, cfg):
    """#940, part 1, on an image built with -DSOS_TEST_COMMANDS=ON -DSOS_TEST_MAIL_SYNC_LIMIT_S=<s>
    (s well under the ~50 s six 850 KB messages take): six messages APPENDed to sos-test by the
    host (no send), then one sync, which must stop at its time limit, say so in its folder line
    and once in the log, and leave sd unmount working at once. The messages stay on the server
    for part 2 (--deadline-finish, on a regular image), which removes them; the run's id and how
    many came are printed for it. Which path stopped it is said too: cut with a batch out (KB
    received) or stopped before the first batch went (0 KB)."""
    print("== deadline (mail sync's time limit, #940), part 1")
    runid = secrets.token_hex(4)
    host = HostImap(cfg, run)
    keep = False
    try:
        host.ensure_boxes()
        ok = all(host.m.append(host.q(TEST_BOX), None, None, big_message(runid, k))[0] == "OK"
                 for k in range(1, 7))
        run.check("host: the run's six 850 KB messages appended to sos-test", ok)
        out = cmd(ch, run, f"mail sync {ACCOUNT} {TEST_BOX}", timeout=600)
        m = re.search(r"^sos-test: (\d+) new", out, re.M)
        new = int(m.group(1)) if m else -1
        late = LIMIT_WHY in out
        run.check("the sync stops at its time limit, in its folder line", late and m is not None,
                  "" if late else "it finished in time: a shorter limit")
        _, worked = unmount_probe(ch, run, lambda: False, 30)
        run.check("sd unmount works right after it", worked)
        log = cmd(ch, run, 'grep "sos-test: " /sys/log/daemon.log', timeout=60)
        lines = [x for x in log.splitlines() if f"mail: sync {ACCOUNT} sos-test: " in x]
        run.check("the log says it",
                  any(x.rstrip().endswith(f"{LIMIT_WHY} ({a.deadline_s} s)") for x in lines[-3:]),
                  f"limit {a.deadline_s} s")
        kb = None
        for x in reversed(lines):
            mk = re.search(rf"sos-test: {new} new, \d+ removed, (\d+) KB;", x)
            if mk:
                kb = int(mk.group(1))
                break
        path = ("cut with a batch out (PH_DL_WAIT)" if kb else
                "stopped before the first batch (step_download)" if kb == 0 else "unknown")
        run.note(f"path: {path}; {new} of 6 came, {kb} KB")
        keep = late and 0 <= new < 6
        if keep:
            print(f"mail-test: part 2 on a regular image: --deadline-finish {runid}:{new}")
    finally:
        if not keep:
            host.cleanup(runid)
            run.check("host: none of the run's messages left", not host.uids(TEST_BOX, runid))
        host.close()


def deadline_finish_steps(ch, run, a, cfg):
    """#940, part 2, on a regular image: the sync after part 1 downloads exactly the rest of the
    six (6 - N new), in time, and all six are on the card; then they're removed from the server."""
    print("== deadline (mail sync's time limit, #940), part 2")
    runid, _, got = a.deadline_finish.partition(":")
    host = HostImap(cfg, run)
    try:
        host.ensure_boxes()                     # finds the Trash, which cleanup() moves into
        out = cmd(ch, run, f"mail sync {ACCOUNT} {TEST_BOX}", timeout=600)
        m = re.search(r"^sos-test: (\d+) new", out, re.M)
        want = 6 - int(got)
        run.check("the next sync downloads only the rest, in time",
                  m is not None and int(m.group(1)) == want and LIMIT_WHY not in out,
                  f"want {want} new")
        lst = cmd(ch, run, f"mail list {ACCOUNT} {TEST_BOX}", timeout=120)
        have = [k for k in range(1, 7) if list_number(lst, runid, k) is not None]
        run.check("all six are on the card", len(have) == 6, f"have {have}")
    finally:
        host.cleanup(runid)
        run.check("host: none of the run's messages left", not host.uids(TEST_BOX, runid))
        host.close()


def ssh_steps(run, a):
    print("== ssh")
    ch = boardio.Ssh(a.host, a.user)
    try:
        ch.login()
        out = cmd(ch, run, "mail accounts")
        if a.user == "root":
            run.check("ssh: mail accounts lists it", re.search(rf"^{ACCOUNT} ", out, re.M) is not None)
            out = cmd(ch, run, f"mail check {ACCOUNT}", timeout=90)
            run.check("ssh: mail check works", "and out again" in out)
        else:
            # The account is root's: another user has none of that name (permissions.md §9).
            run.check("ssh: mail accounts doesn't list root's",
                      re.search(rf"^{ACCOUNT}\b", out, re.M) is None)
            out = cmd(ch, run, f"mail check {ACCOUNT}")
            run.check("ssh: mail check finds no such account", "no such account" in out)
            out = cmd(ch, run, f"mail check root/{ACCOUNT}")
            run.check("ssh: another user's account can't be named",
                      "named by its name alone" in out)
        if a.user == "root":
            # Root over SSH has root's rights (users.md §8.1): mail add, sent and remove are its
            # own to run, and `mail add` would ask for a password, so none of them is tried
            # here. What stays on the console for root too (§8.2) is refused.
            out = cmd(ch, run, "config reset")
            run.check("ssh: root: config reset is console only",
                      "only on the serial console" in out)
        else:
            # `mail add`, `sent` and `remove` are the account owner's (permissions.md §9): an
            # ordinary login has no account of that name, which is the answer, not a refusal.
            # (`mail add` would ask for a password, so it is not tried here.)
            out = cmd(ch, run, f"mail sent {ACCOUNT} append")
            run.check("ssh: mail sent finds no such account", "no such account" in out)
            out = cmd(ch, run, f"mail remove {ACCOUNT}")
            run.check("ssh: mail remove finds no such account", "no such account" in out)
        if a.user != "root":                    # root may change /var/conf
            out = cmd(ch, run, f"rm {ACCTS}/{ACCOUNT}")
            run.check("ssh: rm in the accounts directory is refused", "permission denied" in out)
            out = cmd(ch, run, f"echo x > {ACCTS}/{ACCOUNT}")
            run.check("ssh: writing there is refused", "permission denied" in out)
        out = cmd(ch, run, "mail accounts")
        if a.user == "root":
            run.check("ssh: ...and the account is as it was",
                      re.search(rf"^{ACCOUNT} ", out, re.M) is not None)
        run.check("ssh: nothing shows the password", not run.leaks(out))
    finally:
        ch.close()


# --- a script's own user's mail (sos.mail, docs/lua.md "Mail") --------------------------------------
#
# --script: the account is given to the SSH user (mail owner), whose script lists the run's messages
# in sos-test and moves two of them to sos-test/moved; then the account is given back to root.
# Like --changes, only the run's own marked messages are moved, in the two test folders.

SCRIPT = r"""
local run, box, to = ...
local list, move = sos.mail.messages, sos.mail.move
local function mine()
  local uids, uv, n, keep, t = {}, nil, 0, nil, sos.uptime()
  for m in list("t1", box) do
    n = n + 1
    local f = io.open(m.path)
    local head = f and f:read(4096) or ""
    if f then f:close() end
    local k = head:match("Subject: sos%-test " .. run .. " #(%d)")
    if k == "3" then keep = m.uid elseif k then uids[#uids + 1] = m.uid end
    if k then uv = m.uidvalidity end
  end
  print(("listed: %d of the run, 3 %s"):format(#uids + (keep and 1 or 0), keep and "there" or "gone"))
  print(("%d messages in %.2f s"):format(n, sos.uptime() - t))
  return uids, uv
end
local function say(what, r, why)
  print(what .. ": " .. (r and ("moved %d gone %d passed %d"):format(r.moved, r.gone, r.passed) or "no: " .. why))
end
local uids, uv = mine()
if #uids ~= 2 then error("not the run's messages") end
say("no such folder", move("t1", box, uv, uids, "sos-test/none-" .. run))
say("reset", move("t1", box, uv + 1, uids, to))
local t = sos.uptime()
say("move", move("t1", box, uv, uids, to))
print(("in %.2f s"):format(sos.uptime() - t))
say("again", move("t1", box, uv, uids, to))
mine()
print("looping")                        -- each round takes the mail lock, until Ctrl-C
t = sos.uptime()
while true do
  move("t1", box, uv, uids, to)
  if sos.uptime() - t >= 1 then print("still looping") t = sos.uptime() end
end
"""


def script_checks(ssh, run, a, host, runid):
    """The run's script over SSH, as the account's owner; the messages are on the board."""
    name = f"mail-test-{runid}.lua"
    with tempfile.TemporaryDirectory() as d:
        local = os.path.join(d, name)
        with open(local, "w") as f:
            f.write(SCRIPT)
        run.check("script: uploaded", upload(a, local, f"/home/{a.user}", name))
    try:
        cmd(ssh, run, f"chmod +x /home/{a.user}/{name}")      # lua runs only a file marked to run
        out = cmd(ssh, run, f"lua /home/{a.user}/{name} {runid} {TEST_BOX} {MOVED_BOX}", timeout=120,
                  until=r"\nlooping\r?\n|" + PROMPT)
        looping = "\nlooping" in out
        run.check("script: lists the run's messages", "listed: 3 of the run, 3 there" in out)
        run.check("script: a folder the server hasn't is refused", "no such folder: no: no such folder to move to" in out)
        run.check("script: another uidvalidity is refused", re.search(r"^reset: no: .*reset", out, re.M)
                  is not None)
        run.check("script: moves two", "move: moved 2 gone 0 passed 0" in out)
        run.check("script: moving them again does nothing", "again: moved 0 gone 0 passed 2" in out)
        run.check("script: the third is still listed", "listed: 1 of the run, 3 there" in out)
        # Ctrl-C while it asks for one move after another, and nothing is left locked: the sync
        # needs the mail lock that each of them takes.
        if looping:                             # its word a second later, or the prompt if it died
            looping = "still looping" in ssh.wait_for(r"still looping\r?\n|" + PROMPT, 15)
        if looping:
            t0 = time.monotonic()
            ssh.write("\x03")
            run.show(ssh.wait_for(PROMPT, 30))
            run.check("script: Ctrl-C stops it", True, f"{time.monotonic() - t0:.2f} s")
        else:
            run.check("script: Ctrl-C stops it", False, "it had ended by itself")
        out = cmd(ssh, run, f"mail sync {ACCOUNT} {TEST_BOX}", timeout=300)
        run.check("the sync sends the script's moves", re.search(r"\b2 moved", out) is not None)
        run.check("host: both are in sos-test/moved, the third isn't",
                  all(len(host.uids(MOVED_BOX, runid, k)) == 1 and not host.uids(TEST_BOX, runid, k)
                      for k in (1, 2)) and len(host.uids(TEST_BOX, runid, 3)) == 1)
    finally:
        ssh.write("\x03")                       # a script that still runs would take the rm as input
        cmd(ssh, run, f"rm /home/{a.user}/{name}")


def script_steps(ch, run, a, cfg):
    print("== script (sos.mail)")
    out = cmd(ch, run, f"lua -e \"print(pcall(sos.mail.messages, '{ACCOUNT}'))\"")
    run.check("root's script has no mail", re.search(r"^false\b.*nobody", out, re.M) is not None)
    theirs = f"{a.user}/{ACCOUNT}"
    if theirs in test_accounts(cmd(ch, run, "mail accounts")):
        run.check(f"{a.user} has no account {ACCOUNT} of their own", False, "left alone; steps skipped")
        return
    ADDED.append(theirs)                        # the run's from here on: cleanup() removes it
    out = cmd(ch, run, f"mail owner root/{ACCOUNT} {a.user}", timeout=300)
    run.check(f"the account is {a.user}'s", f"is now '{theirs}'" in out)
    if f"is now '{theirs}'" not in out:
        return
    runid = secrets.token_hex(4)
    host = ssh = None
    try:
        host = HostImap(cfg, run)
        host.ensure_boxes()
        run.check("host: three marked messages appended", all(host.append(runid, k) for k in (1, 2, 3)))
        ssh = boardio.Ssh(a.host, a.user)
        ssh.login()
        out = cmd(ssh, run, f"mail sync {ACCOUNT} {TEST_BOX}", timeout=300)
        run.check("mail sync sos-test", re.search(r"^sos-test: \d+ new", out, re.M) is not None)
        script_checks(ssh, run, a, host, runid)
    finally:
        if ssh is not None:
            ssh.close()
        try:                                    # the server first: a dead console mustn't stop it
            if host is not None:
                host.cleanup(runid)
                left = sum(len(host.uids(b, runid)) for b in (TEST_BOX, MOVED_BOX) + ((host.trash,)
                                                                                if host.trash else ()))
                run.check("host: none of the run's messages left", left == 0)
                host.close()
        finally:
            out = cmd(ch, run, f"mail owner {theirs} root", timeout=300)
            back = f"is now 'root/{ACCOUNT}'" in out
            run.check("the account is root's again", back)
            if not back:
                run.note(f"cleanup removes {theirs}, but its mail stays in {a.user}'s /var/mail directory "
                         "and has to be removed by root before the next --script run")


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
            for name in [n for n in test_accounts(out) if n in ADDED]:   # only what this run added
                out = remove_account(ch, run, name)     # root names a user's as <user>/t1
                run.check("mail remove" if name == ACCOUNT else f"mail remove {name}",
                          f"account '{name}' removed" in out)
            out = cmd(ch, run, "mail accounts")
            run.check("no test account after", not [n for n in test_accounts(out) if n in ADDED])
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


SEND_LIMIT_WHY = "the server took the message too slowly (the send's time limit)"


def send_deadline_steps(ch, run, a, cfg):
    """#941, on an image built with -DSOS_TEST_COMMANDS=ON -DSOS_TEST_MAIL_SEND_LIMIT_S=<s> (s
    well under the seconds a ~750 KB message takes): mail send of one big draft to the test
    account itself must stop at its time limit, not sent (no dot: nothing is delivered), say so,
    log it once, keep the draft, and leave sd unmount working at once. If it was sent anyway (a
    limit too long), the message is removed from INBOX and Sent by its Message-ID, as --send
    does."""
    print("== send deadline (mail send's time limit, #941)")
    runid = secrets.token_hex(4)
    user = cfg["MAIL_TEST_USER"]
    draft = f"sostest-{runid}"
    # Non-ASCII: quoted-printable, each "\u00e9" (2 bytes) 6 on the wire: a ~250 KB body is
    # ~750 KB sent: about 3 s even at the board's 250-300 KB/s, past a 1 s limit.
    lines = "".join(f"{i:05d} {runid} " + "\u00e9" * 60 + "\n" for i in range(1850))
    text = f"To: {user}\nSubject: sos-test {runid} send-deadline\n\n{lines}"
    msgid = None
    try:
        with tempfile.TemporaryDirectory() as tmp:
            local = os.path.join(tmp, draft)
            with open(local, "w", encoding="utf-8") as f:
                f.write(text)
            run.check("the ~250 KB draft uploaded over SFTP", upload(a, local, DRAFTS, draft))
        cmd(ch, run, f"mail send {ACCOUNT} {draft}", timeout=60, until=r"Send\? Type yes: $")
        out = answer(ch, run, "yes", PROMPT, timeout=180)
        cut = f"not sent: {SEND_LIMIT_WHY}" in out
        run.check("the send stops at its time limit, not sent", cut,
                  "" if cut else "it finished in time: a shorter limit")
        _, worked = unmount_probe(ch, run, lambda: False, 30)
        run.check("sd unmount works right after it", worked)
        log = cmd(ch, run, 'grep "mail: send" /sys/log/daemon.log', timeout=60)
        mine = [x for x in log.splitlines() if f"mail: send {ACCOUNT} message: " in x]
        run.check("the log says it",
                  any(x.rstrip().endswith(f"{SEND_LIMIT_WHY} ({a.send_deadline_s} s)")
                      for x in mine[-2:]), f"limit {a.send_deadline_s} s")
        out = cmd(ch, run, f"mail drafts {ACCOUNT}")
        run.check("the draft is kept", draft in out)
        if not cut:
            out = cmd(ch, run, f'dmesg | grep "mail: {ACCOUNT}"', timeout=30)
            m = re.findall(rf"mail: {ACCOUNT} (?:may have )?sent (<[0-9a-f]{{32}}@[^>\s]+>)", out)
            msgid = m[-1] if m else None
    finally:
        try:
            cmd(ch, run, f"rm {DRAFTS}/{draft}")
            cmd(ch, run, f"rm {DRAFTS}/{draft}.maybe")
            if msgid:
                cmd(ch, run, f"rm {OUTS}/{msgid[1:33]}.eml")
        except Exception:                           # noqa: BLE001
            pass
        if msgid:
            host = HostImap(cfg, run)
            try:
                host.ensure_boxes()
                time.sleep(10)                      # delivery to one's own INBOX takes seconds
                run.check("host: the run's message removed from INBOX and Sent",
                          host.remove_msgid(msgid, runid))
            finally:
                host.close()


def main():
    ap = argparse.ArgumentParser(description="Scripted mail run on a test board.")
    ap.add_argument("--who", help="your name in the board slot (lock.sh); needed for a shared "
                    "board")
    ap.add_argument("--board", help="the board's name in boards.conf (default: its one shared "
                    "board)")
    ap.add_argument("--host", help="the board's SSH address (default: its `host` in boards.conf, "
                    "else sos when the file lists at most one board)")
    ap.add_argument("--user", default=None, help="SSH user: a user of the board, with the key listed for it (default: ssh's own choice)")
    ap.add_argument("--port", help="the console's serial port (default: the board's, by its "
                    "serial in boards.conf)")
    ap.add_argument("--folders", action="store_true", help="also mail folders")
    ap.add_argument("--sync", action="store_true", help="also mail sync, list and read")
    ap.add_argument("--sync-stack", action="store_true",
                    help="with --sync, on a SOS_TEST_COMMANDS image: mem stack sync before the "
                         "run's mail sync, and the stack peak of the sync alone, from its login's "
                         "end, reported against decision 27's 4 KB (docs/design/ext4.md §12)")
    ap.add_argument("--changes", action="store_true",
                    help="with --sync: flag, move, delete and a permanent delete in Trash, "
                         "only of this run's own messages in the sos-test folder (2d)")
    ap.add_argument("--send", action="store_true",
                    help="mail send of ONE message from the test account to itself, removed "
                         "afterwards from INBOX and Sent by its Message-ID (4b, D-4-2)")
    ap.add_argument("--append", action="store_true",
                    help="with --send: set the account to sent=append first (mail sent), so the "
                         "board also APPENDs the message to Sent; the copy goes with the rest "
                         "(4c, the user's approval of 2026-11-30); set back afterwards")
    ap.add_argument("--cut-append", action="store_true",
                    help="with --append: Ctrl-C as soon as the board starts the copy in Sent "
                         "(#481); the message is sent, the copy reported kept on the card, and "
                         "removed with the rest")
    ap.add_argument("--refetch", action="store_true",
                    help="with --sync: rm one message file in cur/, then mail sync brings it "
                         "back (#531)")
    ap.add_argument("--index", action="store_true",
                    help="with --sync: the summary index (#961): its files, a timed nothing-new "
                         "sync that must leave them alone, and a removed INBOX.idx backfilled")
    ap.add_argument("--heap", action="store_true",
                    help="F030: the heap while mail list/read/reply run with 3 SSH sessions and a "
                         "fetch going (read-only; mail reply's draft is removed)")
    ap.add_argument("--reply", action="store_true",
                    help="with --send: mail reply to the run's message and send that reply (a "
                         "second message to the account itself), \\Answered on the original; both "
                         "removed afterwards by Message-ID (4c)")
    ap.add_argument("--reply-kept", action="store_true",
                    help="with --reply (#915): INBOX.state held open in a pager over SSH while the "
                         "reply is sent, so \\Answered can't be saved: the mark is kept, and the "
                         "next sync marks it; no message more than --reply")
    ap.add_argument("--sync-edge", action="store_true",
                    help="with --reply-kept, on a SOS_TEST_COMMANDS image (#915): that sync at its "
                         "admission's edge, the heap held down with mem hold to what it needs")
    ap.add_argument("--holds", action="store_true",
                    help="#849: sd unmount refused while a mail sync downloads, mail read renders, "
                         "mail save copies and mail reply renders the run's own 850 KB messages "
                         "(six APPENDed to sos-test by the host, no send; removed afterwards), and "
                         "working after each")
    ap.add_argument("--deadline", type=int, metavar="S", dest="deadline_s",
                    help="#940 part 1, on an image built with SOS_TEST_MAIL_SYNC_LIMIT_S=S: a "
                         "mail sync of six 850 KB messages (APPENDed to sos-test by the host, no "
                         "send) stops at its time limit, and sd unmount works after it; prints "
                         "the --deadline-finish argument")
    ap.add_argument("--deadline-finish", metavar="RUNID:N",
                    help="#940 part 2, on a regular image: the next sync downloads only the "
                         "rest; the run's messages are removed from the server")
    ap.add_argument("--send-deadline", type=int, metavar="S", dest="send_deadline_s",
                    help="#941, on an image built with SOS_TEST_MAIL_SEND_LIMIT_S=S: mail send of "
                         "a ~250 KB non-ASCII draft (~750 KB sent) to the test account itself "
                         "stops at its time limit, not sent, and sd unmount works after it")
    ap.add_argument("--script", action="store_true",
                    help="sos.mail: the account given to the ordinary user --user names, whose Lua "
                         "script lists and moves this run's own messages in the sos-test folders; "
                         "given back afterwards")
    ap.add_argument("--smtp-port", type=int, choices=(465, 587), default=465,
                    help="587: the account sends with STARTTLS (docs/design/email.md §10)")
    ap.add_argument("--cap", type=int, default=30,
                    help="messages kept per folder for the test account (default 30)")
    ap.add_argument("--sync-timeout", type=int, default=1500,
                    help="seconds a full sync may take (default 1500)")
    a = ap.parse_args()
    if (a.append or a.reply) and not a.send:
        ap.error("--append and --reply go with --send")
    if a.script and a.user in (None, "root"):
        ap.error("--script needs --user, an ordinary user of the board who may run lua")
    if a.cut_append and not a.append:
        ap.error("--cut-append goes with --append")
    if a.reply_kept and not a.reply:
        ap.error("--reply-kept goes with --reply")
    if a.sync_edge and not a.reply_kept:
        ap.error("--sync-edge goes with --reply-kept")
    if a.sync_stack and not a.sync:
        ap.error("--sync-stack goes with --sync")

    env = os.environ.get("MAIL_TEST_ENV", os.path.expanduser("~/.config/sos/mail-test.env"))
    if not os.path.exists(env):
        print(f"mail-test: skipped: no test account file ({env})")
        return 0
    why = boardio.private_file_check(env)       # it holds an app password (#550)
    if why:
        print(f"mail-test: {why}", file=sys.stderr)
        return 2
    cfg = load_env(env)
    SMTP.update(host=cfg.get("MAIL_TEST_SMTP_HOST", ""), port=a.smtp_port)
    missing = [k for k in ("MAIL_TEST_HOST", "MAIL_TEST_USER", "MAIL_TEST_APP_PASSWORD")
               if not cfg.get(k)]
    if missing:
        print(f"mail-test: {env} lacks {', '.join(missing)}", file=sys.stderr)
        return 2

    board, a.host, why = boardio.pick_target(a.board, a.host)
    if why:
        print(f"mail-test: {why}", file=sys.stderr)
        return 2
    a.port = a.port or boardio.console_port(board)
    if not a.port:
        print("mail-test: which console? --port PATH, or list the board in boards.conf",
              file=sys.stderr)
        return 2
    if board["shared"]:
        if not a.who:
            print(f"mail-test: --who is required: {board['name']} is shared", file=sys.stderr)
            return 2
        why = boardio.slot_holder_check(a.who, board["name"])
        if why:
            print(f"mail-test: {why}", file=sys.stderr)
            return 2
    console_pw = os.environ.get("SOS_CONSOLE_PASSWORD")
    if not console_pw:
        print("mail-test: set SOS_CONSOLE_PASSWORD", file=sys.stderr)
        return 2
    if subprocess.run(["fuser", "-s", a.port]).returncode == 0:
        print(f"mail-test: {a.port} is open in another program (picocom?)", file=sys.stderr)
        return 2

    pw = cfg["MAIL_TEST_APP_PASSWORD"]
    # Pieces a leak check looks for: every 4 characters without a space, and 6 across a space
    # (4 across one matched plain English in sshd's "client isn't reading" notice: the #470 run).
    def runs(n):
        return {t[i:i + n] for t in (pw, pw.replace(" ", "")) for i in range(max(0, len(t) - n + 1))
                if t[i:i + n].strip() == t[i:i + n] and (n == 6) == (" " in t[i:i + n])}
    pieces = runs(4) | runs(6)
    run = Run([pw, pw.replace(" ", ""), console_pw], pieces)

    ch = None
    try:
        ch = boardio.Console(a.port, console_pw)
        ch.login()
        console_steps(ch, run, a, cfg)
        if not any(n == "mail add logs in and saves" and not ok for n, ok in run.results):
            ssh_steps(run, a)
            if a.script:
                script_steps(ch, run, a, cfg)
            if a.holds:
                holds_steps(ch, run, a, cfg)
            if a.deadline_s:
                deadline_steps(ch, run, a, cfg)
            if a.deadline_finish:
                deadline_finish_steps(ch, run, a, cfg)
            if a.send_deadline_s:
                send_deadline_steps(ch, run, a, cfg)
    except Exception as e:                      # noqa: BLE001 - any error: masked, no traceback
        print(f"mail-test: {run.mask(f'{type(e).__name__}: {e}')}", file=sys.stderr)
        run.check("the run finished", False)
    finally:
        cleanup(ch, run, a.port, console_pw)

    print("\n" + run.summary())
    return run.exit_code()


if __name__ == "__main__":
    sys.exit(main())
