# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""Lua: starting a script, the interpreter (a loop, strings), sos.hash, print."""

import hashlib

import benchlib

GROUP = "lua"
ORDER = 50
NEEDS_CARD = False
FIGURES = [
    ("lua.start", "ms", "lower", "`lua -e 'print(1)'`"),
    ("lua.loop", "ms", "lower", "an arithmetic loop"),
    ("lua.string", "ms", "lower", "tostring, table.concat, gsub"),
    ("lua.hash", "KB/s", "higher", "sos.hash sha256, 4 KB at a time"),
    ("lua.print", "KB/s", "higher", "`print` of lines to the terminal"),
]


def available(b):
    return "this image has no Lua" if "unknown command" in b.out("lua -e 'print(1)'") else None


def timed_ms(b, code, want, what, timeout=180):
    def once():
        secs, out = b.run(f"lua -e '{code}'", timeout)
        if out.strip() != want:
            raise benchlib.Failed(f"{what}: wrong answer", out[:200])
        return secs * 1000
    return once


def run(b):
    start = timed_ms(b, "print(1)", "1", "lua start", 30)
    start()                                         # core 1 may be parked: the first one wakes it
    b.add("lua.start", b.repeat(start, max(b.a.repeat, 5)))

    n = 300000 if b.a.quick else 1500000
    want = str(sum(i % 7 for i in range(1, n + 1)))
    b.add("lua.loop", b.repeat(timed_ms(b, f"local s=0 for i=1,{n} do s=s+i%7 end print(s)",
                                        want, "lua loop")), extra={"iterations": n})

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
