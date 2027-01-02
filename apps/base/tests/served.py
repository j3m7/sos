#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""served.py <directory> <file>: a repository of packages for pkg.sh, in the clear (the emulator only notes TLS); writes its port to <file>."""
import functools
import http.server
import os
import sys


class Quiet(http.server.SimpleHTTPRequestHandler):
    def log_message(self, *args):
        pass


handler = functools.partial(Quiet, directory=sys.argv[1])
with http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler) as server:
    with open(sys.argv[2] + ".new", "w") as f:
        print(server.server_address[1], file=f)
    os.rename(sys.argv[2] + ".new", sys.argv[2])
    server.serve_forever()
