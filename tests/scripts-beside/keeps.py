# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# keeps.py [<seconds> [<spoil>]]: keeps.lua's checks in Python, for a test build that has it, with the same last line and the
# same words for <spoil>. It says there what each one is.

import sys
import time

try:
    import sos
except ImportError:                     # on a PC
    sos = None

seconds = int(sys.argv[1]) if len(sys.argv) > 1 else 5
spoil = sys.argv[2] if len(sys.argv) > 2 else ""
WORDS, MASK = 2048, (1 << 64) - 1
WHOLE, DOUBLE = 0x94AD4DF33603882D, 3.875431079500685
ABC = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"


def now():
    return time.ticks_ms() if hasattr(time, "ticks_ms") else int(time.monotonic() * 1000)


def whole(x):
    for i in range(1, 401):
        x = ((x ^ i) * 0x5851F42D4C957F2D + 0x14057B7EF767814F) & MASK
        x ^= x >> 31
    return x


def double(x):
    total = 0.0
    for i in range(1, 401):
        x = 3.9 * x * (1.0 - x)
        total += x / (i + 0.25)
    return total


def file():
    with open(sys.argv[0], "rb") as f:
        return f.read()


def say(how, wrong):
    print("%s: %d rounds, %d wrong, longest gap %d ms, core 0 %d ms" % (how, rounds, wrong, gap, asked))


def look():
    global gap, last
    t = now()
    gap, last = max(gap, t - last), t


def looks_only(ms):                         # so long that others have turns in it
    global last
    last = now()
    till = last + ms
    while last < till:
        look()


def from_core0(fn, *args):
    global asked, last
    last = now()
    got = fn(*args)
    t = now()
    asked, last = max(asked, t - last), t
    return got


def lost(what):
    say("LOST " + what, 1)
    sys.exit(1)


words = [i * 2654435761 ^ 1 for i in range(WORDS)]
own = file()
rounds = gap = asked = 0
began = last = now()
while now() - began < seconds * 1000:
    rounds += 1
    bad = spoil if rounds == 5 else ""
    if bad == "memory":
        words[WORDS // 2] = 0
    for i in range(WORDS):
        if words[i] != i * 2654435761 ^ rounds:
            lost("memory")
        words[i] = i * 2654435761 ^ (rounds + 1)
    if whole(2 if bad == "whole" else 1) != WHOLE:
        lost("whole numbers")
    if double(0.30000000000000004 if bad == "double" else 0.3) != DOUBLE:
        lost("doubles")
    if from_core0(file) != (b"" if bad == "file" else own):
        lost("the file")
    if sos and from_core0(sos.hash, "sha256", "abd" if bad == "hash" else "abc") != ABC:
        lost("a hash")
    looks_only(30)
    if bad == "turn":
        till = now() + 350
        while now() < till:
            pass
        look()
    a, b, c = rounds * 0.1, rounds * 7, "r" + str(rounds)
    ms = rounds % 4
    last = now()
    time.sleep(ms / 1000)
    last += ms                          # what it was late counts
    look()
    if bad == "wait":
        b += 1
    if a != rounds * 0.1 or b != rounds * 7 or c != "r" + str(rounds):
        lost("values over a wait")
say("kept", 0)
