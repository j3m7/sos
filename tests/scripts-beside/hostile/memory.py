# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# memory.py: memory.lua in Python: takes memory until there is none, in small pieces and in the largest, three times. Says "held".

import gc
import sys


def small():
    kept = []
    while True:
        kept.append(bytearray(100))


def large():
    kept = bytearray(16)
    while True:
        kept = kept + kept


for _ in range(3):
    for way in (small, large):
        try:
            way()
        except MemoryError:
            gc.collect()
            continue
        print("got through")
        sys.exit(1)
print("held")
