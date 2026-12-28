#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# server.py <port file> <log> [<base64 of the login>]: an IRC server for one client and one channel. It writes its port
# to the file, what the client sends to the log, and answers as a server would. With a login it takes no other.
import os
import socket
import sys
import time

s = socket.create_server(("127.0.0.1", 0))
with open(sys.argv[1] + ".new", "w") as f:
    f.write(str(s.getsockname()[1]))
os.rename(sys.argv[1] + ".new", sys.argv[1])
# "mute": it says nothing.
login = sys.argv[3] if len(sys.argv) > 3 else None
c, _ = s.accept()
nick, ok = "?", login is None
with open(sys.argv[2], "w") as log, c.makefile("rwb", buffering=0) as f:
    def say(text):
        f.write(text.encode() + b"\r\n")

    def welcome():
        say(f":srv 001 {nick} :Welcome to the test")

    for raw in f:
        line = raw.decode().rstrip("\r\n")
        print(line, file=log, flush=True)
        if login == "mute":
            continue
        word, _, rest = line.partition(" ")
        if word == "NICK":
            nick = rest
        elif word == "USER" and ok:
            welcome()
        elif line.startswith("CAP LS"):
            say(":srv CAP * LS :multi-prefix sasl=PLAIN")
        elif line == "CAP REQ sasl":
            say(f":srv CAP {nick} ACK :sasl")
        elif line == "AUTHENTICATE PLAIN":
            say("AUTHENTICATE +")
        elif word == "AUTHENTICATE":
            ok = rest == login
            say(f":srv 903 {nick} :fine" if ok else f":srv 904 {nick} :wrong password")
        elif line == "CAP END" and ok:
            welcome()
        elif word == "JOIN":
            say(f":{nick}!u@h JOIN {rest}")
            say(f":bob!u@h PRIVMSG {rest} :hello {nick}, " + "a long line that has to be wrapped " * 4)
            say(f":bob!u@h PRIVMSG {rest} :\x1b[31mred\x07 \u4f60\u597d caf\u00e9")
        elif line.endswith(":many") or line.endswith(" many"):
            for i in range(60):
                say(f":bob!u@h PRIVMSG #sos :line {i}")
        elif line.endswith(":later") or line.endswith(" later"):
            time.sleep(0.7)
            for i in range(3):
                say(f":bob!u@h PRIVMSG #sos :late {i}")
        elif line.endswith(":drop") or line.endswith(" drop"):
            break
        elif word == "PRIVMSG":
            say(f":bob!u@h PRIVMSG {rest.split()[0]} :you said {rest.partition(':')[2] or rest.split()[1]}")
        elif word == "QUIT":
            say("ERROR :bye")
            break
