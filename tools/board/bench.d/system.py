# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""System at rest: heap, load and the main loop's pass once idle; heap and stack at the end.

The background health checks' first runs end 120 s after boot (boardio.HEALTH_FIRST_RUN_S), and
`load` shows the last whole minute: the idle figures are read once the board has been up 200 s,
so that minute began after them."""

import os
import re
import time

import benchlib

GROUP = "system"
ORDER = 20
NEEDS_CARD = False
IDLE_UPTIME_S = 200
FIGURES = [
    ("idle.heap", "bytes", "lower", "heap in use, idle after boot"),
    ("idle.heap.largest", "bytes", "higher", "largest free block, idle after boot"),
    ("idle.load", "%", "lower", "core 0 busy, 1-minute figure, idle"),
    ("idle.pass.avg", "ms", "lower", "main loop pass, average of an idle minute"),
    ("idle.pass.max", "ms", "lower", "main loop pass, longest of an idle minute"),
    ("end.heap", "bytes", "lower", "heap in use after the run"),
    ("end.stack", "bytes", "lower", "core 0's peak stack use after the run"),
    ("image.size", "bytes", "lower", "the image's size (--image)"),
]
IDLE = [f[0] for f in FIGURES if f[0].startswith("idle.")]


def uptime_s(b):
    m = re.search(r"^up (\d+)d (\d\d):(\d\d):(\d\d)", b.out("uptime"), re.M)
    if not m:
        raise benchlib.Failed("no `up Nd HH:MM:SS` in uptime")
    d, h, mi, s = (int(x) for x in m.groups())
    return ((d * 24 + h) * 60 + mi) * 60 + s


def mem_figures(b):
    """(heap in use, largest free block, core 0's peak stack), None for what `mem` lacks."""
    out = b.out("mem")
    used = re.search(r"^heap: +(\d+) in use", out, re.M)
    largest = re.search(r"largest free(?: block)?:? +(\d+)", out)
    stack = re.search(r"^stack: +(\d+) peak", out, re.M)
    return tuple(int(m.group(1)) if m else None for m in (used, largest, stack))


def run(b):
    if b.a.quick:
        b.skip(IDLE, "--quick: no idle wait")
        return
    left = IDLE_UPTIME_S - uptime_s(b)
    if left > 0:
        print(f"  (idle until the board has been up {IDLE_UPTIME_S} s: {left} s)", flush=True)
    while left > 0:                                 # a line now and then keeps the session up
        time.sleep(min(left, 30))
        left -= 30
        b.out("uptime")
    used, largest, _ = mem_figures(b)
    if used is None:
        b.fail(["idle.heap"], "no `heap: N in use` line in mem")
    else:
        b.add("idle.heap", [used])
    if largest is None:
        b.skip(["idle.heap.largest"], "mem names no largest free block")
    else:
        b.add("idle.heap.largest", [largest])
    out = b.out("load")
    m = re.search(r"^core 0: +(\d+) %", out, re.M)
    p = re.search(r"^pass: +([\d.]+) ms avg, +([\d.]+) ms max, +(\d+) passes", out, re.M)
    if not m or not p:
        b.skip(["idle.load", "idle.pass.avg", "idle.pass.max"], "`load` has no such lines")
        return
    b.add("idle.load", [int(m.group(1))])
    b.add("idle.pass.avg", [float(p.group(1))], extra={"passes": int(p.group(3))})
    b.add("idle.pass.max", [float(p.group(2))])


def finish(b):
    used, _, stack = mem_figures(b)
    if used is not None:
        b.add("end.heap", [used])
    if stack is not None:
        b.add("end.stack", [stack])
    if b.a.image:
        b.add("image.size", [os.path.getsize(b.a.image)])
    else:
        b.skip(["image.size"], "no --image")
