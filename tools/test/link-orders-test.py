#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Test of tools/link-orders.py without a board or a build: the lines of an order, the places taken
# from another version's map, the verdicts, what stops a series, and that the slot is given back.
#
#   tools/test/link-orders-test.py        prints "ok", or what went wrong (exit 1)

import argparse
import contextlib
import importlib.util
import io
import json
import os
import signal
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
spec = importlib.util.spec_from_file_location("lo", os.path.join(ROOT, "tools", "link-orders.py"))
lo = importlib.util.module_from_spec(spec)
spec.loader.exec_module(lo)
failed = 0


def want(what, got, expected):
    global failed
    if got != expected:
        failed += 1
        print(f"FAIL: {what}: {got!r}, not {expected!r}")


def stops(what, word, fn, *args):
    try:
        fn(*args)
    except lo.Stop as e:
        want(what, word in str(e), True)
    else:
        want(what, "no stop", word)


# --- orders -------------------------------------------------------------------------------------
LAST = "*(EXCLUDE_FILE(*libm.a: *aes.c.o) .text*)"
text = f"/* a list */\n*hot.c.o(.text.f)\n{LAST}\n"
r1 = lo.order_lines("r1", lo.excluded(text))
want("built has no lines", lo.order_lines("built", ""), [])
want("the same order each time", lo.order_lines("r1", lo.excluded(text)), r1)
want("r1 has every block once", sorted(x.split("(")[0] for x in r1[2::2]), sorted(lo.BLOCKS))
want("r1 and r2 differ", r1[1:] != lo.order_lines("r2", lo.excluded(text))[1:], True)
want("r1 begins as it always did", r1[1:3],
     [". = . + 4376;",
      "*sos.dir/src/pkg/*(EXCLUDE_FILE(*libm.a: *aes.c.o) .text*)"])
want("what the list keeps out stays out", all("EXCLUDE_FILE(*libm.a: *aes.c.o)" in x
                                              for x in r1[2::2]), True)
new = lo.list_with(text, r1).splitlines()
want("the list's own lines first, the rest last", (new[:2], new[-1]),
     (text.splitlines()[:2], LAST))
want("the SDK's list", lo.excluded("*(EXCLUDE_FILE(*libgcc.a: *libm.a:) .text*)\n"),
     "EXCLUDE_FILE(*libgcc.a: *libm.a:)")
stops("no line for all other code", "has no lines", lo.excluded, "*(.data)\n")
stops("two of them", "has 2 lines", lo.excluded, f"{LAST}\n{LAST}\n")
want("what follows that line stays last", lo.list_with(text + "*libpy.a:(.text)\n", r1).splitlines()[-2:],
     [LAST, "*libpy.a:(.text)"])
link = ": && /usr/bin/arm-none-eabi-g++ -g -Wl,-L/a,-L/b -Wl,-L/c x.o -o sos.elf  && cp a b"
want("the directories searched", lo.link_dirs(link), ["/a", "/b", "/c"])
want("ours is first", lo.link_dirs(lo.link_with(link, "/new")), ["/new", "/a", "/b", "/c"])


# --- places -------------------------------------------------------------------------------------
LIB = "/usr/lib/thumb/libg.a(libc_a-x.o)"
GROUPED = (f"*a.o(.text.hot)\nsos_hot_lua_start = .;\n*l.o(.text.l1 .text.l1.*)\nsos_hot_lua_end = .;\n"
           f"*aes.c.o(.text .text.[!w]*)\n{LAST}\n")


