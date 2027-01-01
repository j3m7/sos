# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""Network: the board answering a ping, an HTTPS request, downloads over HTTPS and HTTP.

The HTTPS download is a document of this repository at the v0.1.0 tag, from
raw.githubusercontent.com: it never changes, the board must trust its server's root (docs/tls.md),
and `git` gives its size and hash. Its rate depends on the internet connection too. The plain
HTTP download comes from tools/test/http-test-server.py: one started here when the board can
reach this machine, or the one --http-base names; left out otherwise (a workstation behind
NAT)."""

import hashlib
import importlib.util
import os
import re
import socket
import subprocess
import threading

import benchlib

GROUP = "net"
ORDER = 40
NEEDS_CARD = False
USES_DIR = True                     # the downloads to a file go to /bench
HTTPS_URL = "https://raw.githubusercontent.com/j3m7/sos/v0.1.0/docs/pico2w/pico-2-w-datasheet.pdf"
HTTPS_GIT = "v0.1.0:docs/pico2w/pico-2-w-datasheet.pdf"
TLS_URL = "https://letsencrypt.org/"
FIGURES = [
    ("net.ping", "ms", "lower", "the workstation's ping answered by the board"),
    ("net.tls.small", "ms", "lower", "`fetch` of a small HTTPS page into `wc` (handshake)"),
    ("net.fetch.https.pipe", "KB/s", "higher", "HTTPS download into `wc`"),
    ("net.fetch.https.card", "KB/s", "higher", "HTTPS download to a file (card)"),
    ("net.fetch.http.pipe", "KB/s", "higher", "plain HTTP download into `wc`"),
    ("net.fetch.http.card", "KB/s", "higher", "plain HTTP download to a file (card)"),
]


class HttpServer:
    """tools/test/http-test-server.py on a thread, on a port of its own, listening only on
    `bind`: this machine's address on the way to the board."""

    def __init__(self, bind):
        spec = importlib.util.spec_from_file_location(
            "http_test_server",
            os.path.join(benchlib.ROOT, "tools", "test", "http-test-server.py"))
        self.mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(self.mod)

        class Quiet(self.mod.Handler):
            def log_message(self, *a):
                pass

            def note(self, *a):
                pass
        self.srv = self.mod.Server((bind, 0), Quiet)
        self.port = self.srv.server_address[1]
        threading.Thread(target=self.srv.serve_forever, daemon=True).start()

    def close(self):
        self.srv.shutdown()
        self.srv.server_close()

    def body(self, n):
        return self.mod.body(n)


def my_address(board_addr):
    """This machine's address on the way to the board."""
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.connect((board_addr, 9))
        return s.getsockname()[0]


def fetch_pair(b, prefix, url, size, sha256):
    """A download into `wc`, and (with a card) one to a file whose hash the board prints."""
    def piped(out):
        got = benchlib.wc_bytes(out)
        return None if got == size else f"wc counted {got} bytes, not {size}"
    b.add(f"{prefix}.pipe", b.rate(f"fetch {url} - | wc", size, check=piped))
    if not b.data:
        b.skip([f"{prefix}.card"], "no card")
        return

    def saved(out):
        if not re.search(rf"^saved .*: {size} bytes", out, re.M):
            return "not saved whole"
        m = re.search(r"^sha256: ([0-9a-f]{64})$", out, re.M)
        if sha256 and (not m or m.group(1) != sha256):
            return "the hash differs"
        return None
    dest = f"{benchlib.DIR}/dl.bin"
    b.add(f"{prefix}.card", b.rate(f"fetch {url} {dest}", size, check=saved,
                                   before=f"rm {dest}"))
    b.out(f"rm {dest}")


def run(b):
    where = benchlib.ssh_address(b.target)
    addr = where[0] if where else b.host
    p = subprocess.run(["ping", "-n", "-c", "20", "-i", "0.2", "-W", "2", addr],
                       capture_output=True, text=True, timeout=60)
    times = [float(t) for t in re.findall(r"time=([\d.]+) ms", p.stdout)]
    if len(times) >= 10:
        b.add("net.ping", times)
    else:
        b.skip(["net.ping"], f"{len(times)} of 20 pings answered")

    def small():
        secs, out = b.run(f"fetch {TLS_URL} - | wc", 60)
        if not re.search(r"^200 OK", out, re.M) or not benchlib.wc_bytes(out):
            raise benchlib.Failed("fetch: no 200", out[:200])
        return secs * 1000
    small()                                         # the first one also looks the name up
    b.add("net.tls.small", b.repeat(small, max(b.a.repeat, 5)))

    blob = subprocess.run(["git", "-C", benchlib.ROOT, "cat-file", "blob", HTTPS_GIT],
                          capture_output=True)
    if blob.returncode != 0:
        b.skip(["net.fetch.https.pipe", "net.fetch.https.card"],
               "this checkout lacks the v0.1.0 tag: the download's size and hash aren't known")
    else:
        fetch_pair(b, "net.fetch.https", HTTPS_URL, len(blob.stdout),
                   hashlib.sha256(blob.stdout).hexdigest())

    srv = None
    try:
        size = b.a.size * 1024
        if b.a.http_base:
            base, sha = b.a.http_base.rstrip("/"), None
        else:
            mine = my_address(addr)
            srv = HttpServer(mine)
            base = f"http://{mine}:{srv.port}"
            sha = hashlib.sha256(srv.body(size)).hexdigest()
        if benchlib.wc_bytes(b.out(f"fetch {base}/length/64 - | wc", 40)) != 64:
            b.skip(["net.fetch.http.pipe", "net.fetch.http.card"],
                   "the board can't reach the HTTP test server on this machine (NAT?): run "
                   "tools/test/http-test-server.py where it can, and pass --http-base")
        else:
            fetch_pair(b, "net.fetch.http", f"{base}/length/{size}", size, sha)
    finally:
        if srv:
            srv.close()
