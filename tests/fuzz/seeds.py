#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Writes the seed inputs in tests/fuzz/corpus/<target>/seed-*: a few well-formed inputs per
# fuzz target, so fuzzing starts from the real formats rather than from nothing. Each seed is
# laid out as its fuzz_<target>.c reads input. Run it again after changing a format; inputs
# that once crashed a target are kept there under other names (crash-*) and not touched.
#
#   python3 -B tests/fuzz/seeds.py      (-B: no __pycache__ next to it)

import base64
import os
import random
import re
import struct
import subprocess
import tempfile
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))


def write(target, name, data):
    d = os.path.join(HERE, "corpus", target)
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, "seed-" + name), "wb") as f:
        f.write(data)


# --- http: [flags][max_body][piece-1] then the response (the whole input is also a URL) ---------

def http():
    responses = {
        "length": b"HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 5\r\n\r\nhello",
        "chunked": b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
                   b"5\r\nhello\r\n7;ext=1\r\n, world\r\n0\r\nX-Trailer: 1\r\n\r\n",
        "head": b"HTTP/1.1 301 Moved\r\nLocation: https://letsencrypt.org/\r\nContent-Length: 99\r\n\r\n",
        "to-close": b"HTTP/1.0 200 OK\r\nServer: x\r\n\r\nbody runs to the end",
    }
    for name, r in responses.items():
        flags = 1 if name == "head" else 2
        write("http", name, bytes([flags, 64, 7]) + r)
    write("http", "url", b"https://user@example.org:8443/a/b?c=d#e")
    # Redirect targets (fetch): relative with dots, scheme-relative, and a download's name.
    write("http", "location", b"../x/./pkg%201.2.tar.gz?q=/a/../b#frag")
    write("http", "location-host", b"//cdn.example.org:444/d/SHA256SUMS")
    write("http", "name", b"https://example.org/dl/caf%C3%A9%2Etar.gz?raw=1")
    # Plain http (fetch): a URL, a downgrade, a scheme-relative hop from an http base, and a body
    # without a length ending at the FIN (flags: eof, plain, HTTP_END_FIN) or a reset.
    write("http", "plain-url", b"http://example.org:8080/pkg-1.2.tar.gz?x=1#f")
    write("http", "plain-location", b"HTTP://cdn.example.org/d/f.bin")
    write("http", "plain-to-close-fin", bytes([2 | 4 | (1 << 3), 64, 7]) + responses["to-close"])
    write("http", "plain-to-close-reset", bytes([2 | 4 | (2 << 3), 64, 7]) + responses["to-close"])


# --- nts_ke: the server's records --------------------------------------------------------------

def rec(type_, body, critical=False):
    return struct.pack(">HH", type_ | (0x8000 if critical else 0), len(body)) + body


def nts_ke():
    cookies = b"".join(rec(5, bytes([i]) * 100) for i in range(8))
    write("nts_ke", "basic", rec(1, b"\x00\x00", True) + rec(4, b"\x00\x0f") + cookies +
          rec(0, b"", True))
    write("nts_ke", "server-port", rec(1, b"\x00\x00", True) + rec(4, b"\x00\x0f") +
          rec(5, b"c" * 64) + rec(6, b"ntp.example.org") + rec(7, b"\x00\x7b") +
          rec(0, b"", True))
    write("nts_ke", "warning", rec(1, b"\x00\x00", True) + rec(4, b"\x00\x0f") +
          rec(5, b"c" * 64) + rec(3, b"\x00\x01") + rec(0, b"", True))
    write("nts_ke", "error", rec(2, b"\x00\x01", True) + rec(0, b"", True))


# --- nts_ntp: [uid 32][xmt 8] then the reply (the harness's AEAD: 16-byte tag, then plaintext) --

def ef(type_, body):
    total = 4 + ((len(body) + 3) & ~3)
    return struct.pack(">HH", type_, total) + body + b"\0" * (total - 4 - len(body))


def nts_ntp():
    uid = bytes(range(0x40, 0x60))
    xmt = bytes([0xde, 0xad, 0xbe, 0xef, 1, 2, 3, 4])
    hdr = bytearray(48)
    hdr[0] = (4 << 3) | 4                         # NTPv4, server
    hdr[1] = 3
    hdr[12:16] = b"\x0a\x00\x00\x01"
    hdr[24:32] = xmt                               # origin = our transmit
    hdr[32:40] = bytes([0xed, 0, 0, 1, 0x80, 0, 0, 0])
    hdr[40:48] = bytes([0xed, 0, 0, 1, 0x80, 0x10, 0, 0])
    for n in (0, 1, 8):
        plain = b"".join(ef(0x0204, bytes([0xc0 + i]) * 96) for i in range(n))
        ct = b"\0" * 16 + plain
        nonce = bytes([7, 7, 7]) + b"\0" * 13
        body = struct.pack(">HH", len(nonce), len(ct)) + nonce + ct
        body += b"\0" * ((4 - len(body) % 4) % 4)
        auth = struct.pack(">HH", 0x0404, 4 + len(body)) + body
        write("nts_ntp", f"cookies-{n}", uid + xmt + bytes(hdr) + ef(0x0104, uid) + auth)


# --- certbundle: PEM files ---------------------------------------------------------------------

def certbundle():
    with tempfile.TemporaryDirectory() as t:
        key, crt = os.path.join(t, "k.pem"), os.path.join(t, "c.pem")
        pems = []
        for curve in ("prime256v1", "secp384r1"):
            subprocess.run(["openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt",
                            f"ec_paramgen_curve:{curve}", "-nodes", "-keyout", key, "-out", crt,
                            "-subj", f"/CN=SOS fuzz seed {curve}", "-days", "1"],
                           check=True, capture_output=True)
            with open(crt, "rb") as f:
                pems.append(f.read())
    write("certbundle", "one", pems[0])
    write("certbundle", "two-crlf", (pems[0] + b"\n# a comment\n" + pems[1]).replace(b"\n", b"\r\n"))


# --- the settings records (fuzz_setrec.c, fuzz_settab.c) ----------------------------------------

def setrec():
    def copy(kind, length, contents, *more):
        return bytes([kind, length]) + contents + bytes(more)

    a = struct.pack("<HH", 7, 5) + b"first"
    b = struct.pack("<HH", 7, 6) + b"second" + struct.pack("<HH", 0x8009, 0)
    save = bytes([0, 1, 6, 9])                      # one field, 9 bytes
    write("setrec", "never-saved", bytes([0, 1, 1]) + save + bytes([3, 4]))
    write("setrec", "two-copies", bytes([0]) + copy(0, len(b), b, 2) + copy(0, len(a), a, 1) +
          bytes([3]) + save + bytes([7, 4]))
    write("setrec", "a-cut-save", bytes([0]) + copy(0, len(a), a, 1) + copy(0, len(a), a, 1) +
          bytes([0x10, 65, 3, 1, 6, 9, 3]) + save)
    write("setrec", "provisioned", bytes([1]) + copy(4, len(a), a, 1) + bytes([1]) + save)
    write("setrec", "newer", bytes([0]) + copy(8, len(a), a, 2, 1) + copy(0, len(a), a, 1) +
          bytes([2, 1, 6, 9, 3, 4]))
    write("setrec", "damaged", bytes([0]) + copy(64, len(a), a, 1, 40, 1) +
          copy(64, len(a), a, 1, 40, 1) + save + bytes([2, 1, 6, 9]))
    write("setrec", "newer-beside-unsealed", bytes([1]) + copy(4, len(a), a, 1) +
          copy(8, len(a), a, 2, 1) + bytes([0x14, 64, 0]))
    write("setrec", "a-dead-sector", bytes([0]) + copy(0, len(a), a, 1) + copy(0, len(a), a, 1) +
          bytes([0x20, 1, 6, 9, 0x60, 1, 6, 9, 3]))


def settab():
    def f(tag, value):
        return struct.pack("<HH", tag, len(value)) + value

    user, key = f(1, b"\xe8\3ann"), f(4, b"\3key\6laptop\0\0\xe8\3")
    write("settab", "identity", bytes([0]) + f(1, b"\1" * 32) + f(2, struct.pack("<I", 10000)) +
          f(3, b"\2" * 16) + f(4, b"\3" * 32) + f(5, b"\4" * 85) + f(6, b"\5" * 32))
    write("settab", "system", bytes([1]) + user + f(2, b"\xea\3") + f(3, b"\xe9\3\3ops\xe8\3") +
          key + f(6, b"\4home12345678") + f(6, b"\4work") + f(7, b"US") + f(8, b"\1") +
          f(9, b"board") + f(10, b"\1\1\1\1\0\0\0\0") + f(11, b"\x0a\0\0\5") + f(12, b"\x18") +
          f(13, b"\x0a\0\0\1") + f(14, b"\6" * 32) + f(15, b"UTC") + f(16, b"UTC0") +
          f(17, b"time.example") + f(18, b"\x18\0") + f(19, b"\xfb"))
    write("settab", "system-may-sudo", bytes([1]) + user + f(2, b"\xe9\3") +
          f(4, b"\3key\6laptop\xe8\3\xff\xff") + f(9, b"board"))
    write("settab", "system-switches", bytes([1]) + f(20, b"\1") + f(21, b"\1") + f(22, b"\1") +
          f(23, b"\7\0") + f(24, b"\x5a\0") + f(25, b"\x11") + f(26, b"\xee\2") + f(27, b"\1") +
          f(28, b"\x40\0") + f(29, b"\xe8\3") + f(30, b"\x08") + f(31, b"\x21") + f(32, b"\x40") +
          f(33, b"\x20") + f(34, b"\x09") + f(35, b"\xfe\xff"))
    write("settab", "provisioned", bytes([0x40]) + f(5, b"password") + f(6, b"\4home12345678") +
          f(9, b"board") + f(4, b"\3key\0\0\0"))
    write("settab", "network", bytes([2]) + f(1, bytes([2, 6, 22, 0, 10, 0, 0, 0, 8, 255, 0, 0])) +
          f(2, b"\0\1\1\0") + f(3, bytes([0, 0, 0, 0, 0, 1, 0, 0, 0, 0])) + f(4, b"\1") +
          f(6, b"\7" * 32) + f(8, b"peer.example") + f(9, b"\x6c\xca") + f(10, b"\x0a\x63\0\2") +
          f(11, b"\x18") + f(12, b"\x19\0") + f(13, b"\x0a\0\0\0\x08") + f(14, b"\1\1\1\1") +
          f(0x8064, b"optional"))
    write("settab", "newer", bytes([1]) + f(9, b"board") + f(200, b"?"))


# --- ping: [id 2] then the IPv4 packet ----------------------------------------------------------

def checksum(b):
    if len(b) % 2:
        b += b"\0"
    s = sum(struct.unpack(f">{len(b) // 2}H", b))
    while s >> 16:
        s = (s & 0xffff) + (s >> 16)
    return ~s & 0xffff


def ip(payload, ttl=64):
    h = bytearray(struct.pack(">BBHHHBBH4s4s", 0x45, 0, 20 + len(payload), 0, 0, ttl, 1, 0,
                              bytes([192, 168, 1, 1]), bytes([192, 168, 1, 89])))
    h[10:12] = struct.pack(">H", checksum(bytes(h)))
    return bytes(h) + payload