def a_map(hot, listed, others, constants, mark=False):
    """A linker's map; each part: (section, file, address, size)."""
    def rows(part):
        return [f" {s}\n                {a:#010x} {n:#8x} {f}" for s, f, a, n in part]
    return "\n".join(
        ["Linker script and memory map", ".text           0x10000000    0x99990",
         "                0x10000100                        sos_hot_lua_start = .", *rows(hot),
         "                0x10000180                        sos_hot_lua_end = .",
         " *aes.c.o(.text .text.[!w]*)", *rows(listed),
         *([f"                0x10000200                        {lo.MARK} = ."] if mark else [" " + LAST]),
         *rows(others), " *(.init_array)", "", ".glue_7         0x10000900        0x0", "",
         f".rodata         {min(a for _, _, a, _ in constants):#010x}    0x100", *rows(constants), "",
         ".ARM.exidx      0x10009000        0x8", " .rodata.late   0x10009000        0x8 z.o", ""])


theirs = a_map([(".text.l1", "l.o", 0x10000100, 0x20), (".text.l2", "l.o", 0x10000120, 0x40)],
               [(".text.key", "aes.c.o", 0x10000180, 0x40)],
               [(".text.a", "a.o", 0x10000200, 0x20), (".text.b", "b.o", 0x10000220, 0x30),
                (".text.x", LIB, 0x10000250, 0x10), (".text.gone", "a.o", 0x10000260, 0x50),
                (".text.c", "c.o", 0x100002b0, 8)],
               [(".rodata.t", "a.o", 0x10001000, 0x40), (".rodata.f.str1.4", "a.o", 0x10001040, 0x40),
                (".rodata", LIB, 0x10001080, 0x40)])
ours = a_map([(".text.l1", "l.o", 0x10000100, 0x28), (".text.l2", "l.o", 0x10000128, 0x40)],
             [(".text.key", "aes.c.o", 0x10000188, 0x40)],
             [(".text.new", "a.o", 0x10000300, 0x10), (".text.c", "c.o", 0x10000310, 8),
              (".text.b", "b.o", 0x10000320, 0x90), (".text.x", LIB, 0x10000400, 0x10),
              (".text.a", "a.o", 0x10000410, 0x20)],
             [(".rodata.t", "a.o", 0x10001100, 0x48), (".rodata.f.str1.4", "a.o", 0x10001148, 0x40),
              (".rodata", LIB, 0x10001188, 0x40)])
parts = lo.linked(theirs)
want("the parts of a link", [x[0] for x in parts],
     ["lua"] * 2 + ["list"] + ["rest"] * 5 + ["constants"] * 3)
want("a library's member", parts[5][1:3], (".text.x", "*libg.a:libc_a-x.o"))
want("before: every part counts, strings don't", lo.off_places(theirs, ours),
     (["l2", "key", "c", "b", "x", "a", ".rodata.t of a.o", ".rodata of *libg.a:libc_a-x.o"], 9))


def places(lines, base=0):
    """{what: its place} from the linker's lines"""
    return {lines[i + 1]: (int(lines[i].split("((")[1].split(" ")[0], 16) + base) % lo.WAY
            for i in range(0, len(lines), 2)}


placed = lo.place_lines(theirs, ours, 0x10001180)
want("the rest at its places, one that has grown last", list(places(placed["rest"]).items()),
     [("a.o(.text.a)", 0x200), ("*libg.a:libc_a-x.o(.text.x)", 0x250), ("c.o(.text.c)", 0x2b0),
      ("b.o(.text.b)", 0x220)])
want("a hot group's, in the group", list(places(placed["lua"]).items()),
     [("l.o(.text.l2)", 0x120), ("l.o(.text.l1)", 0x100)])
want("the list's other code", places(placed["list"]), {"aes.c.o(.text.key)": 0x180})
want("constants, from where their section starts", places(placed["constants"], 0x1180),
     {"a.o(.rodata.t)": 0x1000, "*libg.a:libc_a-x.o(.rodata)": 0x1080})
OTHERS = "*(EXCLUDE_FILE(*libm.a:) .rodata*)"
want("constants, before the line for all others",
     lo.placed_constants(f"/* a list */\n{OTHERS}\n*libpy.a:(.rodata)\n", {"constants": ["x"]}).splitlines(),
     ["/* a list */", "x", OTHERS, "*libpy.a:(.rodata)"])
