# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""Lua: starting a script, a request to core 0, the interpreter (a loop, strings), sos.hash, print.

lua.start_cold starts a script with core 1 parked, lua.start with it warm.

lua.request and lua.loop_inner are timed inside the script with sos.uptime(), the board's own
microsecond timer, not the workstation's clock (bench.py's rule). They compare two builds of the
same code on the same board (card-jobs.md section 11.1: Lua before and after the core 1 runner),
not releases, and leaving out the Wi-Fi round trip is what makes them fine enough for that."""

import hashlib
import re
import time

import benchlib

GROUP = "lua"
ORDER = 50
NEEDS_CARD = False
FIGURES = [
    ("lua.start", "ms", "lower", "`lua -e 'print(1)'`"),
    ("lua.request", "us", "lower", "one sos.time() request to core 0, timed by the board"),
    ("lua.loop", "ms", "lower", "an arithmetic loop"),
    ("lua.loop_inner", "ms", "lower", "the arithmetic loop, timed by the board"),
    ("lua.string", "ms", "lower", "tostring, table.concat, gsub"),
    ("lua.hash", "KB/s", "higher", "sos.hash sha256, 4 KB at a time"),
    ("lua.print", "KB/s", "higher", "`print` of lines to the terminal"),
    ("lua.start_cold", "ms", "lower", "`lua -e 'print(1)'` with core 1 parked"),
]
PARK_S = 30                     # LUA_CORE1_PARK_S: core 1 is parked this long after a script


def available(b):
    return "this image has no Lua" if "unknown command" in b.out("lua -e 'print(1)'") else None


def timed_ms(b, code, want, what, timeout=180):
    def once():
        secs, out = b.run(f"lua -e '{code}'", timeout)
        if out.strip() != want:
            raise benchlib.Failed(f"{what}: wrong answer", out[:200])
        return secs * 1000
    return once


def board_timed(b, code, what, want=None):
    """The figure a script prints last on its one line, its own timing; `want`, if given, is
    the word before it (the answer, checked)."""
    def once():
        out = b.out(f"lua -e '{code}'", 180).strip()
        words = out.split()
        if not words or not re.fullmatch(r"\d+(\.\d+)?", words[-1]) or \
                words[:-1] != ([want] if want is not None else []):
            raise benchlib.Failed(f"{what}: wrong answer", out[:200])
        return float(words[-1])
    return once


def cold_start(b, start):
    """`start` timed once core 1 is parked, which `mem` shows (shell.c, the lua: line)."""
    def once():
        time.sleep(PARK_S + 5)
        mem = b.out("mem")
        if "parked" not in mem:
            raise benchlib.Failed("lua start cold: core 1 isn't parked after "
                                  f"{PARK_S + 5} s", mem[-300:])
        return start()
    return once


def run(b):
    start = timed_ms(b, "print(1)", "1", "lua start", 30)
    start()                         # core 1 may be parked: the first one wakes it (lua.start_cold
                                    # times that case, at the end)
    b.add("lua.start", b.repeat(start, max(b.a.repeat, 5)))

    # Timed by the board's clock, not the workstation's (the module's docstring says why).
    calls = 2000
    code = (f"local n={calls} local t0=sos.uptime() for i=1,n do sos.time() end "
            "print(string.format(\"%.3f\",(sos.uptime()-t0)*1e6/n))")
    b.add("lua.request", b.repeat(board_timed(b, code, "lua request")),
          extra={"calls": calls})

    n = 300000 if b.a.quick else 1500000
    want = str(sum(i % 7 for i in range(1, n + 1)))
    b.add("lua.loop", b.repeat(timed_ms(b, f"local s=0 for i=1,{n} do s=s+i%7 end print(s)",
                                        want, "lua loop")), extra={"iterations": n})
    code = (f"local t0=sos.uptime() local s=0 for i=1,{n} do s=s+i%7 end "
            "print(s, string.format(\"%.3f\",(sos.uptime()-t0)*1000))")
    b.add("lua.loop_inner", b.repeat(board_timed(b, code, "lua loop inner", want)),
          extra={"iterations": n})

    rounds = 10 if b.a.quick else 40
    want = str(sum(len(",".join(str(i * r) for i in range(1, 501))) for r in range(1, rounds + 1)))
    code = (f"local n=0 for r=1,{rounds} do local t={{}} for i=1,500 do t[i]=tostring(i*r) "
            "end local s=table.concat(t,\",\") n=n+#s:gsub(\"1\",\"x\") end print(n)")
    b.add("lua.string", b.repeat(timed_ms(b, code, want, "lua strings")),
          extra={"rounds": rounds})

    calls = 64 if b.a.quick else 256
    want_h = hashlib.sha256(b"a" * 4096).hexdigest()
    code = (f"local d=string.rep(\"a\",4096) local h for i=1,{calls} do h=sos.hash(\"sha256\",d) "
            "end print(h)")
    b.add("lua.hash", b.rate(f"lua -e '{code}'", calls * 4096,
                             check=lambda o: None if o.strip() == want_h else "wrong hash"))

    lines = 1000 if b.a.quick else 4000
    code = f"local l=string.rep(\"x\",78) for i=1,{lines} do print(l) end"
    b.add("lua.print", b.rate(f"lua -e '{code}'", lines * 79,
                              check=lambda o: None if o.count("x" * 78) == lines
                              else f"{o.count('x' * 78)} lines, not {lines}"))

    # Last, as it waits: core 1 parked again before each sample (lua_core1.h, LUA_CORE1_PARK_S).
    b.add("lua.start_cold", b.repeat(cold_start(b, start), 1 if b.a.quick else 3),
          extra={"park_wait_s": PARK_S + 5})