def icmp(type_, rest, data):
    m = bytearray(struct.pack(">BBH", type_, 0, 0) + rest + data)
    m[2:4] = struct.pack(">H", checksum(bytes(m)))
    return bytes(m)


def ping():
    ident = 0x1234
    data = bytes(ord("a") + i % 26 for i in range(32))
    request = icmp(8, struct.pack(">HH", ident, 7), data)
    write("ping", "reply", struct.pack(">H", ident) + ip(icmp(0, struct.pack(">HH", ident, 7), data)))
    quoted = ip(request)[:28]                       # its IP header and 8 bytes of ICMP
    write("ping", "unreachable", struct.pack(">H", ident) + ip(icmp(3, b"\0" * 4, quoted)))
    write("ping", "ttl", struct.pack(">H", ident) + ip(icmp(11, b"\0" * 4, quoted)))


# --- terminal: [piece size] then bytes from a terminal ------------------------------------------

def terminal():
    write("terminal", "keys", b"\x03ls -l\r\x1b[A\x1b[1;5C\x1b[3~\x1bOP\x1b[200~paste\x1b[201~\x1bx\x7f")
    write("terminal", "strings", b"\x07a\x1b]10;rgb:ff/ff/ff\x07b\x1bP1$r0m\x1b\\\r\x1b_Gi=1;OK\x1b\\\x1b]x\x1b]0;a\rb\x03c")
    write("terminal", "text", b"\x05caf\xc3\xa9 \xe2\x82\xac \xf0\x9f\x98\x80 \xc3 \x1b]0;title\x07\r\n\xed\xa0\x80")


# --- words: a typed command line --------------------------------------------------------------

def words():
    write("words", "quotes", b"echo \"a   b\" 'x|y' a\\ b \"\\\"q\\\\\" a\"b c\"d '' \"\"")
    write("words", "pipes", b"dmesg|grep -i 'no route'|head 3 >> /log/d.txt")
    write("words", "lua", b"lua -e 'print(\"hi\" .. 1 > 0)' > /out")
    write("words", "glob", b"cat /sys/log/*.log b?t '*.q' x\\* \"y?\"* caf\xc3\xa9* .*")
    write("words", "home", b"cp ~/a ~ '~/b' \\~ ~\"/c\" ~bob x/~ ./~|tee ~/d>~")
    write("words", "operators", b"a 2>&1 ';' \\< x&y || b; c && d < e &")
    write("words", "errors", b"wall don't \\")
    write("words", "parts", b"say a && 'if' '#b' ; c '(d)' \\; || e  # f ; g")


# --- globexp: a digit (which request for memory fails), a line, and a tree's paths ----------------

def globexp():
    write("globexp", "300", b'0rm *\n+')
    write("globexp", "bytes", b'0cat *\xff ?\xc3\xa9*\n\xc3\xa9\xff\nz\xff\n')
    write("globexp", "directories", b'0cp */*.c ?/ out/\na/x.c\na/y.c\nb/x.c\nd/')
    write("globexp", "dots-no-memory", b'2rm ../*/../?/. ./*\na/b\nc\n')
    write("globexp", "dots-long", b'0rm *' + b'/.' * 125 + b''.join(b'\nd%02d/' % i for i in range(40)))
    write("globexp", "files", b'0rm *.txt b/*\na.txt\nb.txt\nb/c\nb/d/\nz')
    write("globexp", "many", b'0rm */n*\na/+\nb/+')
    write("globexp", "name-is-a-pattern", b'0r? *x "*"? > o*\nrm\nax\nbx\nout')
    write("globexp", "no-memory", b'1rm *\na')
    write("globexp", "no-memory-later", b'3rm */*\naaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa/+')
    write("globexp", "options-and-counts", b'0rm * 1*\n-r\n12\n1/x\n.hidden')
    write("globexp", "pipe", b'0lua *.lua ".x"* | tee -a o*\na.lua\nout\n')
    write("globexp", "read-error", b'0rm a/* b/*\na/x\nb/y\nb/!\nb/z')
    write("globexp", "read-error-echo", b'0echo b/* a/*\na/x\nb/y\nb/!')
    write("globexp", "tar", b'0tar cf *.tgz -C d* a*\nx.tgz\nd1/\na1\na2')


# --- complete: a digit (bits: see the target), the line up to Tab, and names ----------------------

def complete():
    write("complete", "app", b'0~/app f; app ~\nfile')
    write("complete", "backslash", b'0cat x\\\nx y\nx\nx|y')
    write("complete", "directory", b'0cd d/\ndocs/\nfile\nd e/')
    write("complete", "double-quote", b'0cat "a\na"b\\c\na  b\n')
    write("complete", "file", b'0cat no\nnotes.txt\nnose/\nother')
    write("complete", "hostile", b'0cat e\nesc\x1b[2J\ne\xe2\x80\xae\ne\xc2\x9b\ne\xff\ne\xc2\xa0\n\xc3\xa9\ne\xed\xa0\x80\ne\xc0\x80')
    write("complete", "no-home", b'4cat ~\nx')
    write("complete", "prefixes", b'0sudo time log \nx')
    write("complete", "quote", b"0cat 'it\nit's\nit is\n")
    write("complete", "redirect-home", b'2cat x > ~/o\nout\n')
    write("complete", "root-words", b'1log e\nx')
    write("complete", "scripts", b'0fo\nfoo\nfoo bar\ncat')
    write("complete", "stage", b'0a && cat x | te\ntest\nterm')
    write("complete", "values", b'0key del a\nabc\na b\n')


# --- shell: a session's first byte, then what is typed (0xfb to 0xff: see the target) -------------

def shell():
    write("shell", "by-name", b'\x04bn-opts a b\rtime bn-lua | wc\r/var/bin/bn-env &\r')
    write("shell", "editing", b'\x00say \xc3\xa9\xe6\xbc\xa2 abc\x1b[D\x1b[D\x7f\r\x12say\x12\x07\x1b[A\x1b[B\x15\x19\r')
    write("shell", "hostile", b'\x01hostile\rhalf\rsplit\rcat *.txt\rrm *\r')
    write("shell", "jobs-and-pager", b'\x00src 2000 | rd &\rgen 2000 | grep a | more\r\xfe\x04q\xfe\x03jobs -o 1\r')
    write("shell", "line-of-parts", b'\x00say hi && who | grep w > /f ; job &\r\xfe\x0fjobs\r\xfe\x05')
    write("shell", "logout", b'\x05sudo who\rpw\rlogout\rlogout\r')
    write("shell", "no-memory", b'\x00\xfc\x05job | grep s | wc > /f\r\xfe\x0f\xfc\x02say a && gen 900 | more\r\xfe\x05q')
    write("shell", "one-line", b'\x08say one ; job && ask\ryes\r')
    write("shell", "outside", b'\x00make\r\xfe\x0f\xfb\x04say x\xfb\x04\r\xfb\x01gen 2000\r\xfe\x03\x03\xfb\x01')
    write("shell", "quoted-counts", b"\x00'sync -1'\r'chunky 5 -1'\r\xfe\x03")
    write("shell", "questions", b'\x00askend && say x\r\xfe\x02yes\rask\r\x03asksecret\rpw\r')
    write("shell", "scripts", b'\x00sh /s2\r\xfe\x04yes\r\xfe\x0f\nsh /s4 &\r\xfe\x0ffg\ryes\r\x11')
    write("shell", "stop-bg-fg", b'\x04job\r\xfe\x01\x1a\xfe\x02bg\r\xfe\x08jobs\rfg %1\r\x03')
    write("shell", "tab", b'\x00cat do\tgu\t\t\rtimectl s\t\t\r')


# --- tzrule: [year - 1970] then a POSIX TZ rule ------------------------------------------------

def tzrule():
    with open(os.path.join(HERE, "..", "..", "tz", "zones.bundle"), "rb") as f:
        rules = sorted({line.split(b" ")[1].strip() for line in f if not line.startswith(b"#")})
    for i, r in enumerate(rules):                   # each distinct rule the zones use
        write("tzrule", "bundle-%03d" % i, bytes([56]) + r)
    write("tzrule", "all-year-dst", bytes([56]) + b"EST5EDT,0/0,J365/25")
    write("tzrule", "limits", bytes([255]) + b"AAA-24BBB+24,J1/167,J2/-167")
    write("tzrule", "julian", bytes([58]) + b"AAA0BBB,J60/0,59/-1:30:15")
    write("tzrule", "negative-dst", bytes([56]) + b"IST-1GMT0,M10.5.0,M3.5.0/1")
    write("tzrule", "past-24h", bytes([56]) + b"<+05>-5<+06>,J100/100,J300/-100:59:59")


# --- gz: [piece - 1][buffer / 16 - 1] then a gzip file -----------------------------------------

def gz_member(data, level=6, header=None, wbits=31):
    if header is None:
        c = zlib.compressobj(level, zlib.DEFLATED, wbits)
        return c.compress(data) + c.flush()
    # A hand-made header (all of FTEXT FHCRC FEXTRA FNAME FCOMMENT), raw deflate, the trailer.
    c = zlib.compressobj(level, zlib.DEFLATED, -15)
    body = c.compress(data) + c.flush()
    h = b"\x1f\x8b\x08\x1f" + struct.pack("<I", 0) + b"\x00\x03"
    h += struct.pack("<H", 4) + b"ab\x00\x00" + b"name.txt\x00" + b"comment\x00"
    h += struct.pack("<H", zlib.crc32(h) & 0xffff)
    return h + body + struct.pack("<II", zlib.crc32(data), len(data) & 0xffffffff)