want("a library the map names without a directory",
     lo.linked(a_map([], [], [(".text.p", "libpy.a(p.c.o)", 0x10000200, 8)], [(".rodata.t", "a.o", 0x10001000, 8)]))[0][2],
     "*libpy.a:p.c.o")
new = lo.placed_list(GROUPED, placed).splitlines()
order = [new.index(x) for x in ("sos_hot_lua_start = .;", "l.o(.text.l2)", "*l.o(.text.l1 .text.l1.*)",
                                "sos_hot_lua_end = .;", "aes.c.o(.text.key)",
                                "*aes.c.o(.text .text.[!w]*)", lo.MARK + " = .;", "a.o(.text.a)", LAST)]
want("each part's own first, then the list's line", order, sorted(order))
want("a list without groups", lo.placed_list(LAST + "\n", {"list": ["x"], "rest": ["y"]}).splitlines(),
     ["x", lo.MARK + " = .;", "y", LAST])
want("nothing off", lo.off_places(theirs, theirs), ([], 10))
want("one that moved to another file keeps its place",
     lo.shared(theirs, theirs.replace("b.o", "bb.o").replace(".text.a\n", ".text.a.1\n"))
     .get((".text.b", "bb.o")), 0x10000220)
stops("a file that is no map", "isn't as expected", lo.linked, "Linker script and memory map\n")
want("where constants start", lo.constants_start(ours), 0x10001100)
stops("other options", "SOS_X", lo.same_options, {"options": {"SOS_X": "ON", "SOS_Y": "ON"}},
                      {"options": {"SOS_X": "OFF"}})
lo.same_options({"options": {"SOS_Y": "ON"}}, {"options": {"SOS_Z": "OFF"}})     # one of them older
NM = ("10000100 T sos_hot_lua_start\n10000100 00000010 T hot\n10000200 T sos_hot_lua_end\n"
      "10000300 00000020 t cold\n10000400 00000020 t twice\n10000500 00000020 t twice\n"
      "20000000 00000020 T ram\n")
want("moved", lo.moved(NM, NM.replace("10000300", "10000308")), (1, 2, 0))
want("a way further is the same place", lo.moved(NM, NM.replace("10000300", "10002300")), (0, 2, 0))
want("moved in a group", lo.moved(NM, NM.replace("10000100 00000010", "10000110 00000010")),
     (1, 2, 1))


# --- verdicts -----------------------------------------------------------------------------------
def fig(better="lower", **orders):
    return {"unit": "ms", "better": better, "orders": orders}


base = fig(built=[100, 101], r1=[110, 111])
three = fig(built=[100, 101], r1=[110, 111], r2=[120, 121])
want("ranges apart", lo.verdict(base, fig(built=[80, 81], r1=[85, 85]))[1], "better")
want("the other way", lo.verdict(base, fig("higher", built=[80, 81], r1=[85, 85]))[1], "worse")
want("ranges overlap", lo.verdict(base, fig(built=[105, 105], r1=[120, 120]))[1], "")
want("within a series' difference", lo.verdict(fig(built=[100, 110], r1=[100, 101]),
                                               fig(built=[106, 107], r1=[106, 106]))[1], "")
want("one series", "no verdict" in lo.verdict(base, fig(built=[50], r1=[50]))[1], True)
want("one order", "no verdict" in lo.verdict(fig(built=[9, 9]), fig(built=[5, 5]))[1], True)
want("one series in one order", "no verdict" in lo.verdict(base, fig(built=[50, 50], r1=[50]))[1], True)
want("at equal places, worse in each order",
     lo.verdict(three, fig(built=[105, 105], r1=[116, 116], r2=[126, 126]), True)[1], "worse")
want("at equal places, no two ways",
     lo.verdict(three, fig(built=[105, 105], r1=[105, 105], r2=[126, 126]), True)[1], "")
