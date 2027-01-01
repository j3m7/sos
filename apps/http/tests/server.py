#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""server.py <file>: answers each request by its path, in the clear (the emulator only notes TLS), and writes its port to <file>."""
import os
import socketserver
import sys

OK = b"HTTP/1.1 200 OK\r\n"
LONG = b"".join(b"line %d of a long answer\n" % i for i in range(8000))
ANSWERS = {
    "/hello": OK + b"Content-Length: 6\r\nX-Some: thing\r\n\r\nhello\n",
    "/long": OK + b"Content-Length: %d\r\n\r\n" % len(LONG) + LONG,
    "/chunks": OK + b"Transfer-Encoding: chunked\r\n\r\n" + b"".join(b"%x\r\n%s\r\n" % (len(LONG[i:i + 777]), LONG[i:i + 777])
                                                                   for i in range(0, len(LONG), 777)) + b"0\r\n\r\n",
    "/cut": OK + b"Content-Length: 60\r\n\r\nhello",
    "/size": OK + b"Content-Length: -1\r\n\r\nhello",
    "/terminal": OK + b"X-A: \xc2\x9b2J\r\n\r\na\033[31mb\xe2\x80\xaec\n",
    "/away": b"HTTP/1.1 302 Found\r\nLocation: http://evil.example/\r\nContent-Length: 0\r\n\r\n",
    "/wide": OK + b"X-Long: " + b"v" * 5000 + b"\r\nX-Last: 2\r\n\r\n",
    "/headers": OK + b"X-A: b\r\n" * 6000,
}


class Answer(socketserver.BaseRequestHandler):
    def handle(self):
        asked = b""
        while b"\r\n\r\n" not in asked:
            more = self.request.recv(4096)
            if not more:
                return
            asked += more
        head, _, body = asked.partition(b"\r\n\r\n")
        path = head.split(b" ")[1].decode()
        if path == "/echo":
            size = int(head.lower().partition(b"content-length: ")[2].split(b"\r\n")[0])
            while len(body) < size:
                body += self.request.recv(4096)
            answer = OK + b"Content-Length: %d\r\n\r\n" % len(body) + body
        else:
            answer = ANSWERS[path]
            if head.startswith(b"HEAD"):
                answer = answer.partition(b"\r\n\r\n")[0] + b"\r\n\r\n"
        try:
            self.request.sendall(answer)
        except OSError:
            pass                        # it has seen enough


class Server(socketserver.ThreadingTCPServer):
    daemon_threads = True


with Server(("127.0.0.1", 0), Answer) as server:
    with open(sys.argv[1] + ".new", "w") as f:
        print(server.server_address[1], file=f)
    os.rename(sys.argv[1] + ".new", sys.argv[1])
    server.serve_forever()
