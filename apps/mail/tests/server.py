#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# server.py <port file> <log> <base64 of the login> [<messages>]: an IMAP server for one client after the other, with the
# folders INBOX, Sent, Trash and Work. What the client sends goes to the log. Its mail lasts as long as it runs.
# While <port file>.old is there it has no SASL-IR; with <port file>.inbox it lists "Inbox"; with <port file>.drop it closes in the middle of a message;
# with <port file>.full it takes no message.
# It says of itself what a server with MOVE and UIDPLUS does. For test.sh: the stricter server is tests/mail_fake_server.c.
import os
import re
import socket
import sys

s = socket.create_server(("127.0.0.1", 0))
with open(sys.argv[1] + ".new", "w") as f:
    f.write(str(s.getsockname()[1]))
os.rename(sys.argv[1] + ".new", sys.argv[1])
login, count = sys.argv[3], int(sys.argv[4]) if len(sys.argv) > 4 else 3


def message(n):
    body = f"This is message {n}.\r\n" * (1 + n * 7 % 50)
    return (f"Date: Mon, 28 Dec 2026 10:{n % 60:02}:00 -0800\r\nFrom: =?UTF-8?Q?J=C3=BCrgen?= <j@example.com>\r\n"
            f"Subject: number {n}\r\n\r\n{body}").encode()


boxes = {"INBOX": {n: [message(n), set()] for n in range(1, count + 1)}, "Sent": {1: [message(1000), {"\\Seen"}]}, "Trash": {}, "Work": {}, "Entw&APw-rfe": {}}
marks = {"INBOX": "", "Sent": " \\Sent", "Trash": " \\Trash", "Work": "", "Entw&APw-rfe": ""}
log = open(sys.argv[2], "w")


def uids(text, box):
    out = []
    for part in text.split(","):
        a, _, b = part.partition(":")
        top = max(box, default=0)
        a, b = (top if x == "*" else int(x) for x in (a, b or a))
        out += [u for u in sorted(box) if min(a, b) <= u <= max(a, b)]
    return out


def lines(f):
    try:
        yield from f
    except ConnectionError:             # a client that was stopped
        return


while True:
    c, _ = s.accept()
    box, old, drop = {}, os.path.exists(sys.argv[1] + ".old"), os.path.exists(sys.argv[1] + ".drop")
    with c.makefile("rwb") as f:
        def say(text, data=b""):
            f.write(text.encode() + data)

        say(f"* OK [CAPABILITY IMAP4rev1{' SASL-IR' * (not old)} AUTH=PLAIN] ready\r\n")
        f.flush()
        for raw in lines(f):
            line = raw.decode().rstrip("\r\n")
            print(line, file=log, flush=True)
            tag, word, *rest = line.split(" ", 2)
            rest = rest[0] if rest else ""
            answer = "OK done"
            if word == "UID":
                word, _, rest = rest.partition(" ")
                word = "UID " + word
            if word == "AUTHENTICATE" and rest == "PLAIN":
                say("+ \r\n")
                f.flush()
                rest = "PLAIN " + f.readline().decode().rstrip("\r\n")
            if word == "AUTHENTICATE":
                good = rest == "PLAIN " + login
                answer = "OK [CAPABILITY IMAP4rev1 MOVE UIDPLUS SPECIAL-USE] in" if good else "NO [AUTHENTICATIONFAILED] wrong"
            elif word == "LIST":
                for name, mark in marks.items():
                    if name == "INBOX" and os.path.exists(sys.argv[1] + ".inbox"):
                        name = "Inbox"
                    say(f'* LIST (\\HasNoChildren{mark}) "/" "{name}"\r\n')
            elif word == "SELECT":
                name = rest.strip('"')
                box = boxes["INBOX" if name.upper() == "INBOX" else name]
                say(f"* {len(box)} EXISTS\r\n* OK [UIDVALIDITY 77] fine\r\n* OK [UIDNEXT {max(box, default=0) + 1}] fine\r\n")
                answer = "OK [READ-WRITE] selected"
            elif word == "FETCH":
                a, _, b = rest.split(" ")[0].partition(":")
                for i, u in enumerate(sorted(box), 1):
                    if int(a) <= i and (b == "*" or i <= int(b or a)):
                        say(f"* {i} FETCH (UID {u} FLAGS ({' '.join(sorted(box[u][1]))}) RFC822.SIZE {len(box[u][0])})\r\n")
            elif word == "UID FETCH":
                for u in uids(rest.split(" ")[0], box):
                    i, m = sorted(box).index(u) + 1, box[u]
                    if "BODY" not in rest:
                        say(f"* {i} FETCH (UID {u} FLAGS ({' '.join(sorted(m[1]))}) RFC822.SIZE {len(m[0])})\r\n")
                        continue
                    data = m[0] if "HEADER" not in rest else m[0][:m[0].index(b"\r\n\r\n") + 4]
                    if drop:
                        data = data[:-9]
                        say(f"* {i} FETCH (UID {u} BODY[] {{{len(m[0])}}}\r\n", data)
                        f.flush()
                        raise SystemExit
                    say(f"* {i} FETCH (UID {u} BODY[{'HEADER' if 'HEADER' in rest else ''}] {{{len(data)}}}\r\n", data + b")\r\n")
            elif word == "UID STORE":
                which, how, flags = re.match(r"(\S+) (\S+) \((.*)\)", rest).groups()
                for u in uids(which, box):
                    (box[u][1].update if how[0] == "+" else box[u][1].difference_update)(flags.split())
            elif word == "UID EXPUNGE":
                for u in uids(rest, box):
                    if "\\Deleted" in box[u][1]:
                        say(f"* {sorted(box).index(u) + 1} EXPUNGE\r\n")
                        del box[u]
            elif word == "UID MOVE":
                which, _, name = rest.partition(" ")
                to = boxes[name.strip('"')]
                for u in uids(which, box):
                    say(f"* {sorted(box).index(u) + 1} EXPUNGE\r\n")
                    to[max(to, default=0) + 1] = box.pop(u)
            elif word == "APPEND":
                name, flags, n = re.match(r'"?([^" ]+)"? \((.*)\) \{(\d+)\}', rest).groups()
                if os.path.exists(sys.argv[1] + ".full"):
                    answer = "NO [OVERQUOTA] no room"
                else:
                    say("+ go on\r\n")
                    f.flush()
                    to = boxes[name]
                    to[max(to, default=0) + 1] = [f.read(int(n)), set(flags.split())]
                    f.readline()
            elif word == "LOGOUT":
                say("* BYE see you\r\n")
            elif word not in ("CAPABILITY", "NOOP"):
                answer = "BAD what?"
            say(f"{tag} {answer}\r\n")
            f.flush()
            if word == "LOGOUT":
                break
    c.close()
