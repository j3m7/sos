# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""Lua: starting a script, a request to core 0, the interpreter (loops, strings, tables, calls),
sos.hash, print.

lua.start_cold starts a script with core 1 parked, lua.start with it warm.

lua.request and lua.loop_inner are timed inside the script with sos.uptime(), the board's own
microsecond timer, not the workstation's clock (bench.py's rule). They compare two builds of the
same code on the same board (card-jobs.md section 11.1: Lua before and after the core 1 runner),
not releases, and leaving out the Wi-Fi round trip is what makes them fine enough for that.

lua.float, lua.sin, lua.table, lua.table_sram and lua.call are timed the same way (#1140). A script's tables
are in PSRAM by default on a board that has it, which lua.table_sram, the same script under `lua -s`,
is there to compare with; on a board without PSRAM it is skipped."""

import hashlib
import math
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
    ("lua.string_inner", "ms", "lower", "tostring, table.concat, gsub, timed by the board"),
    ("lua.float", "ms", "lower", "multiply-adds of doubles, timed by the board"),
    ("lua.sin", "ms", "lower", "math.sin in a loop, timed by the board"),
    ("lua.table", "ms", "lower", "filling and summing a table of numbers, timed by the board"),
    ("lua.table_sram", "ms", "lower", "the same with the script's memory in SRAM (`lua -s`)"),
    ("lua.call", "ms", "lower", "function calls (a recursive fib), timed by the board"),
    ("lua.hash", "KB/s", "higher", "sos.hash sha256, 4 KB at a time"),
    ("lua.print", "KB/s", "higher", "`print` of lines to the terminal"),
    ("lua.start_cold", "ms", "lower", "`lua -e 'print(1)'` with core 1 parked"),
]
PARK_S = 30                     # CORE1_PARK_S: core 1 is parked this long after a task


def available(b):
    return "this image has no Lua" if "unknown command" in b.out("lua -e 'print(1)'") else None


def timed_ms(b, code, want, what, timeout=180):
    def once():
        secs, out = b.run(f"lua -e '{code}'", timeout)
        if out.strip() != want:
            raise benchlib.Failed(f"{what}: wrong answer", out[:200])
        return secs * 1000
    return once


def board_timed(b, code, what, want=None, opt=""):
    """The figure a script prints last on its one line, its own timing; `want`, if given, is
    the word before it (the answer, checked)."""
    def once():
        out = b.out(f"lua {opt}-e '{code}'", 180).strip()
        words = out.split()
        if not words or not re.fullmatch(r"\d+(\.\d+)?", words[-1]) or \
                words[:-1] != ([want] if want is not None else []):
            raise benchlib.Failed(f"{what}: wrong answer", out[:200])
        return float(words[-1])
    return once


def cold_start(b, start):
    """`start` timed once core 1 is parked, which `mem` shows (shell.c, its core 1 line)."""
    def once():
        time.sleep(PARK_S + 5)
        mem = b.out("mem")
        if "parked" not in mem:
            raise benchlib.Failed("lua start cold: core 1 isn't parked after "
                                  f"{PARK_S + 5} s", mem[-300:])
        return start()
    return once


def floats_answer(n):
    x = 0.0
    for i in range(1, n + 1):
        x = x * 0.999 + i * 0.25
    return f"{x:.6f}"


def sine_answer(n):
    x = 0.0
    for i in range(1, n + 1):
        x = x + math.sin(i) * 0.5
    return f"{x:.6f}"


def table_answer(n, rounds):
    return f"{sum(i * 0.5 + r for r in range(1, rounds + 1) for i in range(1, n + 1)):.1f}"


def fib(n):
    a, b = 0, 1
    for _ in range(n):
        a, b = b, a + b
    return a


def numbers(b):
    """lua.float, lua.sin, lua.table, lua.table_sram, lua.call: `ms` is the script's own time."""
    ms = "string.format(\"%.3f\",(sos.uptime()-t0)*1000)"

    n = 100000 if b.a.quick else 500000
    code = (f"local t0=sos.uptime() local x=0.0 for i=1,{n} do x=x*0.999+i*0.25 end "
            f"print(string.format(\"%.6f\",x),{ms})")
    b.add("lua.float", b.repeat(board_timed(b, code, "lua floats", floats_answer(n))),
          extra={"iterations": n})

    # The double library's sine, which is in flash and large (docs/design/code-placement.md).
    n = 30000 if b.a.quick else 150000
    code = (f"local t0=sos.uptime() local x=0.0 for i=1,{n} do x=x+math.sin(i)*0.5 end "
            f"print(string.format(\"%.6f\",x),{ms})")
    b.add("lua.sin", b.repeat(board_timed(b, code, "lua sine", sine_answer(n))),
          extra={"iterations": n})

    # A new table each round, so growth counts too. Each round starts with a full collection:
    # without it the old tables add up to more than the 64 KB of `lua -s`, and the collections
    # that forces would count against SRAM. 2,000 numbers are about 18 KB.
    size, rounds = 2000, 20 if b.a.quick else 100
    code = (f"local t0=sos.uptime() local s=0.0 for r=1,{rounds} do collectgarbage() local t={{}} "
            f"for i=1,{size} do t[i]=i*0.5+r end for i=1,{size} do s=s+t[i] end end "
            f"print(string.format(\"%.1f\",s),{ms})")
    want, extra = table_answer(size, rounds), {"numbers": size, "rounds": rounds}
    b.add("lua.table", b.repeat(board_timed(b, code, "lua table", want)), extra=extra)
    if "psram:" not in b.out("mem"):
        b.skip(["lua.table_sram"], "no PSRAM: lua.table is in SRAM")
    elif b.out("lua -s -e 'print(1)'").strip() != "1":
        b.skip(["lua.table_sram"], "this image has no lua -s")
    else:
        b.add("lua.table_sram", b.repeat(board_timed(b, code, "lua table in SRAM", want, "-s ")),
              extra=extra)

    n = 20 if b.a.quick else 24
    code = (f"local t0=sos.uptime() local function f(n) if n<2 then return n end "
            f"return f(n-1)+f(n-2) end print(f({n}),{ms})")
    b.add("lua.call", b.repeat(board_timed(b, code, "lua calls", str(fib(n)))), extra={"fib": n})


def run(b):
    if "this image has no Lua" in b.out("lua -e 'print(1)'"):
        b.skip([f[0] for f in FIGURES], "no Lua in this image")
        return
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
    # From here the times come in steps of about 100 ms over Wi-Fi: this one tells two builds apart.
    code = "local t0=sos.uptime() " + code.replace("print(n)", "print(n, string.format(\"%.3f\",(sos.uptime()-t0)*1000))")
    b.add("lua.string_inner", b.repeat(board_timed(b, code, "lua strings inner", want)),
          extra={"rounds": rounds})

    numbers(b)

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

    # Last, as it waits: core 1 parked again before each sample (core/core1.h, CORE1_PARK_S).
    if b.a.no_cold:
        b.skip(["lua.start_cold"], "--no-cold")
        return
    b.add("lua.start_cold", b.repeat(cold_start(b, start), 1 if b.a.quick else 3),
          extra={"park_wait_s": PARK_S + 5})