def gz():
    text = b"".join(b"%d\n" % i for i in range(1, 700))
    one = gz_member(text)
    write("gz", "one", bytes([255, 255]) + one)
    write("gz", "small-pieces", bytes([0, 0]) + one)
    write("gz", "members", bytes([6, 3]) + gz_member(text[:900]) + gz_member(b"") +
          gz_member(text[900:], 1))
    write("gz", "zeros", bytes([30, 10]) + one + bytes(600))
    write("gz", "junk", bytes([30, 10]) + one + b"junk")
    write("gz", "zeros-junk", bytes([30, 10]) + one + bytes(20) + b"\x1f\x8b")
    write("gz", "stored", bytes([100, 255]) + gz_member(bytes(range(256)) * 4, 0))
    write("gz", "fixed", bytes([1, 0]) + gz_member(b"hello, hello, hello", 9))
    write("gz", "header", bytes([3, 7]) + gz_member(text[:500], 6, header=True))
    bad = bytearray(one)
    bad[-8] ^= 0xff
    write("gz", "bad-crc", bytes([50, 50]) + bytes(bad))
    write("gz", "cut", bytes([50, 50]) + one[:len(one) // 2])
    write("gz", "zlib-not-gzip", bytes([50, 50]) + gz_member(text[:300], 6, wbits=15))
    write("gz", "bomb", bytes([255, 255]) + gz_member(bytes(200000), 9))


# --- sums: [block size / 37, 0 for one buffer] then a checksum list --------------------------

def sums():
    h256 = b"e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"
    h1 = b"da39a3ee5e6b4b0d3255bfef95601890afd80709"
    h512 = (b"cf83e1357eefb8bdf1542850d66d8007d620e4050b5715dc83f4a921d36ce9ce"
            b"47d0d13c5d85f2b0ff8318d2877eec2f63b931bd47417a81a538327af927da3e")
    write("sums", "gnu", bytes([1]) + b"# SHA256SUMS\n" + h256 + b"  pkg-1.2.tar.gz\n" + h256
          + b" *bin/tool\n\n" + h256.upper() + b"  dos\r\n")
    write("sums", "bsd", bytes([0]) + b"SHA256 (pkg.tar.gz) = " + h256 + b"\nSHA1 (x) = " + h1
          + b"\nSHA512 (odd) = name) = " + h512 + b"\n")
    write("sums", "escaped", bytes([2]) + b"\\" + h256 + b"  a\\nb\\\\c\n\\SHA256 (n\\n) = "
          + h256 + b"\n\\" + h256 + b"  bad\\t\n")
    write("sums", "unsafe", bytes([3]) + h256 + b"  ../up\n" + h256 + b"  /abs\n" + h256
          + b"  a\\..\\b\n" + h256 + b"  0:/x\n" + h256 + b"  .. /y")
    write("sums", "long", bytes([255]) + b"x" * 4097 + b"\n" + h1 + b"  ok\n" + b"y" * 5000)


# --- unzip: an archive (tests/data/archives/zip, tools/make-archive-fixtures.sh) ---------------

def unzip():
    import io
    import zipfile
    d = os.path.join(HERE, "..", "data", "archives", "zip")
    for name in ("python", "stream", "bsdtar"):
        with open(os.path.join(d, name + ".zip"), "rb") as f:
            write("unzip", name, f.read())
    b = io.BytesIO()
    with zipfile.ZipFile(b, "w", zipfile.ZIP_DEFLATED) as z:
        for name, data in (("a", b"aaaa"), ("../up", b"x"), ("/abs", b"y"), ("d/e/f", b"z" * 9000)):
            z.writestr(zipfile.ZipInfo(name, (2026, 3, 4, 5, 6, 6)), data)
        z.comment = b"a comment"
    write("unzip", "names", b.getvalue())
    # Paths past 255 bytes (#1427), into the target /out: a file at the card's 511 bytes and one
    # a byte longer, in a directory too deep for a temporary beside them, and another such file.
    b = io.BytesIO()
    with zipfile.ZipFile(b, "w", zipfile.ZIP_STORED) as z:
        deep = "a" * 200 + "/" + "b" * 200 + "/"
        for name, data in ((deep + "f" * 104, b"deep"), (deep + "x" * 105, b"over"),
                           ("d" * 250 + "/f", b"far")):
            z.writestr(zipfile.ZipInfo(name, (2026, 3, 4, 5, 6, 6)), data)
    write("unzip", "deep", b.getvalue())


# --- tar: [piece / 3] then an archive (tests/data/archives/tar, tools/make-archive-fixtures.sh),
# or a name for tar_write.c ---------------------------------------------------------------------

def tar():
    d = os.path.join(HERE, "..", "data", "archives", "tar")
    for name, piece in (("ustar.tar", 255), ("gnu.tar", 0), ("pax.tar", 7), ("v7.tar", 170),
                        ("evil.tar", 3), ("pax-evil.tar", 1), ("global.tar", 100),
                        ("b256.tar", 20), ("old.tar", 50), ("signed.tar", 2),
                        ("toolong.tar", 30), ("paxbig.tar", 11), ("links.tar", 90),
                        ("noend.tar", 13), ("badsum.tar", 171), ("nodate.tar", 40)):
        with open(os.path.join(d, name), "rb") as f:
            data = f.read()
        # The end's zero blocks and padding past the first two add nothing for the fuzzer.
        while len(data) > 1024 and data[-1536:] == bytes(1536):
            data = data[:-512]
        write("tar", name.replace(".tar", ""), bytes([piece]) + data)
    # Names for tar_write.c's round trip: split into ustar's prefix, and only a pax record holds.
    write("tar", "name-prefix", bytes([0]) + b"p" * 150 + b"/" + b"q" * 90)
    write("tar", "name-pax", bytes([0]) + "caf\u00e9/".encode() * 20 + "\u00e9".encode() * 60)


# --- sftp_fs: operations (fuzz_sftp_fs.c LLVMFuzzerTestOneInput) ------------------------------

FA_READ, FA_WRITE, FA_CREAT, FA_TRUNC, FA_APPEND = 0x01, 0x02, 0x14, 0x08, 0x30


def sp(path):
    return bytes([len(path)]) + path


def s_open(path, flags, wait=0):
    return bytes([wait << 4 | 0, flags & 0xff, (flags >> 1) & 0x80]) + sp(path)


def s_len(n):
    return bytes([2, n]) if 0 <= n < 256 else bytes([0, -n - 1]) if n < 0 else bytes([1, n // 8])


def s_ofs(at):
    if at % 5 == 0 and at // 5 < 0x80:
        return bytes([at // 5])
    return bytes([0x80]) + struct.pack(">II", at & 0xffffffff, at >> 32)


def s_read(fd, n, at=0, wait=0):
    return bytes([wait << 4 | 1, fd + 2]) + s_len(n) + s_ofs(at)


def s_write(fd, data, at=0, wait=0, fail=False):
    op = wait << 4 | 2 | (0x88 if fail else 0)
    return bytes([op, fd + 2]) + s_len(len(data)) + s_ofs(at) + data


def s_close(fd):
    return bytes([3, fd + 2])


def s_path_op(op, path):
    return {"remove": b"\x04", "mkdir": b"\x06\x00", "rmdir": b"\x07"}[op] + sp(path)


def s_setstat(sub, path=None, fd=None, v=None):
    """op 6's SETSTAT functions (#676): 1 check, 2 settime, 3 truncate by path; 4 ftruncate,
    5 fsettime, 6 check by handle."""
    arg = sp(path) if fd is None else bytes([fd + 2])
    return bytes([6, sub]) + arg + (b"" if v is None else struct.pack(">I", v))


def s_rename(a, b):
    return bytes([5]) + sp(a) + sp(b)


def sftp_fs():
    # The target's session may write in /pub alone; the top and the rest are root's.
    write("sftp_fs", "upload", s_open(b"/pub/up.txt", FA_WRITE | FA_CREAT | FA_TRUNC) +
          s_write(0, b"hello", 0) + s_write(0, b", world", 5, wait=8) + s_close(0) +
          s_open(b"/pub/up.txt", FA_READ) + s_read(0, 64) + s_read(0, 5, 7) + s_close(0) +
          s_rename(b"/pub/up.txt", b"/pub/done.txt") + s_path_op("remove", b"/pub/done.txt"))
    write("sftp_fs", "append", s_open(b"/pub/log.txt", FA_WRITE | FA_CREAT) + s_write(0, b"a") +
          s_close(0) + s_open(b"/pub/log.txt", FA_WRITE | FA_APPEND) + s_write(0, b"b", 1) +
          s_write(0, b"c", 2, wait=15, fail=True) + s_close(0))
    protected = [b"/var/conf/x", b"/VAR./y", b"0:/var/conf/z", b"\\var\\conf\\a", b"/var",
                 b"/var/conf", b"/a/../var/conf/b", b"sys/c", b"/var /CONF. /d", b"/sys\x01e",
                 b"1:/sys/f", b"/./var/./conf/g", b"/sys", b"/top", b"/pub"]
    write("sftp_fs", "protected", b"".join(
        s_open(p, FA_WRITE | FA_CREAT) + s_path_op("remove", p) + s_path_op("mkdir", p) +
        s_path_op("rmdir", p) + s_rename(b"/pub/ok", p) + s_rename(p, b"/pub/ok") for p in protected) +
        s_open(b"/var/conf/read-only", FA_READ))
    write("sftp_fs", "offsets", s_open(b"/pub/f", FA_READ | FA_WRITE | FA_CREAT) +
          s_write(0, b"x", 1 << 32) + s_write(0, b"y", 511) + s_write(0, b"z" * 8, 508) +
          s_read(0, -1) + s_read(0, 255, 0xffffffff) + s_read(0, 2040, 0) +
          s_write(0, b"", 0) + s_close(0))
    write("sftp_fs", "handles", b"".join(s_open(b"/pub/h%d" % i, FA_WRITE | FA_CREAT)
                                         for i in range(9)) +
          s_read(-2, 1) + s_read(9, 1) + s_close(9) + s_close(-1) + s_close(3) + s_close(3) +
          s_write(3, b"gone") + s_open(b"/pub/again", FA_READ | FA_WRITE | FA_CREAT))
    write("sftp_fs", "no-mode", s_open(b"/pub/x", 0) + s_open(b"/pub/x", FA_CREAT) +
          s_open(b"/missing", FA_READ))
    write("sftp_fs", "setstat", s_open(b"/pub/s.txt", FA_WRITE | FA_CREAT) + s_write(0, b"hello") +
          s_setstat(5, fd=0, v=1700000000) + s_setstat(4, fd=0, v=2) + s_setstat(6, fd=0) +
          s_close(0) + s_setstat(1, b"/pub/s.txt") + s_setstat(2, b"/pub/s.txt", v=0) +
          s_setstat(3, b"/pub/s.txt", v=4) + s_setstat(3, b"/pub/s.txt", v=0x80000000) +
          s_open(b"/pub/s.txt", FA_READ) + s_setstat(4, fd=0, v=9) + s_close(0) +
          b"".join(s_setstat(2, p, v=1700000000) + s_setstat(3, p, v=0) for p in protected))
    # Paths at the file layer's limit, 511 bytes, and one byte past it (#1427), under /pub, where
    # the target's session may write. A byte 0x1f in a path is 50 bytes 'a' to the target, so
    # `run` is a name of 250 bytes.
    run = b"/" + b"\x1f" * 5
    a, b = b"/pub" + run, b"/pub" + run + run
    at511, also511, at512 = b + b"/1234", b + b"/abcd", b + b"/12345"
    write("sftp_fs", "long", s_path_op("mkdir", a) + s_path_op("mkdir", b) +
          s_open(at511, FA_WRITE | FA_CREAT | FA_TRUNC) + s_write(0, b"at 511") +
          s_setstat(5, fd=0, v=1700000000) + s_setstat(4, fd=0, v=4) + s_close(0) +
          s_setstat(1, at511) + s_setstat(2, at511, v=1700000000) + s_setstat(3, at511, v=2) +
          s_open(at511, FA_READ) + s_read(0, 64) + s_close(0) +
          s_rename(at511, also511) + s_rename(also511, also511) + s_rename(also511, at512) +
          s_rename(at512, also511) + s_rename(a, b + b"/in") +
          s_open(at512, FA_WRITE | FA_CREAT) + s_path_op("mkdir", at512) +
          s_path_op("remove", at512) + s_path_op("rmdir", at512) + s_setstat(3, at512, v=0) +
          s_path_op("mkdir", b + run) + s_open(b + run + b"/f", FA_WRITE | FA_CREAT) +
          s_path_op("remove", also511) + s_path_op("rmdir", b) + s_path_op("rmdir", a))


# --- sshd_auth: the trusted keys, then steps (fuzz_sshd_auth.c LLVMFuzzerTestOneInput) --------

def ssh_blob(type_, body):
    return struct.pack(">I", len(type_)) + type_ + body


ED_KEY = ssh_blob(b"ssh-ed25519", struct.pack(">I", 32) + bytes(range(0x40, 0x60)))
EC_KEY = ssh_blob(b"ecdsa-sha2-nistp256", struct.pack(">I", 8) + b"nistp256" +
                  struct.pack(">I", 65) + b"\x04" + bytes(range(64)))


def a_keys(users, *keys):
    """The users (names), then the keys: blob, comment and the users it is listed for (0: root,
    n: the nth of `users`)."""
    out = bytes([len(users)])
    for name in users:
        out += bytes([len(name) - 1]) + name
    out += bytes([len(keys)])
    for blob, comment, picks in keys:
        out += bytes([len(blob) - 1]) + blob + bytes([len(comment)]) + comment
        out += bytes([len(picks) - 1]) + bytes(picks)
    return out


def a_step(step, login, key):
    return bytes([step, len(login)]) + login + key


def a_trusted(index, edit=0):
    return bytes([0x80 | index, edit])


def a_key(blob):
    return bytes([len(blob)]) + blob


def sshd_auth():
    keys = a_keys([b"alice", b"bob"], (ED_KEY, b"laptop", [0, 1]), (EC_KEY, b"phone", [2]))
    write("sshd_auth", "logins", keys +
          a_step(0, b"root", a_trusted(0)) +                    # accepted: root's key
          a_step(0, b"alice", a_trusted(0)) +                   # accepted: listed for alice too
          a_step(0, b"bob", a_trusted(0)) +                     # a key that isn't bob's
          a_step(0, b"bob", a_trusted(1)) +                     # accepted
          a_step(0, b"ali", a_trusted(0)) +                     # a prefix of a name
          a_step(0, b"alicex", a_trusted(0)) +                  # an extension of one
          a_step(0, b"root\0x", a_trusted(0)) +                 # a NUL inside the name
          a_step(0, b"", a_trusted(0)) +                        # no name
          a_step(0, b"root", a_trusted(1, 0x41)) +              # one byte off
          a_step(0, b"root", a_trusted(0, 0x83)) +              # cut short
          a_step(0x40, b"root", a_trusted(0)) +                 # no key
          a_step(0x88, b"root", a_trusted(0)) +                 # a password request
          a_step(1, b"root", a_trusted(0)) +                    # login in slot 1
          a_step(4, b"\x1b[2Jevil\x07\x7f\xff", a_trusted(1)) +   # slot 2, a hostile name
          a_step(0x41, b"alice", a_trusted(0)) +                # an SFTP session
          a_step(0x21, b"bob", a_trusted(0)) +                  # a record no check made
          a_step(2, b"", a_trusted(1)) + a_step(2, b"", a_key(b"")))
    write("sshd_auth", "no-keys", a_keys([]) + a_step(0, b"root", a_key(ED_KEY)) +
          a_step(1, b"root", a_key(ED_KEY)) + a_step(2, b"", a_key(ED_KEY)))
    write("sshd_auth", "long", a_keys([b"u" * 16], (bytes(128), b"c" * 40, [1, 0, 1])) +
          a_step(0, b"u" * 16, a_key(bytes(128))) + a_step(13, b"n" * 63, a_key(bytes(128))) +
          a_step(1, b"u" * 16, a_key(bytes(143))) + a_step(0x81, b"x", a_trusted(0)))


# --- path: [cwd length][cwd] then the argument (fuzz_path.c LLVMFuzzerTestOneInput) ------------

def path():
    cases = {
        "absolute": (b"/", b"/var/log/auth.log"),
        "relative": (b"/var", b"log/../log/./auth.log"),
        "up": (b"/tmp/a", b"../../certs/roots.pem"),
        "dots": (b"/", b"/a/./b/../c/"),
        "case": (b"/", b"/CERTS./x"),
        "spaces": (b"/", b"/var /LOG. /d"),
        "backslash": (b"/", b"\\var\\log\\a"),
        "backslash-dots": (b"/", b"/var\\..\\x"),       # /var/x on exFAT, /x resolved
        "backslash-into": (b"/", b"/x\\..\\certs\\y"),
        "299-backslash-dotdot": (b"/", b"/var/log/..\\probe298"),   # #299 as found on dev-1
        "drive": (b"/", b"0:/certs/z"),
        "control": (b"/", b"/certs\x01e"),
        "near": (b"/", b"/var/logs/x"),
        "cwd-dots": (b"/var/./log/../tmp/", b"x"),
        "long": (b"/" + b"d" * 120, b"e/" * 70),
        "utf8": (b"/", "/caf\u00e9/\u017fertificates".encode()),
        # As ext4 reads them (tests/fuzz/ext4_model.h), where exFAT reads another path.
        "ext4-up-into": (b"/", b"/home/../sys/x"),          # /sys/x; /home/sys/x on exFAT
        "ext4-up-conf": (b"/", b"/var/mail/../conf/x"),     # /var/conf/x; /var/mail/conf/x there
        "ext4-itself": (b"/", b"/var/mail/.."),             # /var itself: a mode or a date
        "ext4-case": (b"/", b"/SYS/x"),                     # another directory; /sys on exFAT
        "ext4-dot-end": (b"/", b"/sys./x"),                 # the same
    }
    for name, (cwd, arg) in cases.items():
        write("path", name, bytes([len(cwd)]) + cwd + arg)


# fuzz_sftp: messages a logged-in client sends (tests/fuzz/ssh_replay.h
# ssh_server_replay_logged_in): each a 16-bit length and the message. ssh_replay_check
# --logged-in checks each seed gets as far as its name says (seed-sftp-*, seed-login-*).
def ssh_str(b):
    return struct.pack(">I", len(b)) + b


def m(body):
    return struct.pack(">H", len(body)) + body


def chan_open(kind=b"session", window=0x200000, packet=0x8000):
    return m(bytes([90]) + ssh_str(kind) + struct.pack(">III", 0, window, packet))


def chan_req(kind, extra=b"", reply=True):
    return m(bytes([98]) + struct.pack(">I", 0) + ssh_str(kind) + bytes([reply]) + extra)


def chan_data(data):
    return m(bytes([94]) + struct.pack(">I", 0) + ssh_str(data))


def fx(type_, req, body=b""):
    """An SFTP packet; req None for INIT."""
    payload = bytes([type_]) + (b"" if req is None else struct.pack(">I", req)) + body
    return struct.pack(">I", len(payload)) + payload


def handle(n):
    return ssh_str(struct.pack(">II", n, 0))     # wolfSSH's: a counter, low word first


def attrs(size=None, perm=None, times=None):
    flags, body = 0, b""
    if size is not None:
        flags |= 1
        body += struct.pack(">Q", size)
    if perm is not None:
        flags |= 4
        body += struct.pack(">I", perm)
    if times is not None:
        flags |= 8
        body += struct.pack(">II", *times)
    return struct.pack(">I", flags) + body


SFTP_INIT = fx(1, None, struct.pack(">I", 3))
FXF_READ, FXF_WRITE, FXF_APPEND, FXF_CREAT, FXF_TRUNC, FXF_EXCL = 1, 2, 4, 8, 0x10, 0x20


def sftp_session(*packets, split=None):
    """The subsystem, INIT, then the packets as channel data: one message each, or the stream
    cut every `split` bytes (SFTP packets across channel messages)."""
    stream = SFTP_INIT + b"".join(packets)
    out = chan_open() + chan_req(b"subsystem", ssh_str(b"sftp"))
    if split:
        return out + b"".join(chan_data(stream[i:i + split]) for i in range(0, len(stream), split))
    return out + chan_data(SFTP_INIT) + b"".join(chan_data(p) for p in packets)


def sftp():
    p = lambda s: ssh_str(s.encode())
    home = "/home/me"                           # memcard.h: all this session may write
    files = [
        fx(16, 1, p(".")),                                          # REALPATH
        fx(17, 2, p(home + "/up.txt")), fx(7, 3, p("/home")),              # STAT, LSTAT
        fx(3, 4, p(home + "/up.txt") + struct.pack(">I", FXF_READ) + attrs()),            # OPEN: 0
        fx(5, 5, handle(0) + struct.pack(">QI", 0, 64)),            # READ
        fx(8, 6, handle(0)),                                        # FSTAT
        fx(4, 7, handle(0)),                                        # CLOSE
        fx(3, 8, p(home + "/new.txt") + struct.pack(">I", FXF_WRITE | FXF_CREAT | FXF_TRUNC) +
           attrs(perm=0o644)),                                      # OPEN: 1
        fx(6, 9, handle(1) + struct.pack(">Q", 0) + ssh_str(b"written\n")),        # WRITE
        fx(6, 10, handle(1) + struct.pack(">Q", 100) + ssh_str(b"past the end")),
        fx(10, 11, handle(1) + attrs(times=(1700000000, 1700000000))),           # FSETSTAT
        fx(4, 12, handle(1)),
        fx(11, 13, p(home)), fx(12, 14, handle(2)), fx(12, 15, handle(2)),         # OPENDIR 2
        fx(4, 16, handle(2)),
        fx(14, 17, p(home + "/dir") + attrs()), fx(18, 18, p(home + "/new.txt") + p(home + "/dir/moved.txt")),
        fx(9, 19, p(home + "/dir/moved.txt") + attrs(perm=0o444)),       # SETSTAT
        fx(13, 20, p(home + "/dir/moved.txt")), fx(15, 21, p(home + "/dir")),    # REMOVE, RMDIR
        fx(19, 22, p(home + "/up.txt")),                            # READLINK, SYMLINK
        fx(20, 23, p(home + "/link") + p(home + "/up.txt")),
        fx(200, 24, p("statvfs@openssh.com") + p("/")),            # EXTENDED
        fx(200, 25, p("posix-rename@openssh.com") + p(home + "/up.txt") + p(home + "/up2.txt")),
        fx(17, 26, p(home + "/up2.txt")),
    ]
    write("sftp", "sftp-files", sftp_session(*files))
    write("sftp", "sftp-split", sftp_session(*files, split=7))
    # What owners and modes refuse: the top, /var and /sys and what is in them, renames in, out and
    # of these directories themselves, and the spellings FatFs read its own way.
    guarded = [
        fx(3, 1, p("/var/conf/tls/x.pem") + struct.pack(">I", FXF_WRITE | FXF_CREAT) + attrs()),
        fx(3, 2, p("/sys/log/syslog") + struct.pack(">I", FXF_WRITE | FXF_APPEND) + attrs()),
        fx(13, 3, p("/sys/log/syslog")), fx(15, 4, p("/var")), fx(15, 5, p("/sys/log")),
        fx(18, 6, p(home + "/up.txt") + p("/var/conf/tls/up.txt")),
        fx(18, 7, p("/var/conf/tls/roots.pem") + p(home + "/ca.pem")),
        fx(14, 8, p("/VAR/new") + attrs()), fx(14, 9, p("/sys/./log/x") + attrs()),
        fx(13, 10, p("/home/../var/conf/tls/roots.pem")), fx(13, 11, p("/sys\\log\\syslog")),
        fx(13, 12, p("/x\\..\\sys\\log\\syslog")), fx(13, 13, p("0:/sys/log/syslog")),
        fx(13, 14, p("/sys./log/syslog")), fx(13, 15, p("/sys /log/syslog")),
        fx(9, 16, p("/var/conf/tls/roots.pem") + attrs(perm=0o777)),
        fx(200, 17, p("posix-rename@openssh.com") + p(home + "/up.txt") + p("/sys/log/x")),
        fx(18, 18, p("/var") + p("/v")), fx(18, 19, p("/var") + p(home + "/v")),
        fx(18, 20, p(home) + p("/me")), fx(14, 21, p("/top") + attrs()),
        fx(3, 22, p("/top.txt") + struct.pack(">I", FXF_WRITE | FXF_CREAT) + attrs()),
        fx(13, 23, p("/up.txt")),
    ]
    write("sftp", "sftp-protected", sftp_session(*guarded))
    # Moves SOS rightly makes on an ext4 card, into a directory whose name FatFs read as
    # the source's own (another case, a dot at its end): memcard.c's check of a move into
    # itself must not take them for one. Then a move that is into itself, which SOS refuses.
    apart = [
        fx(14, 1, p(home + "/d") + attrs()), fx(14, 2, p(home + "/D") + attrs()),
        fx(18, 3, p(home + "/d") + p(home + "/D/x")),
        fx(14, 4, p(home + "/w") + attrs()), fx(14, 5, p(home + "/w.") + attrs()),
        fx(18, 6, p(home + "/w") + p(home + "/w./x")),
        fx(14, 7, p(home + "/e") + attrs()), fx(18, 8, p(home + "/e") + p(home + "/e/x")),
    ]
    write("sftp", "sftp-move-apart", sftp_session(*apart))
    # Paths at the limit, 511 bytes (#1427): an upload, its attributes, a rename with both names
    # long, a listing. Then paths past it, which every request refuses: 512 bytes, and one of
    # 2000. The stream is cut as a client cuts it: no message is longer than the packet size the
    # server gave. Both seeds stay near the size of the others, which sets the length libFuzzer
    # mutates up to.
    a = home + "/" + "a" * 246
    b = a + "/" + "b" * 246
    at511, also511, at512 = b + "/12345678", b + "/abcdefgh", b + "/123456789"
    long = [
        fx(14, 1, p(a) + attrs()), fx(14, 2, p(b) + attrs()),                     # MKDIR
        fx(3, 3, p(at511) + struct.pack(">I", FXF_WRITE | FXF_CREAT) + attrs(perm=0o644)),
        fx(6, 4, handle(0) + struct.pack(">Q", 0) + ssh_str(b"long\n")), fx(4, 5, handle(0)),
        fx(17, 6, p(at511)), fx(18, 7, p(at511) + p(also511)),                    # STAT, RENAME
        fx(11, 8, p(b)), fx(12, 9, handle(1)), fx(4, 10, handle(1)),              # OPENDIR
        fx(13, 11, p(also511)),                                                   # REMOVE
    ]
    write("sftp", "sftp-long", sftp_session(*long, split=1024))
    too_long = [
        fx(16, 1, p(at512)), fx(14, 2, p(at512) + attrs()),                       # REALPATH, MKDIR
        fx(3, 3, p(at512) + struct.pack(">I", FXF_WRITE | FXF_CREAT) + attrs()),
        fx(11, 4, p(at512)), fx(13, 5, p(at512)),                                 # OPENDIR, REMOVE
        fx(17, 6, p(b + "/" + "c" * 1497)),                                       # STAT, 2000 bytes
        fx(16, 7, p("/")),
    ]
    write("sftp", "sftp-too-long", sftp_session(*too_long, split=1024))
    # The channel layer: a shell, window and packet sizes, data before and after EOF, a second
    # channel, refused requests, a global request, a rekey's start, ignore/debug.
    write("sftp", "login-shell",
          chan_open(window=64, packet=32) + chan_req(b"pty-req", ssh_str(b"xterm") +
                                                     struct.pack(">IIII", 80, 24, 0, 0) +
                                                     ssh_str(b"")) +
          chan_req(b"env", ssh_str(b"LANG") + ssh_str(b"C")) + chan_req(b"shell") +
          chan_data(b"help\r") + m(bytes([93]) + struct.pack(">II", 0, 4096)) +
          chan_req(b"window-change", struct.pack(">IIII", 100, 30, 0, 0), reply=False) +
          chan_req(b"exec", ssh_str(b"ls")) + chan_open(b"direct-tcpip") +
          m(bytes([80]) + ssh_str(b"keepalive@openssh.com") + b"\x01") +
          m(bytes([2]) + ssh_str(b"ignored")) + m(bytes([4, 1]) + ssh_str(b"debug") +
                                                   ssh_str(b"")) +
          m(bytes([96]) + struct.pack(">I", 0)) + chan_data(b"after eof") +
          m(bytes([97]) + struct.pack(">I", 0)))
    write("sftp", "sftp-then-close",
          sftp_session(fx(16, 1, ssh_str(b"/"))) + m(bytes([96]) + struct.pack(">I", 0)) +
          m(bytes([97]) + struct.pack(">I", 0)) + m(bytes([1]) + struct.pack(">I", 11) +
                                                     ssh_str(b"bye") + ssh_str(b"")))


# --- certchain: [len A, 2 bytes big-endian] then certificate A, then B (the rest) ----------------

def certchain():
    certs = os.path.join(HERE, "..", "data", "certs")

    def der(name):
        out = subprocess.run(["openssl", "x509", "-in", os.path.join(certs, name + ".pem"),
                              "-outform", "der"], check=True, capture_output=True).stdout
        return out

    def pem(name):
        with open(os.path.join(certs, name + ".pem"), "rb") as f:
            return f.read()

    def two(a, b):
        return struct.pack(">H", len(a)) + a + b

    write("certchain", "root-inter", two(der("root_a"), der("inter_a")))
    write("certchain", "inter-leaf-aia", two(der("inter_a"), der("leaf_a")))
    write("certchain", "cross", two(der("root_b"), der("cross_a")))
    write("certchain", "pathlen", two(der("root_p"), der("inter_p")))
    write("certchain", "expired", two(der("root_a"), der("expired_a")))
    write("certchain", "append-pem", two(der("root_a"), pem("root_b") + b"# note\n" + pem("root_p")))
    write("certchain", "append-der", two(der("root_a"), der("root_b") + der("root_p")))


# --- sshd_tcp: a start state, then TCP events (fuzz_sshd_tcp.c) -----------------------------------

def sshd_tcp():
    FRESH, KEYED, LOGGED_IN = 0, 1, 2
    conn = lambda ci, addr=None: bytes([0x00 | ci, ci if addr is None else addr])
    data = lambda ci, body, pieces=1: (bytes([0x10 | ci]) + struct.pack(">HB", len(body), pieces - 1)
                                       + body)
    fin = lambda ci: bytes([0x20 | ci])
    reset = lambda ci: bytes([0x30 | ci])
    ack = lambda ci, n=0xffff: bytes([0x40 | ci]) + struct.pack(">H", n)
    poll = lambda ci: bytes([0x50 | ci])
    later = lambda ms: bytes([0x60]) + struct.pack(">H", ms // 10)
    service = lambda n=1: bytes([0x70, n - 1])
    burst = lambda ci, n: bytes([0x80 | ci]) + struct.pack(">H", n)
    fail = lambda ci, call, count: bytes([0x90 | ci, call, count])
    close_later = lambda ci: bytes([0xa0 | ci, 1])
    shell = (chan_open() + chan_req(b"pty-req", ssh_str(b"xterm") + struct.pack(">IIII", 80, 24, 0, 0)
                                    + ssh_str(b"")) + chan_req(b"shell"))
    ed25519 = base64.b64decode("AAAAC3NzaC1lZDI1NTE5AAAAIFSZu/mT5O1ktlLiD/B0Vs9WHXwpiJ5qThRd6tCU21Jz")

    def userauth(blob, sig=None, alg=b"ssh-ed25519", user=b"julio"):
        body = (bytes([50]) + ssh_str(user) + ssh_str(b"ssh-connection") + ssh_str(b"publickey") +
                bytes([sig is not None]) + ssh_str(alg) + ssh_str(blob))
        if sig is not None:
            body += ssh_str(ssh_str(alg) + ssh_str(sig))
        return m(body)

    version = b"SSH-2.0-OpenSSH_9.9\r\n"
    write("sshd_tcp", "fresh-version",
          bytes([FRESH]) + conn(0) + service() + data(0, version) + service(4) + fin(0) + service())
    write("sshd_tcp", "fresh-garbage",
          bytes([FRESH]) + conn(0) + data(0, version + bytes(range(256)) * 4, 3) + service(8))
    # A fourth connection while three slots are taken: the busy reply, then it hangs up.
    write("sshd_tcp", "busy",
          bytes([FRESH]) + conn(0) + conn(1) + conn(2) + service() + conn(3, 0) + service() +
          ack(3) + data(3, version) + fin(3) + service(2))
    write("sshd_tcp", "refused-address", bytes([FRESH]) + conn(0, 3) + service())
    # 30 connections from one address end before logging in: the next one is refused.
    write("sshd_tcp", "penalty",
          bytes([FRESH]) + (conn(0) + service() + fin(0) + service(2)) * 30 + conn(0) + service())
    write("sshd_tcp", "reset-in-kex",
          bytes([FRESH]) + conn(0) + data(0, version) + service(2) + reset(0) + service(2))
    write("sshd_tcp", "grace-timeout",
          bytes([FRESH]) + conn(0) + data(0, version) + service() + later(31000) + service(2))
    # Keyed: user auth in the clear, past the key exchange.
    write("sshd_tcp", "keyed-userauth",
          bytes([KEYED]) + conn(0) + service() +
          data(0, m(bytes([5]) + ssh_str(b"ssh-userauth")) + userauth(ed25519) +
               userauth(ed25519, bytes(64)) + userauth(ed25519[:20]) +
               userauth(b"\x00\x00\x00\x07ssh-rsa", alg=b"ssh-rsa") +
               userauth(ed25519, bytes(64), user=b"x" * 64)) + service(4))
    write("sshd_tcp", "keyed-too-many",
          bytes([KEYED]) + conn(0) + service() +
          data(0, m(bytes([5]) + ssh_str(b"ssh-userauth")) +
               b"".join(userauth(bytes([i]) * 51) for i in range(8))) + service(4))
    # Logged in: a shell that echoes, then exits; SFTP.
    write("sshd_tcp", "login-shell",
          bytes([LOGGED_IN]) + conn(0) + service() + data(0, shell + chan_data(b"hello\r")) +
          service(3) + ack(0) + data(0, chan_data(b"exit\r")) + service(3) + ack(0) + fin(0) +
          service())
    write("sshd_tcp", "login-sftp",
          bytes([LOGGED_IN]) + conn(0) + service() +
          data(0, sftp_session(fx(16, 1, ssh_str(b".")), fx(17, 2, ssh_str(b"/up.txt")),
                               fx(3, 3, ssh_str(b"/up.txt") + struct.pack(">I", FXF_READ) + attrs()),
                               fx(5, 4, handle(0) + struct.pack(">QI", 0, 64)),
                               fx(4, 5, handle(0))), 2) + service(6) + ack(0) + fin(0) + service())
    # Output the client doesn't take: drained on FIN, or the write gives up (stall).
    write("sshd_tcp", "drain",
          bytes([LOGGED_IN]) + conn(0) + service() + data(0, shell) + service(2) + burst(0, 16000) +
          fin(0) + service(4) + later(1000) + service(2))
    write("sshd_tcp", "stall",
          bytes([LOGGED_IN]) + conn(0) + service() + data(0, shell) + service(2) +
          burst(0, 16000) + service(16) + burst(0, 16000) + later(600) + service(16))
    # Three logged in; one exits; a fourth connection reclaims the closing slot.
    write("sshd_tcp", "reclaim",
          bytes([LOGGED_IN]) + b"".join(conn(i) + service() + data(i, shell) for i in range(3)) +
          service(3) + data(0, chan_data(b"exit\r")) + service(2) + conn(3, 1) + service(3))
    # lwIP saying no: tcp_write, tcp_output and tcp_close fail; a close that frees later.
    write("sshd_tcp", "lwip-fails",
          bytes([LOGGED_IN]) + conn(0) + service() + data(0, shell) + service(2) + ack(0) +
          fail(0, 0, 2) + burst(0, 3000) + service(2) + poll(0) + service(2) + ack(0) +
          fail(0, 1, 2) + burst(0, 3000) + service(2) + ack(0) + close_later(0) +
          fail(0, 2, 1) + data(0, chan_data(b"exit\r")) + service(4) + poll(0) + service(2))
    # SFTP with the client's window nearly shut: the reply waits, and the session must wait
    # for the window adjust (recv) or the poll, not retry every pass; then the adjust comes.
    small = (chan_open(window=32) + chan_req(b"subsystem", ssh_str(b"sftp")) +
             chan_data(SFTP_INIT) + chan_data(fx(16, 1, ssh_str(b"."))) +
             chan_data(fx(17, 2, ssh_str(b"/up.txt"))))
    write("sshd_tcp", "sftp-shut-window",
          bytes([LOGGED_IN]) + conn(0) + service() + data(0, small) + service(16) + ack(0) +
          service(16))
    write("sshd_tcp", "sftp-window-reopens",
          bytes([LOGGED_IN]) + conn(0) + service() + data(0, small) + service(16) + ack(0) +
          service(4) + data(0, m(bytes([93]) + struct.pack(">II", 0, 65536))) + service(4) +
          ack(0) + service(2))       # no time passes: the adjust's recv wakes it, not the poll
    # SFTP replies that fill TCP's send buffer while the client ACKs nothing: the session
    # waits for the sent callback (WS_WANT_WRITE), then the ACKs let it finish.
    # The size decides whether tcp-full still finds the session that never rests when
    # sftp_stuck_sending() (server.c) always says no: check that after any change here.
    size = 7984
    p8 = lambda s: ssh_str(s.encode())
    big = [fx(3, 1, p8("/home/me/big") + struct.pack(">I", FXF_WRITE | FXF_CREAT | FXF_TRUNC) + attrs()),
           fx(6, 2, handle(0) + struct.pack(">Q", 0) + ssh_str(b"b" * size)), fx(4, 3, handle(0)),
           fx(3, 4, p8("/home/me/big") + struct.pack(">I", FXF_READ) + attrs())]
    big += [fx(5, 5 + i, handle(1) + struct.pack(">QI", 0, size)) for i in range(3)]
    full = bytes([LOGGED_IN]) + conn(0) + service() + data(0, sftp_session(*big, split=2048))
    # The same with an end the fuzzer found.
    write("sshd_tcp", "sftp-stuck-write-found2",
          full + service(16) + service(16) + bytes.fromhex("400f00010102027000930001037003"))
    write("sshd_tcp", "sftp-tcp-full",
          full + service(16) +
          service(16) + ack(0, 4000) + service(4) + ack(0) + service(4) + ack(0) + service(4))
    # The window adjust arrives with the requests, so it is already in TCP's input buffer when
    # the reply first finds the window shut (WS_WINDOW_FULL): it must be taken on the next pass,
    # with no time passing (no wait for the poll).
    write("sshd_tcp", "sftp-adjust-buffered",
          bytes([LOGGED_IN]) + conn(0) + service() +
          data(0, small) + data(0, m(bytes([93]) + struct.pack(">II", 0, 65536))) + service(8) +
          ack(0) + service(4))
    # The same, but the client never ACKs and keeps sending requests: they wait in TCP's input
    # (wolfSSH reads no more while a reply is stuck) and the session waits for the sent
    # callback, not retried every pass.
    more = b"".join(fx(17, 10 + i, ssh_str(b"/home/me/big")) for i in range(8))
    write("sshd_tcp", "sftp-stuck-write",
          bytes([LOGGED_IN]) + conn(0) + service() + data(0, sftp_session(*big, split=2048)) +
          service(16) + data(0, chan_data(more)) + service(16) + data(0, chan_data(more)) +
          service(16))
    write("sshd_tcp", "busy-write-fails",
          bytes([FRESH]) + conn(0) + conn(1) + conn(2) + service() + fail(3, 0, 1) + conn(3, 0) +
          service() + reset(0) + service(2))


def mail_pick():
    # fuzz_mail_pick's input: [n] then per entry [attrs bits: 0 \Trash, 1 \Noselect, 2
    # \NonExistent, ...][kind: a name from the target's list (0 "Trash", 1 "[Gmail]/Trash", 7
    # "Tra\0sh", 9 "Archive", 11 "INBOX"), or 16 then [len][bytes]], then [nwanted] and per name
    # [0xff: NULL, else any][kind...].
    write("mail_pick", "marked-trash", bytes([3, 0, 11, 1, 9, 0, 0]) + bytes([1, 0, 9]))
    write("mail_pick", "by-name", bytes([3, 0, 11, 0, 1, 0, 0]) + bytes([2, 0, 9, 0xff]))
    write("mail_pick", "noselect-trash", bytes([2, 3, 0, 0, 1]) + bytes([0]))
    write("mail_pick", "packed-raw", bytes([2, 0, 16, 3]) + b"Tra" + bytes([0, 16, 2]) + b"sh" +
          bytes([1, 0, 16, 5]) + b"Trash")


def mime_message():
    # fuzz_mime_message's input: [mode: < 0xC0 generated from the rest, else the rest is the
    # message][piece seed], then for a generated one the bytes its generator reads.
    write("mime_message", "generated-small", bytes([0, 7]) + bytes(range(1, 120)))
    write("mime_message", "generated-nested", bytes([1, 3]) + bytes([0, 0, 1, 2] * 40) +
          bytes(range(200, 256)) * 2)
    write("mime_message", "generated-names", bytes([2, 5]) + bytes([3, 0, 1, 3, 7, 9, 2, 4] * 30))
    raw = (b"From: =?utf-8?Q?J=C3=BCrgen?= <j@example.com>\r\n"
           b"Subject: =?utf-8?B?4oI=?= =?utf-8?B?rA==?=\r\n"
           b"MIME-Version: 1.0\r\n"
           b"Content-Type: multipart/mixed; boundary=\"b\"\r\n\r\n"
           b"preamble\r\n--b\r\n"
           b"Content-Type: multipart/alternative; boundary=b1\r\n\r\n"
           b"--b1\r\nContent-Type: text/plain; charset=iso-8859-1\r\n"
           b"Content-Transfer-Encoding: quoted-printable\r\n\r\nt=E9st=\r\n line\r\n"
           b"--b1\r\nContent-Type: text/html; charset=utf-8\r\n\r\n"
           b"<p>caf\xc3\xa9 <a href=\"http://e.x/\">l</a><script>x</script>\r\n"
           b"--b1--\r\n"
           b"--b \t\r\n"
           b"Content-Type: message/rfc822\r\n\r\n"
           b"Subject: inner\r\nContent-Type: text/plain\r\n\r\nhello\x1b[31m\r\n"
           b"--b\r\n"
           b"Content-Type: application/octet-stream\r\n"
           b"Content-Disposition: attachment; filename*1*=%AC.txt; filename*0*=utf-8''e%E2%82\r\n"
           b"Content-Transfer-Encoding: base64\r\n\r\naGVsbG8g!d29y\r\nbGQ=junk\r\n"
           b"--b--\r\nepilogue\r\n")
    write("mime_message", "raw-nested", bytes([0xff, 3]) + raw)
    write("mime_message", "raw-no-close", bytes([0xff, 1]) + raw[:raw.index(b"--b--")])


def mime_roundtrip():
    # fuzz_mime_roundtrip's input: [col % 59][piece seed][text...]: 4b's encoders, then 3a's
    # decoders, must give the text back.
    write("mime_roundtrip", "mixed", bytes([9, 3]) +
          "caf\u00e9 \u20ac line\nsecond = line  \nthird".encode())
    write("mime_roundtrip", "name", bytes([0, 1]) + "J\u00fcrgen M\u00fcller".encode())


def lua_la():
    # fuzz_lua_la's input: [mode][ticks before a stop], then operations: [what][slot] and what
    # step() reads for each. Slots are 0 to 7; integer() gives 1 for 0 and 5 for 4.
    def vector(slot, how, n):                       # how: 0, 1 in order, 2 from the end, 3 floats
        return bytes([how << 4, slot, n]) + bytes(range(4, 4 + 2 * n, 2))

    def matrix(slot, how):                          # 5 by 5; how: as vector()
        cells = bytes((i * i * 37 + i * 11 + 5) % 240 for i in range(25))
        return bytes([how << 4 | 1, slot | 4 << 3, 1]) + cells

    def call(name, slot, args):                     # the result goes to the slot
        names = ("lu", "solve", "sub", "comb", "gather", "gdot", "mv", "getcol", "setcol",
                 "floats")
        return bytes([9, slot, names.index(name)]) + bytes(args) + b"\0"

    # A 'v' argument is a slot, an 'i' [type][value], a 'c' the same.
    one, five, c = [0, 0], [0, 4], [0, 107]
    for how, name in ((0, "tables"), (2, "hash"), (1, "pushed"), (3, "floats")):
        write("lua_la", "lu-solve-" + name, bytes([0, 0]) + matrix(0, how) + vector(1, 0, 5) +
              call("lu", 2, [0, *five, 3, 5]) + call("solve", 7, [0, *five, 2, 1]))
    # Slot 4 starts as row numbers (set_up()), which gather and gdot need.
    v = vector(0, 0, 5) + vector(1, 3, 5) + vector(2, 2, 8) + vector(3, 1, 5)
    write("lua_la", "vectors", bytes([1, 0]) + v +
          call("sub", 7, [0, *one, *five, *c, 1, 2, *c, 2]) +
          call("comb", 7, [1, *one, *five, *c, 1, 2, *c, 1]) +
          call("gather", 7, [0, *c, 1, 2, 4, *five]) +
          call("gdot", 7, [*c, 1, 2, 4, *five, 0, 1, 1]))
    write("lua_la", "columns", bytes([1, 0]) + v + matrix(4, 0) +
          call("mv", 7, [0, 4, 1, *one, *five, *five, 2, 3, 2]) +
          call("getcol", 7, [0, 4, *one, *one, *five]) +
          call("setcol", 7, [4, *one, 1, *one, *five]) +
          call("floats", 5, [0, 0xef, 4]))
    # Slots 1 and 3 start as a floats vector and a matrix of floats rows.
    write("lua_la", "mv-floats", bytes([0, 0]) + vector(7, 3, 8) +
          call("mv", 6, [7, 3, 1, *one, *five, *five, 0]))


def lua_bridge():
    # fuzz_lua_bridge's input: how the script starts, then steps: [what] and what step() and the
    # fake core 1 (tests/lua_service) read for each. A length up to 4 is itself, 6 a whole payload.
    with open(os.path.join(HERE, "../../src/script/script_bridge.h")) as f:
        src = re.sub(r"//.*", "", f.read())
    types = re.findall(r"\bLR_(\w+)", src[src.index("typedef enum"):src.index("} script_req_type_t")])
    paths = {"/f.lua": 0, "/d": 1, "/d/a": 2, "/new": 3}

    def req(type_, path="/f.lua", off=0, size=0, arg=0, data=b"\6", run=0):
        return bytes([5, types.index(type_), paths[path], off, size, arg, 0, run]) + data

    def raw(b):                                     # a payload of these bytes
        return bytes([200 + len(b)]) + b

    def call(n, *args, data=b""):                   # LR_FILES: a call (openfiles_abi.h) on open files
        def word_(v):
            return b"\x60" + struct.pack("<I", v)
        return (bytes([5, types.index("FILES"), 0, 0]) + word_(len(data)) + bytes([0, 0, 0]) + raw(data) +
                bytes([n]) + b"".join(map(word_, (args + (0,) * 4)[:4])))

    def screen(op, **k):
        return req("SCREEN", off=op, **k)

    def out(n):                                     # 16 * n bytes of output
        return bytes([10, n])

    def jump(n):                                    # the request's number
        return bytes([11]) + struct.pack("<I", n)

    def head(n):                                    # the output's index
        return bytes([131]) + struct.pack("<I", n)

    def key(k):
        return bytes([20, k])

    def http_step(n):
        return bytes([21, n])

    poll, shell, line_done, end, cut, ctrl_c, tab = (bytes([n]) for n in (0, 3, 14, 15, 16, 17, 19))
    both, http_ask, size = poll + shell, bytes([9, 0, 4]), bytes([20, 0x80 | 24, 79])
    nobody, eof, line, long_line = (bytes([18, n]) for n in (0, 1, 2, 6))
    no_room, late, other_card, lua_stop, gone = (bytes([22, n]) for n in (0, 120, 130, 160, 195))
    text, code, prompt, background, schedule, user, piped = (
        bytes([n]) for n in (0, 1, 2, 3, 5, 0x0b, 0x43))
    word, opened = raw(b"hello"), code + shell + screen(1) + shell * 2 + size + shell * 2
    draw = raw(b"\3\1\0\2\0" b"\0\0\6\0\0\1\1hey" b"\1\0\3\0two")
    for name, data in {
        "screen": opened + screen(2, size=6, data=draw) + shell * 2 + key(97) + screen(3, arg=9) +
                  shell * 2 + out(3) + shell + size + screen(3, arg=1) + shell * 2 + screen(4) +
                  shell * 3 + end + shell,
        "screen-ctrl-c": opened + screen(3, arg=9) + shell + ctrl_c + shell * 2,
        "screen-ends-open": opened + end + shell * 2,
        "http": code + http_step(2) + http_ask + both * 2 + (req("HTTP_READ") + both) * 3 +
                http_step(31) + req("HTTP_READ") + both + end + both,
        "http-ends-open": code + http_step(2) + http_ask + both + req("HTTP_READ") + both + end + both,
        "http-cut-unanswered": code + http_step(0) + http_ask + both + cut + both,
        "http-shell-gone": code + http_step(2) + http_ask + both + gone + both,
        "files": code + b"".join(r + both for r in (
            req("READ", size=6, run=1), req("READ", off=6, size=6), req("WRITE", "/new", 0, 4, data=word),
            req("WRITE", "/new", 1, 4, data=word), req("STAT", "/new"), req("LIST", "/d"),
            req("DIR_CLOSE", "/d"), req("RENAME", "/new", data=b"\2"), req("SAME", "/d/a", data=b"\2"),
            req("REMOVE", "/d/a"), req("REMOVE", "/new"))) + end + both,
        "open-files": code + b"".join(r + both for r in (
            call(1, 0o102, 0o644, data=b"/new"), call(4, 3, data=b"abc"), call(5, 3, 0), call(3, 3, 9),
            call(1, 0, data=b"/f.lua"), call(5, 3, 2, 4000), call(4, 3, data=b"z"), req("REMOVE", "/new"),
            call(7, 40, data=b"/new"), call(6, 3, 40), call(20, data=b"/d"), call(21, 0, 4096), call(2, 3),
            call(10, 4, data=b"/new/two"), call(9, data=b"/two"), call(2, 9), call(23))) + end + both * 6,
        "open-files-left": code + call(1, 0o102, 0o644, data=b"/new") + both + call(4, 3, data=b"abc") + both +
                           call(1, 0, data=b"/f.lua") + both + call(20, data=b"/d") + both + end + both * 6,
        "open-files-cut": background + call(1, 0o102, 0o644, data=b"/new") + poll + call(4, 3, data=b"abc") +
                          poll + cut + poll * 6,
        "open-files-gone": code + call(1, 0o102, 0o644, data=b"/new") + both + gone + call(4, 3, data=b"a") +
                           both + end + poll * 6,
        "files-end-held": code + req("READ", size=6) + both + end + both,
        "files-cut-held": background + req("LIST", "/d") + poll + cut + poll,
        "files-shell-gone": code + req("WRITE", "/new", 0, 4, data=word) + both + gone +
                            req("WRITE", "/new", 1, 4, data=word) + both + end,
        "card-changed": code + req("READ", size=6) + both + other_card + req("READ", off=6, size=6) +
                        both + req("WRITE", "/new", 1, 4, data=word) + both + end + both,
        "hash": code + b"".join(req("HASH", off=n, size=4, arg=1, data=word) + both
                                for n in range(5)) + end + both,
        "number-again": code + req("RANDOM", off=4) + both + (jump(1) + both) * 2 +
                        jump(0x80000000) + both + end + both,
        "output-index": code + out(40) + shell + head(0xffffffff) + both + head(0) + both + end + both,
        "prompt": prompt + line + both + line_done + shell + long_line + shell + line_done + shell +
                  tab + b"\1\0\0\0\2" + line + shell + line_done + shell + nobody + shell + eof + both,
        "prompt-stopped": prompt + line + shell + lua_stop + poll + line_done + end + poll,
        "input": code + shell + req("INPUT") + both + line + both + req("INPUT") + both + nobody +
                 both + end + both,
        "input-stopped": code + shell + req("INPUT") + both + lua_stop + poll + end + poll,
        "stdin": piped + shell + (req("STDIN", off=4) + both * 2) * 4 + end + both,
        "schedule": schedule + req("LOG", data=word) + poll + out(9) + poll + req("INFO") + poll +
                    b"".join(req(t) + poll * 2 for t in ("RESOLVE", "SCAN", "PING")) +
                    req("REBOOT") + poll,
        "user-schedule": user + req("REBOOT") + poll + req("INFO", off=2) + poll + out(9) + end + poll,
        "wall-time": text + req("WALL", data=word) + both + req("TIME") + both +
                     (req("TIMESYNC") + both) * 2 + end + both,
        "stop-output-stalled": code + shell + out(120) + no_room + lua_stop + end + late + poll * 2 +
                               shell,
        "changed-underneath": code + bytes([13, 1]) + (req("LIST", "/d") + both) * 3 + end + both,
    }.items():
        write("lua_bridge", name, data)

# --- taskscreen: [how], then steps: [what] and what act() of fuzz_taskscreen.c reads for it ------

def taskscreen():
    def draw(flags, *rows, row=0, column=0):
        out = bytes([0, flags]) + struct.pack("<HH", row, column) + bytes([len(rows)])
        for r, times, text in rows:
            out += bytes([r, len(text), times - 1]) + text
        return out
    # A step in which nothing happens first: SOS asks for the size there.
    size = lambda rows, cols: bytes([12, 1, 8]) + struct.pack("<HH", rows, cols)
    keys = lambda text: bytes([5, len(text)]) + text
    ask = bytes([4, 0, 64])
    end = bytes([12, 0, 1])
    bold = b"\x00\x01\x00"
    seeds = {
        "draw": size(24, 80) + draw(3, (0, 1, bold + b"title"), (1, 30, "\u4e00\u0301 \U0001f600".encode()), row=1, column=2) + ask + end,
        "controls": size(10, 20) + draw(1, (0, 1, b"\x1b[2J\x9b\xc2\x9b\x07\r\n\t\x7f"), (9, 1, "\u202e\u200b".encode() + b"\xff\xe4\xb8")) + end,
        "attributes": size(24, 80) + draw(1, (0, 32, b"\x00\xff\xffa\x00\x00\x00b"), (23, 1, b"\x00\x10")) + end,
        "crowded": size(24, 300) + draw(1, *((r, 32, b"\x00\x8f\x08a\x00\x8f\x07b" * 8) for r in range(3))) * 2 + end,
        "keys": size(24, 80) + keys("a\u00e9\u4e00\U0001f600\x03\x0c".encode()) + bytes([7, 3]) + ask + bytes([6, 255, 97]) + ask * 3 + end,
        "resized": size(50, 300) + draw(1, (49, 32, b"wide ")) + size(5, 20) + ask + size(999, 999) + draw(1, (4, 32, b"x")) + end,
        "changing": size(24, 80) + bytes([11, 7]) + draw(1, *((r, 20, b"row") for r in range(7))) * 2 + end,
        "killed": size(24, 80) + draw(1, (0, 1, b"x")) + bytes([12, 0, 0]) + ask,
    }
    for name, steps in seeds.items():
        for how in (0, 1, 7, 8):
            write("taskscreen", f"{name}-{how}", bytes([how]) + (steps if how != 7 else steps.replace(ask, ask + b"\xff")))


# --- python: [mode][when], then a script; see fuzz_python.c -------------------------------------

def python():
    scripts = {
        "numbers": """
x = 2 ** 70 // 3 - 5 % 3
print(x, -x >> 9, x & 0xffff, ~7, 1e3 / 7, round(2.5), divmod(-7, 2), pow(3, 200, 1001))
print(int('ff', 16), float('1e-3'), hex(255), (300).to_bytes(2, 'big'), int.from_bytes(b'ab', 'little'))
""",
        "strings": """
s = 'one,two;' * 3
print(s.split(',', 2), s.replace('o', '00'), s.find('two'), s[2:-3], 'a' in s)
print('%5d|%-4s|%.2f' % (7, 'x', 1.5), '{0:>8}|{a!r:^9}|{0:#x}'.format(42, a='b'), f'{len(s):05d}')
print(b'ab'.decode(), 'caf\u00e9'.encode(), ' x '.strip())
""",
        "containers": """
a = [3, 1, 2]
a.sort(key=lambda v: -v)
a.extend(range(4)); a.insert(1, 'z'); a[1:3] = [9, 9, 9]; del a[0]
d = {k: v for k, v in zip('abc', a)}
d.update(e=5); d.setdefault('f', []).append(1)
t = {1, 2, 3} & {2, 3, 4} | frozenset([7])
print(a, sorted(d.items()), t ^ {1}, (1, 2) + (3,) < (1, 3), a.pop(), d.pop('a'))
""",
        "classes": """
class A:
    n = 0
    def __init__(self, v): self.v = v; A.n += 1
    def __eq__(self, o): return self.v == o.v
    def __lt__(self, o): return self.v < o.v
    def __hash__(self): return hash(self.v)
    def __getitem__(self, i): return self.v * i
    def __len__(self): return 3
    @property
    def w(self): return self.v + 1
    @staticmethod
    def s(x): return x
class B(A, object):
    def __init__(self, v): super().__init__(v)
    def __call__(self, *a, **k): return a, k
    def __repr__(self): return 'B(%r)' % self.v
b = B(2)
print(b, b == B(2), b < A(3), {b: 1}[B(2)], b[4], len(b), b.w, b(1, *[2], x=3), A.s(5), isinstance(b, A))
""",
        "flow": """
def g(n):
    try:
        for i in range(n):
            got = yield i
            if got: return got
    finally:
        print('end')
it = g(5)
print(next(it), it.send(None), list(g(3)))
def h(): return (yield from g(2))
class C:
    def __enter__(self): return self
    def __exit__(self, *e): return True
with C() as c:
    raise ValueError('x', 1)
try:
    try: 1 / 0
    except ZeroDivisionError as e: raise KeyError(e) from e
except (KeyError, OSError) as e: print(repr(e), list(h()))
else: print('no')
i = 0
while True:
    i += 1
    if i < 5: continue
    break
""",
        "scopes": """
x = 1
def f(a, b=2, *c, d, e=5, **k):
    global x
    n = 0
    def inner():
        nonlocal n
        n += a
        return n
    x = inner() + inner()
    return [a, b, c, d, e, k, (lambda q=x: q)()]
print(f(1, d=4), f(1, 2, 3, *[4], d=5, **{'z': 6}), x)
exec('y = x + 1')
print(eval('y * 2'), (z := 3) + z)
""",
        "json-re": """
import json, re
d = json.loads('{"a": [1, 2.5, null, true, "\\u0041"], "b": {}}')
print(json.dumps(d), json.dumps([1, (2, None)]))
m = re.match(r'(\\w+)@(\\w+)(\\.[a-z]+)*?', 'me@host.org')
print(m.group(1), m.group(2), re.sub('[a-c]', lambda m: m.group(0) * 2, 'xaybz'), re.compile('[, ]+').split('a, b c'))
""",
        "bytes": """
import struct, array, binascii, io
b = bytearray(struct.pack('<hIb', -2, 70000, 5))
struct.pack_into('>H', b, 1, 513)
print(struct.unpack('<hIb', b), struct.calcsize('2s3i'), binascii.hexlify(b), binascii.a2b_base64('aGk='))
a = array.array('H', [1, 2, 3]); a.append(4); a.extend([5]); a[1:2] = array.array('H', [8, 9])
s = io.BytesIO(b'abc'); s.seek(1); s.write(b'ZZZ'); print(a, s.getvalue(), b[2:4], b + b'x')
t = io.StringIO('x;y'); print(t.read(1)); t.write('z'); print(t.getvalue())
""",
        "library": """
import heapq, math, random, sys, gc, errno
from collections import deque, namedtuple, OrderedDict
h = []
for v in (5, 1, 4): heapq.heappush(h, v)
print(heapq.heappop(h), math.sqrt(2), math.floor(-1.5), errno.ENOENT)
q = deque((1, 2, 3), 3); q.append(4); q.popleft()
P = namedtuple('P', 'x y')
print(list(q), P(1, 2).y, P(3, 4), OrderedDict([('b', 1), ('a', 2)]), sum(map(abs, filter(None, [-1, 0, 2]))))
random.seed(1); random.randrange(10); gc.collect()
sys.exit(3)
""",
    }
    for i, (name, text) in enumerate(scripts.items()):
        write("python", name, bytes([3, 0]) + text.lstrip().encode())
        # The same with a small heap, a collection at almost every allocation, and stopped on the way.
        if name in ("classes", "flow", "containers"):
            write("python", name + "-stress", bytes([1 | 4 | (8 << i % 2), 20 + i]) + text.lstrip().encode())

    # The other form, a program made of bytes: any bytes are one.
    for n in (1, 3, 4, 5, 6, 7, 8, 10):
        r = random.Random(n)
        write("python", "program-%d" % n, bytes([35, 0]) + bytes(r.randrange(256) for _ in range(160)))


# --- sshc: what a server sends the SSH client in the clear (fuzz_sshc.c); its recorded sessions,
# seed-ready-*, are made by `test_sshc --record` and `test_sshc_openssh --record` ---------------

def sshc():
    service = m(b"\x06" + ssh_str(b"ssh-userauth"))

    def refused(ways):
        return m(b"\x33" + ssh_str(ways) + b"\0")

    success = m(b"\x34")
    opened = m(b"\x5b" + struct.pack(">IIII", 0, 0, 0x10000, 0x8000))
    ok = m(b"\x63" + struct.pack(">I", 0))

    def data(b, err=False):
        return m((b"\x5f" if err else b"\x5e") + struct.pack(">I", 0) +
                 (struct.pack(">I", 1) if err else b"") + ssh_str(b))

    status = m(b"\x62" + struct.pack(">I", 0) + ssh_str(b"exit-status") + b"\0" +
               struct.pack(">I", 3))
    end = status + m(b"\x60" + struct.pack(">I", 0)) + m(b"\x61" + struct.pack(">I", 0))
    write("sshc", "password", bytes([1]) + service + refused(b"publickey,password") + success +
          opened + ok + data(b"hello") + data(b"oops", True) + end)
    write("sshc", "key", bytes([1 | 8]) + service + refused(b"publickey") + success + opened + ok +
          data(b"hello") + end)
    write("sshc", "three", bytes([1 | 4]) + service + refused(b"password") * 4)
    write("sshc", "banner", bytes([1 | 16]) + service +
          m(b"\x35" + ssh_str(b"Welcome\r\n") + ssh_str(b"")) + refused(b"password") + success)
    write("sshc", "refused", bytes([1]) + service + refused(b"keyboard-interactive"))
    write("sshc", "session", bytes([2]) + data(b"x" * 900) + data(b"y" * 300, True) +
          m(b"\x5d" + struct.pack(">II", 0, 5000)) + end)
    write("sshc", "no-close", bytes([2 | 4 | 16]) + data(b"x") + m(b"\x60" + struct.pack(">I", 0)))
    write("sshc", "disconnect", bytes([2]) +
          m(b"\x01" + struct.pack(">I", 2) + ssh_str(b"bye") + ssh_str(b"")))
    write("sshc", "web", bytes([0]) + b"HTTP/1.1 400 Bad Request\r\n\r\n")


def sshc_known():
    b64 = "AAAAC3NzaC1lZDI1NTE5AAAAIEFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFB"
    line = "nas.example.org ssh-ed25519 " + b64
    for name, text in (("match", "# mine\n" + line + " a comment\n"),
                       ("list", "10.0.0.1,NAS.example.org ssh-ed25519 " + b64),
                       ("other", line.replace("QUFB\0", "QUFC").replace("IEFB", "IEFC") + "\n"),
                       ("revoked", "@revoked * ssh-ed25519 " + b64 + "\n" + line + "\n"),
                       ("hashed", "|1|aaaa=|bbbb= ssh-ed25519 " + b64 + "\r\n"),
                       ("cut", line[:60] + "\n" + "x" * 1100 + "\n" + line)):
        write("sshc_known", name, bytes([0, 6]) + text.encode())
    sealed = base64.b64encode(bytes(60)).decode()
    write("sshc_known", "key", bytes([1]) + (
        "SOS sealed SSH key 1\npublic ssh-ed25519 " + b64 + " alice@sos\nsealed " + sealed +
        "\n").encode())
    write("sshc_known", "target", bytes([2]) + b"alice@nas.example.org:file")
    write("sshc_known", "port", bytes([2]) + b"65535")


# --- sshc_term: an interactive session's terminal (fuzz_sshc_term.c): [piece], then the bytes ------

def sshc_term():
    for name, text in (("shell", b"\x1b[?2004h\x1b[01;32mjulia@nas\x1b[00m:~$ ls\r\n\x1b[?2004l"),
                       ("vi", b"\x1b[?1049h\x1b[?1h\x1b=\x1b[1;24r\x1b[?12;25h\x1b[H\x1b[2J~\r\n\x1b(0lqk\x1b(B"),
                       ("dropped", b"\x1b]0;title\x07a\x1bP1$r\x1b\\b\x1b[6n\x1b[>c\x1b[?1000;1006h"),
                       ("text", "gr\u00fc\u00df \u6f22 \U0001f600 \u202e\u009b".encode() + b"\x9b1m"),
                       ("typed", b"~?\r~~\x1b[24;80R\r~."),
                       ("size", b"\x1b[?1049h\x1b[?7l\x1b[999;999H\x1b[6n")):
        write("sshc_term", name, bytes([2]) + text)


# --- sftpc: a server's SFTP answers (fuzz_sftpc.c): [operation][piece], then the packets ----------

def sftpc():
    def p(type_, id_, body=b""):
        return ssh_str(bytes([type_]) + struct.pack(">I", id_) + body)

    def status(id_, code):
        return p(101, id_, struct.pack(">I", code) + ssh_str(b"Failure") + ssh_str(b"en"))

    handle = p(102, 0, ssh_str(b"h\0\0\1"))
    attrs = struct.pack(">IQIIIII", 15, 5, 1000, 1000, 0o100644, 1700000000, 1700000000)
    entry = ssh_str(b"file") + ssh_str(b"-rw-r--r--    1 u g 5 Nov 14 2023 file") + attrs
    rest = b"".join(status(i, 1) for i in range(2, 6))
    write("sftpc", "get", bytes([0, 255]) + handle + p(103, 1, ssh_str(b"d" * 4096)) + rest +
          status(6, 0))
    write("sftpc", "get-short", bytes([0, 6]) + handle + p(103, 1, ssh_str(b"d" * 600)) +
          b"".join(p(103, i, ssh_str(b"e" * 4096)) for i in range(2, 5)) +
          b"".join(status(i, 1) for i in range(5, 9)) + status(9, 0))
    write("sftpc", "list", bytes([1, 40]) + handle + p(104, 1, struct.pack(">I", 2) + entry * 2) +
          status(2, 1) + status(3, 0))
    write("sftpc", "put", bytes([2, 255]) + handle + b"".join(status(i, 0) for i in range(1, 18)))
    write("sftpc", "stat", bytes([3, 255]) + p(105, 0, attrs) +
          p(104, 1, struct.pack(">I", 1) + ssh_str(b"/home/a") + ssh_str(b"") + bytes(4)) +
          status(2, 4))
    write("sftpc", "whole", bytes([6, 255, 0, 0xc3, 0x50]) + bytes([255, 3, 0, 40, 255, 255, 1]))
    write("sftpc", "whole-small", bytes([7, 2, 0, 0, 9, 0, 0, 0]))
    write("sftpc", "refused", bytes([0, 255]) + status(0, 3))


for f in (http, nts_ke, nts_ntp, certbundle, setrec, settab, ping, terminal, words, globexp, complete, shell, tzrule,
          sums, gz, tar, unzip, sftp_fs, sshd_auth, sftp, certchain, path, sshd_tcp,
          mail_pick, mime_message, mime_roundtrip, lua_la, lua_bridge, taskscreen, python,
          sshc, sshc_known, sftpc, sshc_term):
    f()
