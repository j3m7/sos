# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# nests.py: too deep, in Python, through the C code of sorted(), and in the compiler. Each is an error that it can catch, and it then says "held".

import sys


def deep(n):
    return 1 + deep(n + 1)


def inside(n):
    return sorted([n, n + 1], key=lambda x: inside(x)[0])


def nested():
    exec("x = " + "[" * 3000 + "]" * 3000)          # round ones are dropped as they are read


for way in (deep, inside, lambda _: nested()):
    try:
        way(1)
    except (RuntimeError, MemoryError, SyntaxError):
        continue
    print("got through")
    sys.exit(1)
print("held")
