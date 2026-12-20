# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""Mail: an IMAP login, the first sync of the INBOX, a sync with nothing new, the listing.

It uses the test account of tools/board/mail-test.py, through that script: mail-test.py reads
the account file (~/.config/sos/mail-test.env, or $MAIL_TEST_ENV) and types the app password at
the console's hidden prompt; this module never opens the file, and nothing of the account goes
into a result or onto the screen. It adds an account entry of its own (`bench`) with a store of
its own, keeps --messages of the INBOX (250), and removes both at the end.

It only reads the mailbox: `mail check`, `mail sync` and `mail list`. A sync sends the server
something only when a change is waiting on the card (a flag, a move, a delete, a draft), and a
store made a minute ago by this module has none: it never runs `mail read`, `flag`, `move`,
`delete`, `send` or `reply`. The listing is counted, not kept."""

import importlib.util
import os
import re

import benchlib
import boardio

GROUP = "mail"
ORDER = 110
NEEDS_CARD = True
SLOW = True                         # left out of a --quick run
ACCOUNT = "bench"
STORE = "/var/mail/0/" + ACCOUNT        # the console adds the account: root's (uid 0)
FIGURES = [
    ("mail.check", "ms", "lower", "`mail check`: an IMAP login and logout"),
    ("mail.sync.first", "msg/s", "higher", "the first `mail sync` of the INBOX"),
    ("mail.sync.again", "ms", "lower", "`mail sync` with nothing new"),
    ("mail.list", "ms", "lower", "`mail list` of the synced INBOX"),
]


def mail_test():
    spec = importlib.util.spec_from_file_location(
        "mail_test", os.path.join(benchlib.HERE, "mail-test.py"))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def available(b):
    return "this image has no mail" if "unknown command" in b.out("mail accounts") else None


def console(b, password):
    port = b.a.port or boardio.console_port(b.board)
    if not port or not os.path.exists(port):
        raise benchlib.Skip("the console's port isn't there (the account is added on the "
                            "console)")
    con = boardio.Console(port, password)
    try:
        con.login()
    except (boardio.Error, OSError):
        con.close()
        raise benchlib.Failed("no login on the console") from None
    return con


def remove(b, mt, quiet, password):
    """The account entry and its store, off the board. Says nothing of what the board printed."""
    con = console(b, password)
    try:
        if re.search(rf"\b{ACCOUNT}\b", con.run("mail accounts")):
            mt.remove_account(con, quiet)
        con.run(f"rm -r {STORE}", timeout=900)
    except (boardio.Error, OSError):
        raise benchlib.Failed(f"the console didn't answer while removing the account "
                              f"{ACCOUNT!r}: remove it by hand (mail remove {ACCOUNT})") from None
    finally:
        con.close()


def run(b):
    mt = mail_test()
    env = os.environ.get("MAIL_TEST_ENV", os.path.expanduser("~/.config/sos/mail-test.env"))
    if not os.path.exists(env):
        raise benchlib.Skip("no test account file (tools/board/mail-test.py's)")
    why = boardio.private_file_check(env)
    if why:
        raise benchlib.Skip("the test account file is readable by others: chmod 600")
    password = os.environ.get("SOS_CONSOLE_PASSWORD")
    if not password:
        raise benchlib.Skip("the account is added on the console: set SOS_CONSOLE_PASSWORD")
    cfg = mt.load_env(env)                          # mail-test.py reads it, not this module
    if not all(cfg.get(k) for k in ("MAIL_TEST_HOST", "MAIL_TEST_USER",
                                    "MAIL_TEST_APP_PASSWORD")):
        raise benchlib.Skip("the test account file lacks a setting")
    # No reason kept here quotes the board, but should one ever: not the server or the user.
    b.keep_out("<mail account>", cfg["MAIL_TEST_HOST"], cfg["MAIL_TEST_USER"])

    class Quiet(mt.Run):                            # mail-test.py's steps, printing nothing
        def show(self, text):
            pass
    quiet = Quiet([], [])
    mt.ACCOUNT = ACCOUNT

    remove(b, mt, quiet, password)                  # what an earlier run that stopped left
    con = console(b, password)
    try:
        out = mt.add_account(con, quiet, cfg["MAIL_TEST_HOST"], cfg["MAIL_TEST_USER"],
                             b.a.messages, cfg["MAIL_TEST_APP_PASSWORD"])
    except (boardio.Error, OSError):
        raise benchlib.Failed("`mail add` didn't ask what mail-test.py answers") from None
    finally:
        con.close()
    if f"account '{ACCOUNT}' added" not in out:
        # The board's own words would name the server and the user: only the kind is kept.
        kind = ("the mail server's certificate isn't trusted on this board (tls roots add)"
                if re.search(r"signer|certificate|-188", out) else
                "the login was refused" if "refused" in out else "the board didn't add it")
        raise benchlib.Skip(f"mail add: {kind}")
    try:
        measure(b)
    finally:
        remove(b, mt, quiet, password)


def sync(b, timeout):
    """One `mail sync` of the INBOX: (seconds, new messages, kept, on the server)."""
    secs, out = b.run(f"mail sync {ACCOUNT} INBOX", timeout)
    if "not enough free memory" in out:
        raise benchlib.Skip("mail sync: refused for want of memory")
    new = re.search(r"^INBOX: (\d+) new", out, re.M)
    kept = re.search(r"(\d+) kept of (\d+) on the server", out)
    if not new:
        raise benchlib.Failed("mail sync: no `INBOX: N new` line")
    return secs, int(new.group(1)), *((int(kept.group(1)), int(kept.group(2))) if kept
                                      else (None, None))


def measure(b):
    def check():
        secs, out = b.run(f"mail check {ACCOUNT}", 120)
        if "logged in" not in out:
            raise benchlib.Failed("mail check: no login")
        return secs * 1000
    b.add("mail.check", b.repeat(check))

    # The first sync: a sync ends at 50 MB or its time limit, so it is repeated until one
    # brings nothing new, and the figure is all the messages over all that time.
    total, got, kept, exists = 0.0, 0, None, None
    for _ in range(8):
        secs, new, kept, exists = sync(b, 3600)
        if new == 0 and got:                        # the sync that found nothing left: its
            break                                   # time isn't the messages' (msg/s)
        total, got = total + secs, got + new
        if new == 0:
            break
    if got == 0:
        raise benchlib.Skip("the INBOX has no messages to sync")
    b.add("mail.sync.first", [got / total],
          extra={"messages": got, "kept": kept, "on_server": exists, "seconds": round(total)})

    def again():
        secs, new, _, _ = sync(b, 600)
        return secs * 1000, new
    samples = [again() for _ in range(b.a.repeat)]
    arrived = sum(n for _, n in samples)
    b.add("mail.sync.again", [ms for ms, _ in samples],
          note=f"{arrived} new message(s) arrived meanwhile" if arrived else None)

    counts = []

    def listing():
        secs, out = b.run(f"mail list {ACCOUNT} INBOX", 600)
        counts.append(len(re.findall(r"^ *\d+ ", out, re.M)))      # counted, never kept
        return secs * 1000
    samples = b.repeat(listing)
    if not counts[0]:
        raise benchlib.Failed("mail list: no numbered lines")
    b.add("mail.list", samples, extra={"lines": counts[0]})
