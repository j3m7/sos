#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""SOS's WireGuard against Linux's own (docs/design/wireguard.md).

  tools/test/wg-interop.py <tests/wg_interop's program>        the protocol, src/net/wg_proto.c
  tools/test/wg-interop.py --tcp <tests/wg_lwip's program>     TCP through src/net/wg_if.c and lwIP

Needs no root: it runs in a user and network namespace of its own and leaves nothing behind.
The first takes about 20 s, most of it Linux waiting for an answer. Exits 77 (skipped) where the kernel has
no WireGuard or doesn't let users make namespaces.
"""
import os
import shutil
import socket
import struct
import subprocess
import sys
import threading
import time

SKIP = 77
F_NESTED = 0x8000


def skip(why):
    print("skipped:", why)
    sys.exit(SKIP)


def attr(kind, data):
    b = struct.pack("HH", 4 + len(data), kind) + data
    return b + b"\0" * (-len(b) % 4)


def genl(s, family, cmd, attrs):
    """One generic netlink request; the payloads of its answers."""
    body = struct.pack("BBH", cmd, 1, 0) + attrs
    s.send(struct.pack("IHHII", 16 + len(body), family, 5, 1, 0) + body)    # REQUEST | ACK
    answers = []
    while True:
        r = s.recv(65536)
        at = 0
        while at < len(r):
            length, kind = struct.unpack_from("IH", r, at)
            if kind == 2:                                                   # NLMSG_ERROR
                err = struct.unpack_from("i", r, at + 16)[0]
                if err:
                    raise OSError(-err, os.strerror(-err))
                return answers
            answers.append(r[at + 20:at + length])
            at += (length + 3) & ~3


def wireguard_family(s):
    r = genl(s, 16, 3, attr(2, b"wireguard\0"))[0]
    at = 0
    while at < len(r):
        length, kind = struct.unpack_from("HH", r, at)
        if kind == 1:
            return struct.unpack_from("H", r, at + 4)[0]
        at += (length + 3) & ~3
    raise OSError("no wireguard family")


def set_device(priv, peer_pub, psk):
    """wg0: our port 51820, one peer allowed 10.99.0.2/32."""
    with socket.socket(socket.AF_NETLINK, socket.SOCK_RAW, 16) as s:
        s.bind((0, 0))
        allowed = attr(F_NESTED, attr(1, struct.pack("H", socket.AF_INET)) +
                       attr(2, socket.inet_aton("10.99.0.2")) + attr(3, b"\x20"))
        peer = attr(F_NESTED, attr(1, peer_pub) + attr(2, psk) + attr(9 | F_NESTED, allowed))
        genl(s, wireguard_family(s), 1, attr(2, b"wg0\0") + attr(3, priv) +
             attr(6, struct.pack("H", 51820)) + attr(8 | F_NESTED, peer))


def ip(*args):
    return subprocess.run(["ip", *args], capture_output=True, text=True)


def tcp_servers():
    """10.99.0.1: port 5001 sends a pattern, 5002 checks one and says how much came."""
    pattern = bytes(i % 251 for i in range(251 * 64))

    def send(c):
        with c:
            size = int(c.recv(16))
            at = 0
            while at < size:
                at += c.send(pattern[at % 251:][:size - at])

    def check(c):
        with c:
            at = 0
            while data := c.recv(65536):
                if data != (pattern * (len(data) // len(pattern) + 2))[at % 251:][:len(data)]:
                    return                      # closed without an answer: the test fails
                at += len(data)
            c.sendall(b"%d" % at)

    def serve(port, answer):
        with socket.create_server(("10.99.0.1", port)) as s:
            while True:
                answer(s.accept()[0])

    for port, answer in ((5001, send), (5002, check)):
        threading.Thread(target=serve, args=(port, answer), daemon=True).start()


def inside(program, tcp):
    ip("link", "set", "lo", "up")
    r = ip("link", "add", "wg0", "type", "wireguard")
    if r.returncode:
        skip("no WireGuard in this kernel: " + r.stderr.strip())
    linux, board, psk = (os.urandom(32) for _ in range(3))

    def pub(key):
        return subprocess.check_output([program, "pub", key.hex()], text=True).strip()

    set_device(linux, bytes.fromhex(pub(board)), psk)
    for args in (("addr", "add", "10.99.0.1/24", "dev", "wg0"), ("link", "set", "wg0", "up")):
        if ip(*args).returncode:
            sys.exit("ip " + " ".join(args) + " failed")
    if tcp:
        tcp_servers()
    with subprocess.Popen([program, "run", board.hex(), pub(linux), psk.hex()],
                          stdout=subprocess.PIPE, text=True) as p:
        for line in p.stdout:
            if line.strip() != "send":
                print(line, end="", flush=True)
                continue
            # Linux has something to say to a board that has just restarted.
            u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            for _ in range(120):
                if p.poll() is not None:
                    break
                u.sendto(b"hello", ("10.99.0.2", 9))
                time.sleep(0.25)
    sys.exit(p.returncode)


def main():
    args = sys.argv[1:]
    nested = args[:1] == ["--inside"]
    args = args[nested:]
    tcp = args[:1] == ["--tcp"]
    args = args[tcp:]
    if len(args) != 1:
        sys.exit(__doc__)
    if nested:
        inside(args[0], tcp)
    if not shutil.which("unshare") or not shutil.which("ip"):
        skip("needs unshare and ip")
    if subprocess.run(["unshare", "-Urn", "true"], capture_output=True).returncode:
        skip("no user namespaces here")
    os.execvp("unshare", ["unshare", "-Urn", sys.executable, os.path.abspath(__file__), "--inside",
                          *(["--tcp"] if tcp else []), os.path.abspath(args[0])])


if __name__ == "__main__":
    main()
