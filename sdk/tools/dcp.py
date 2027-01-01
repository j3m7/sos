# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""A model of the RP2350's double-precision coprocessor for run.py, which sets it to work when DCP is set: the instructions that our
compiler's library and libc/sqrt.S use, in the order they use them (RP2350 datasheet, 3.6.2). It takes subnormal numbers for zero and gives
zero for them, as the chip does. Its tables for 1/Y and 1/sqrt(X) aren't written down there: these are an RP2350 A2's, read out, and
an A4 has the same.
tests/libc/sqrt.c on a board says what the chip does."""
import math
import struct

SIGN, INF, NAN = 1 << 63, 0x7FF << 52, 0xFFF8 << 48


def exponent(v):
    return v >> 52 & 0x7FF


def flush(v):
    return v if exponent(v) else v & SIGN


def number(v):
    return struct.unpack("<d", struct.pack("<Q", v))[0]


def bits(d):
    return struct.unpack("<Q", struct.pack("<d", d))[0]


def rounded(sign, exp, m, one):
    """m, where 2^one is 1, times 2^(exp - 1023), to nearest and ties to even."""
    n = m.bit_length() - 53
    rest, half = m & (1 << n) - 1, 1 << n - 1
    m >>= n
    m += rest > half or (rest == half and m & 1)
    exp += n + 52 - one
    if m >> 53:
        m, exp = m >> 1, exp + 1
    return sign | (0 if exp < 1 else INF if exp > 2046 else exp << 52 | m & (1 << 52) - 1)


class Coprocessor:
    def __init__(self):
        self.x = self.y = self.out = self.used = 0
        self.xm = self.ym = 0

    @staticmethod
    def mantissa(v):
        return 1 << 62 | (v & (1 << 52) - 1) << 10 if exponent(v) else 0

    def run(self, h1, h2, get, put):
        """One instruction; False if it isn't one of those."""
        rt, rt2, op, crm = h2 >> 12, h1 & 15, h2 >> 4 & 15, h2 & 15
        if h2 >> 8 & 15 != 4:
            return False
        self.used += 1
        kind = h1 & 0xFFF0
        if kind == 0xEC40:                                      # mcrr
            v = get(rt) | get(rt2) << 32
            if (op, crm) == (1, 0):
                self.x, self.xm = flush(v), self.mantissa(v)
            elif (op, crm) == (1, 1):
                self.y, self.ym = flush(v), self.mantissa(v)
            elif (op, crm) == (2, 0):
                self.low = v != 0
            elif (op, crm) == (3, 0):
                self.out = self.product(v | self.low)
            elif (op, crm) == (4, 0):
                self.out = self.quotient(v)
            elif (op, crm) == (5, 0):
                self.out = self.root(v)
            else:
                return False
        elif h1 & 0xFF00 == 0xEE00:                             # cdp
            what = (h1 >> 4 & 15, crm, h2 >> 5 & 7)
            if what == (1, 1, 0):
                self.out = flush(bits(number(self.x) + number(self.y)))
            elif what == (1, 1, 1):
                self.out = flush(bits(number(self.x) - number(self.y)))
            elif what == (2, 1, 0):                             # half the exponent
                self.xm <<= ~exponent(self.x) & 1
            elif what not in ((0, 1, 0), (8, 0, 1)):            # compare; round
                return False
        elif kind in (0xEC50, 0xFC50):                          # mrrc, mrrc2
            if crm in (4, 5):
                v = (self.ym if crm == 5 else self.xm) >> op
            elif (op, crm) == (2, 1):
                h = self.ym >> 31
                v = h << 32 | int(256 / (1 + ((h >> 24 & 127) + 0.5) / 128) + 0.5) << 23
            elif (op, crm) == (4, 1):
                h = self.xm >> 32
                v = h << 32 | int(512 / math.sqrt(2 + ((h >> 24 & 127) + 0.5) / 64 if h >> 31 else 1 + ((h >> 24 & 63) + 0.5) / 64) + 0.5) << 22
            elif crm == 0 and op in (1, 3, 5, 7, 9):
                v = self.out
            else:
                return False
            put(rt, v & 0xFFFFFFFF)
            put(rt2, v >> 32)
        else:
            return False
        return True

    def ends(self, *of):                                        # one of the numbers is zero, infinity or NaN
        return any(exponent(v) in (0, 0x7FF) for v in of)

    def product(self, high):
        if self.ends(self.x, self.y):
            return flush(bits(number(self.x) * number(self.y)))
        return rounded((self.x ^ self.y) & SIGN, exponent(self.x) + exponent(self.y) - 1023, high, 60)

    def quotient(self, q):
        sign, x, y = (self.x ^ self.y) & SIGN, self.x & ~SIGN, self.y & ~SIGN
        if self.ends(x, y):
            if x > INF or y > INF or (x == y and x in (0, INF)):
                return NAN
            return sign | (INF if x == INF or y == 0 else 0)
        return rounded(sign, exponent(x) - exponent(y) + 1023, q, 57)

    def root(self, r):
        if self.ends(self.x) or self.x & SIGN:
            return self.x if self.x in (0, SIGN, INF) else NAN
        return rounded(0, (exponent(self.x) - 1023 >> 1) + 1023, r, 60)
