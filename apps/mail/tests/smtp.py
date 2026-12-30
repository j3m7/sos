#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# smtp.py <port file> <log> <base64 of the login>: a server that takes mail from one client after the other. What the client
# says goes to the log, and the messages it took are <port file>.1, .2 and so on. Files say how it behaves while they are there:
#   <port file>.starttls   it begins in the clear and wants STARTTLS ("TLS" is only said here; the emulator does the same)
#   <port file>.none       ... but doesn't offer it
#   <port file>.early      ... and says something behind its answer to it, before TLS
#   <port file>.login      AUTH LOGIN alone
#   <port file>.refuse     it takes no mail for the address in there
#   <port file>.hangup     it closes instead of answering a message
#   <port file>.mark       at DATA and at QUIT it logs whether the file named in there is there
#   <port file>.full       at DATA a file takes the place of the directory named in there
#   <port file>.change     at DATA it adds a line to the file named in there
#   <port file>.much       it takes 1 MB, not 100 KB
#   <port file>.no         it refuses the message itself
# For send.sh: the stricter server is tests/smtp_fake_server.c.
import base64
import os
import socket
import sys

port, login = sys.argv[1], sys.argv[3]
s = socket.create_server(("127.0.0.1", 0))
with open(port + ".new", "w") as f:
    f.write(str(s.getsockname()[1]))
os.rename(port + ".new", port)
log = open(sys.argv[2], "a")             # the test empties it
taken = 0


def told(what):
    return os.path.exists(f"{port}.{what}")


def serve(f):
    global taken

    def say(text):
        f.write(text.encode() + b"\r\n")
        f.flush()

    def hear():
        line = f.readline().decode().rstrip("\r\n")
        print(line, file=log, flush=True)
        return line

    clear, inside, data = told("starttls"), False, []
    say("220 hello")
    while True:
        line = hear()
        word = line.upper()
        if not line:
            return
        if word.startswith("EHLO"):
            offers = ["STARTTLS"] * (not told("none")) if clear else ["AUTH LOGIN" if told("login") else "AUTH PLAIN LOGIN", "SIZE 1000000" if told("much") else "SIZE 100000"]
            say("\r\n".join(["250-mail.example", *("250-" + o for o in offers), "250 8BITMIME"]))
        elif word == "STARTTLS" and clear:
            # 128 bytes, as many as starttls.c reads at once: only who reads ahead of it can know of the rest.
            say("220 go".ljust(126, ".") + "\r\n250-mail.example" if told("early") else "220 go")
            clear = False
        elif clear:
            say("530 not without TLS")
        elif word.startswith("AUTH"):
            if word == "AUTH LOGIN":
                say("334 VXNlcm5hbWU6")
                user = base64.b64decode(hear())
                say("334 UGFzc3dvcmQ6")
                given = b"\0" + user + b"\0" + base64.b64decode(hear())
            else:
                given = base64.b64decode(line.split(" ")[2])
            inside = given == base64.b64decode(login)
            say("235 in" if inside else "535 wrong")
        elif word == "QUIT":
            if told("mark"):
                print("marked at the end" if os.path.exists(open(port + ".mark").read().strip()) else "settled", file=log, flush=True)
            say("221 bye")
            return
        elif not inside:
            say("530 log in first")
        elif word.startswith("RCPT") and told("refuse") and open(port + ".refuse").read().strip() in line:
            say("550 no such person")
        elif word == "DATA":
            if told("mark"):
                print("marked" if os.path.exists(open(port + ".mark").read().strip()) else "not marked", file=log, flush=True)
            if told("full"):                # no directory to keep a copy in any more
                there = open(port + ".full").read().strip()
                os.rename(there, there + ".away")
                open(there, "w").close()    # a file: that stops root too, as whom CI runs this
            if told("change"):
                with open(open(port + ".change").read().strip(), "a") as d:
                    d.write("One more line.\n")
            say("354 go on")
            data = []
            while (raw := f.readline()) not in (b".\r\n", b""):
                data.append(raw[raw.startswith(b"."):])
            if not raw:
                return
            if told("no"):
                say("554 it looks like spam")
                continue
            taken += 1
            with open(f"{port}.{taken}", "wb") as m:
                m.write(b"".join(data))
            if told("hangup"):
                return
            say("250 queued as 42")
        else:
            say("250 fine")


while True:
    c, _ = s.accept()
    with c, c.makefile("rwb") as f:
        try:
            serve(f)
        except ConnectionError:             # a client that was stopped
            pass
