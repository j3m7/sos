#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""connect.py <file>: takes one connection on a port of this PC, whose number it writes there, and sends back what comes."""
import os
import socket
import sys

s = socket.create_server(("127.0.0.1", 0))
s.settimeout(50)
with open(sys.argv[1] + ".new", "w") as f:
    f.write(str(s.getsockname()[1]))
os.rename(sys.argv[1] + ".new", sys.argv[1])
c, _ = s.accept()
c.settimeout(50)
while data := c.recv(100):
    c.sendall(data)