want("at equal places, too few orders",
     "no verdict" in lo.verdict(base, fig(built=[105, 105], r1=[116, 116]), True)[1], True)

# --- a command that is stopped ------------------------------------------------------------------
def alarm(*_):
    raise KeyboardInterrupt


signal.signal(signal.SIGALRM, alarm)
with tempfile.TemporaryDirectory() as tmp:
    left = os.path.join(tmp, "left")
    for what, how, leaves in (
            ("what a command started ends with it", {}, False),
            ("a flash is waited for", {"stop": None, "wait": 20}, True)):
        signal.setitimer(signal.ITIMER_REAL, 0.5)
        try:
            lo.run(["bash", "-c", f"(sleep 2; touch {left}) & wait"], **how)
        except KeyboardInterrupt:
            pass
        else:
            want(what, "not stopped", "stopped")
        time.sleep(0 if leaves else 2)
        want(what, os.path.exists(left), leaves)
was = signal.signal(signal.SIGINT, signal.SIG_IGN)     # as `&` in a script starts this program
want("a command hears SIGINT all the same",
     lo.run([sys.executable, "-c", "import signal; print(signal.getsignal(signal.SIGINT))"]).strip()
     != str(signal.SIG_IGN), True)
signal.signal(signal.SIGINT, was)
stops("a command that fails", "exit 3", lo.run, ["bash", "-c", "echo why; exit 3"])

# --- a series -----------------------------------------------------------------------------------
C = "0123456789ab" + "0" * 28
good = {"commit": C[:12], "started": 1000.0, "clock": "218 MHz", "programs": []}
lo.check(good, C, good)
stops("another commit", "not 0123456789ab", lo.check, dict(good, commit="ffffffffffff"), C)
stops("a tree with changes", "not 0123456789ab", lo.check, dict(good, commit=C[:12] + "-dirty"), C)
stops("a program", "core 1", lo.check, dict(good, programs=["1 claude 1 runs"]), C)
stops("a restart", "restarted", lo.check, dict(good, started=1100.0), C, good)
stops("another clock", "150 MHz", lo.check, dict(good, clock="150 MHz"), C, good)
want("uptime", lo.uptime_s("up 1d 02:03:04 (last reset: reboot)"), 93784)


class FakeSsh:
    OUT = {"version": "SOS v0.2.0-9-g0123456789ab (0123456789ab)\r\nserial",
           "clocks": "clock  asked  now  limit  from\r\nsys  218 MHz  217.9 MHz  150.0 MHz  PLL\r\n"
                     "flash  -  72.7 MHz  133.0 MHz  sys / 3",
           "uptime": "up 0d 00:01:00 (last reset: reboot)",
           "ps": " ID  USER   WHERE  STATE  AGE   CPU   MEMORY  WHAT\r\n"
                 "104  alice  1      waits  12m  3.1s  2920 KB  /var/bin/mail"}

    def run(self, line, _timeout):
        return self.OUT[line].replace("\r", "")


s = lo.state(FakeSsh())
want("a board's state", (s["commit"], s["clock"], len(s["programs"])),
     (C[:12], "218 MHz", 1))

with tempfile.TemporaryDirectory() as tmp:
    dirs = [os.path.join(tmp, d) for d in "ab"]
    for d in dirs:
        os.makedirs(d)
        with open(os.path.join(d, "images.json"), "w") as f:
            json.dump({"commit": C, "preset": "release", "orders": [{"name": "built"},
                                                                     {"name": "r1"}]}, f)
        with open(os.path.join(d, "built-3.json"), "w") as f:
            f.write("an earlier run's")
    # The real lock.sh, on a slots directory and a board of its own.
    os.environ.update(SOS_BOARD_SLOTS=os.path.join(tmp, "slots"), SOS_BOARD_LOCK_POLL="1",
                      SOS_BOARDS_CONF=os.path.join(tmp, "boards.conf"))
    with open(os.environ["SOS_BOARDS_CONF"], "w") as f:
        f.write("[0123456789ABCDEF]\nname = x\nshared = yes\nopen = yes\n")
    lock, real_run, done = os.path.join(lo.ROOT, "tools", "board", "lock.sh"), lo.run, []

    def slot(*cmd):
        return subprocess.run([lock, cmd[0], "--board", "x", *cmd[1:]], stdout=subprocess.PIPE,
                              stderr=subprocess.DEVNULL, text=True, check=False).stdout.strip()

    def left():
        return [os.path.exists(os.path.join(d, "built-3.json")) for d in dirs]

    def fake_run(cmd, **how):
        if cmd[0].endswith("lock.sh"):
            return real_run(cmd, **how)
        if "--out" in cmd:
            with open(cmd[cmd.index("--out") + 1] + ".json", "w") as f:
                json.dump({"results": {"lua.loop": {"unit": "ms", "better": "lower",
                                                    "value": 10}}}, f)
        return ""

    lo.run = fake_run
    lo.boardio.pick_target = lambda *_: ({"name": "x", "serial": "S", "board": "pico2_w"}, "h", None)
    lo.flash = lambda image, *_: done.append(os.path.relpath(image, tmp)) or good
    lo.look = lambda *_: good
    a = argparse.Namespace(dir=dirs[0], dir2=dirs[1], board=None, held=False, who="me", wait=False,
                           rounds=2, minutes=4, only="lua", repeat=3, user=None)
    slot("take", "--who", "other", "--expect", "5m", "--note", "n")
    stops("somebody else's board", "lock.sh", lo.cmd_time, a)
    want("theirs still, and the figures too", (slot("holder"), left()), ("other", [True, True]))
    slot("release", "--who", "other")
    a.held = True
    stops("not held", "not yours", lo.cmd_time, a)
    a.held = False
    lo.flash = lambda image, *_: done.append(os.path.relpath(image, tmp)) or \
        want("held meanwhile", slot("holder"), "me") or good
    with contextlib.redirect_stdout(io.StringIO()) as out:
        want("time", lo.cmd_time(a), 0)
    want("the versions take turns", done, [f"{d}/{o}.bin" for _ in (1, 2) for o in ("built", "r1")
                                           for d in "ab"])
    want("the slot is given back", slot("holder"), "")
    want("an earlier run's figures are gone", left(), [False, False])
    want("the table", "lua.loop" in out.getvalue() and "+0.0 %" in out.getvalue(), True)
    lo.look = lambda *_: dict(good, started=2000.0)
    with contextlib.redirect_stdout(io.StringIO()):
        stops("a restart in a series", "restarted", lo.cmd_time, a)
    want("the slot is given back all the same", slot("holder"), "")
    want("its figures aren't kept", os.path.exists(os.path.join(dirs[0], "built-1.json")), False)

    slot("take", "--who", "me", "--expect", "5m", "--note", "another run of mine")
    stops("the slot is mine already", "--held", lo.cmd_time, a)
    want("then it stays mine", slot("holder"), "me")

    # Another run of the same name takes the board between the look and the take.
    def late(cmd, **how):
        if "take" in cmd:
            slot("take", "--who", "me", "--expect", "5m", "--note", "another run of mine")
        return fake_run(cmd, **how)
    slot("release", "--who", "me")
    lo.run = late
    stops("too late", "already yours", lo.cmd_time, a)
    want("its slot isn't given back", slot("holder"), "me")
    slot("release", "--who", "me")

    # Stopped after lock.sh gave the slot, before `take` was heard to have succeeded.
    def cut(cmd, **how):
        text = fake_run(cmd, **how)
        if "take" in cmd:
            raise KeyboardInterrupt
        return text
    lo.run = cut
    try:
        lo.cmd_time(a)
    except KeyboardInterrupt:
        pass
    want("this run's slot is given back", slot("holder"), "")

print("ok" if not failed else f"{failed} failed")
sys.exit(failed != 0)
