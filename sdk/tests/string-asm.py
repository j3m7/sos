#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""string-asm.py <our compiler's directory> [<random calls> [<seed>]]: libc's functions in assembly (libc/memcpy.S, memmove.S, memset.S, memcmp.S,
strcmp.S, strncmp.S) in an emulator, each call against a byte at a time in Python: every length from 0 to 130 at every place in a word, then
random ones. Every load and store is looked at: memcpy() and the like stay inside their blocks, strcmp() and strncmp() read no aligned word
behind the one with the end. Results, the registers to keep, sp, and what lies beside are checked. Without [<random calls>]: 20000."""
import os, random, struct, subprocess, sys, tempfile
from unicorn import Uc, UcError, UC_ARCH_ARM, UC_HOOK_CODE, UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE, UC_MEM_WRITE, UC_MODE_MCLASS, UC_MODE_THUMB
from unicorn import arm_const as A

tcc, calls, seed = os.path.abspath(sys.argv[1]), int((sys.argv + [20000])[2]) if len(sys.argv) > 2 else 20000, int(sys.argv[3]) if len(sys.argv) > 3 else 1
R = random.Random(seed)
NAMES = ["memcpy", "memmove", "memset", "memcmp", "strcmp", "strncmp"]
libc = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "libc")
with tempfile.TemporaryDirectory() as d:
    for n in NAMES:
        subprocess.run([tcc + "/thumb-tcc", "-B" + tcc, "-mno-fdpic", "-c", f"{libc}/{n}.S", "-o", f"{d}/{n}.o"], check=True)
    open(d + "/start.c", "w").write("".join(f"void {n}(void);" for n in NAMES) + "void _start(void) {" + "".join(f"{n}();" for n in NAMES) + "}")
    subprocess.run([tcc + "/thumb-tcc", "-B" + tcc, "-mno-fdpic", "-g", "-static", "-nostdlib", "-Wl,-Ttext=0x10000", "-o", d + "/all", d + "/start.c"] + [f"{d}/{n}.o" for n in NAMES], check=True)
    elf = open(d + "/all", "rb").read()
# The program's sections and names, and where each instruction begins: no other tool is needed for these.
heads, = struct.unpack_from("<I", elf, 32); size, count = struct.unpack_from("<HH", elf, 46)
sections = [struct.unpack_from("<10I", elf, heads + i * size) for i in range(count)]       # name, kind, flags, address, offset, size, link, ...
names = lambda link, at_: elf[sections[link][4] + at_:elf.index(b"\0", sections[link][4] + at_)].decode()
at, long = {}, {}
for kind, offset, whole, link in ((s[1], s[4], s[5], s[6]) for s in sections):
    if kind != 2: continue                                      # the table of symbols
    for o in range(offset, offset + whole, 16):
        name, value, length = struct.unpack_from("<III", elf, o)
        at[names(link, name)], long[names(link, name)] = value & ~1, length
base, code = next((s[3], elf[s[4]:s[4] + s[5]]) for s in sections if s[1] == 1 and s[3] <= at["memcpy"] < s[3] + s[5])
begins = {}
for n in NAMES:
    a = at[n]
    while a < at[n] + long[n]:
        half, = struct.unpack_from("<H", code, a - base)
        if half != 0xbf00: begins[a] = f"{n}+{a - at[n]:#x}"    # a nop only fills up
        a += 4 if half >= 0xe800 else 2
uc = Uc(UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS)
uc.ctl_set_cpu_model(A.UC_CPU_ARM_CORTEX_M33)
uc.mem_map(0x10000, 0x1000); uc.mem_map(0x20000, 0x2000); uc.mem_map(0x80000, 0x1000); uc.mem_write(base, code)
REGS, MEM, SIZE, SP = [getattr(A, f"UC_ARM_REG_R{i}") for i in range(13)], 0x20000, 0x1000, 0x21800
KEEP = [0x44440000 + i for i in range(8)]
reads, writes, ran, bad = [], [], set(), []
may_read, may_write = range(0), range(0)


def access(u, kind, a, size, value, x):
    if SP - 64 <= a and a + size <= SP: return                  # the stack
    ok = may_write if kind == UC_MEM_WRITE else may_read
    if not any(a >= r.start and a + size <= r.stop for r in ok): bad.append(f"{'write' if kind == UC_MEM_WRITE else 'read'} of {size} at {a - MEM:#x}")


uc.hook_add(UC_HOOK_MEM_READ | UC_HOOK_MEM_WRITE, access)
looking = uc.hook_add(UC_HOOK_CODE, lambda u, a, size, x: ran.add(a), begin=base, end=base + len(code))
wrong = done = 0


def call(name, args, memory, read, write, result, after):
    """result: the value, or "-", "0", "+" for the sign; after: what the memory has to be"""
    global may_read, may_write, wrong, done
    may_read, may_write = read, write; bad.clear(); done += 1
    uc.mem_write(MEM, bytes(memory))
    for r, v in zip(REGS, args + [0x5a5a5a5a] * (4 - len(args)) + KEEP + [0x5a5a5a5a]): uc.reg_write(r, v)
    uc.reg_write(A.UC_ARM_REG_SP, SP); uc.reg_write(A.UC_ARM_REG_LR, 0x80001)
    why = []
    try: uc.emu_start(at[name] | 1, 0x80000, count=20000)
    except UcError as e: why.append(str(e))
    got = uc.reg_read(REGS[0])
    if result in ("-", "0", "+"): got = "0" if not got else "-" if got >> 31 else "+"
    if got != result: why.append(f"gives {got}, right is {result}")
    if [uc.reg_read(r) for r in REGS[4:12]] != KEEP or uc.reg_read(A.UC_ARM_REG_SP) != SP or uc.reg_read(A.UC_ARM_REG_PC) != 0x80000: why.append("a register or sp is not kept, or no return")
    if uc.mem_read(MEM, SIZE) != after: why.append("the memory is not as it has to be")
    why += bad[:2]
    if why:
        wrong += 1
        if wrong <= 20: print(f"{name}({', '.join(hex(a) for a in args)}): " + "; ".join(why))


block = lambda a, n: range(a, a + n)
words = lambda a, n: range(a & ~3, (a + n + 3) & ~3)             # the aligned words with these bytes
sign = lambda a, b: "0" if a == b else "-" if a < b else "+"


def noise(): return bytearray(R.getrandbits(8 * SIZE).to_bytes(SIZE, "little"))


def copy(name, d, s, n):
    m = noise(); after = bytearray(m); after[d:d + n] = m[s:s + n]
    call(name, [MEM + d, MEM + s, n], m, [block(MEM + s, n)], [block(MEM + d, n)], MEM + d, after)


def fill(d, c, n):
    m = noise(); after = bytearray(m); after[d:d + n] = bytes([c & 255]) * n
    call("memset", [MEM + d, c & 0xffffffff, n], m, [], [block(MEM + d, n)], MEM + d, after)


def compare(a, b, n, at_):                                      # at_: the place of the first difference, None: none
    m = noise(); m[b:b + n] = m[a:a + n]
    if at_ is not None:
        m[b + at_] ^= R.choice([1 << R.randrange(8), R.randrange(1, 256)])
        if R.random() < .7: m[b + at_ + 1:b + n] = R.randbytes(n - at_ - 1)     # only the first difference counts
    call("memcmp", [MEM + a, MEM + b, n], m, [block(MEM + a, n), block(MEM + b, n)], [], sign(m[a:a + n], m[b:b + n]), m)


def strings(a, b, n, at_, limit):                               # a string of n bytes, and one that differs at at_: another byte, or its end
    m = noise(); x = bytearray(R.choice([1, 127, 128, 129, 255, R.randrange(1, 256)]) for _ in range(n)); y = bytearray(x)
    if at_ is not None:
        if R.random() < .3: del y[at_:]
        else: y[at_:at_ + 1] = bytes([R.choice([v for v in (1, 127, 128, 255, R.randrange(1, 256), y[at_] % 255 + 1) if v != y[at_]])]) if at_ < n else b"\1"
        if R.random() < .7: y[at_ + 1:] = bytes(R.randrange(1, 256) for _ in y[at_ + 1:])       # only the first difference counts
    if R.random() < .5: x, y = y, x
    m[a:a + len(x) + 1] = x + b"\0"; m[b:b + len(y) + 1] = y + b"\0"
    if limit is None: call("strcmp", [MEM + a, MEM + b], m, [words(MEM + a, len(x) + 1), words(MEM + b, len(y) + 1)], [], sign(x, y), m)
    else: call("strncmp", [MEM + a, MEM + b, limit], m, [words(MEM + a, min(limit, len(x) + 1)), words(MEM + b, min(limit, len(y) + 1))] if limit else [], [], sign(x[:limit], y[:limit]), m)


# in groups: a mistake in one function doesn't hide the others
for n in range(131):
    for d in range(4):
        fill(0x100 + d, R.getrandbits(32), n)
        for s in range(4):
            copy("memcpy", 0x100 + d, 0x400 + s, n); copy("memmove", 0x100 + d, 0x400 + s, n)
            by = R.choice([1, 2, 3, 4, 5, 8, 15, 16, 17, 31, 32, 33, 64, n or 1, max(n - 1, 1)])
            copy("memmove", 0x200 + d, 0x200 + d + by, n); copy("memmove", 0x200 + d + by, 0x200 + d, n)
            if by >= n: copy("memcpy", 0x200 + d + by, 0x200 + d, n)
            for at_ in {None, 0, n - 1, R.randrange(n or 1)}:
                if at_ is None or 0 <= at_ < n: compare(0x100 + d, 0x400 + s, n, at_)
            for at_ in {None, 0, n - 1, n, R.randrange(n + 1)}:
                if at_ is None or at_ >= 0:
                    strings(0x100 + d, 0x400 + s, n, at_, None); strings(0x100 + d, 0x400 + s, n, at_, R.choice([0, 1, n, n + 1, max(n - 1, 0), R.randrange(140), 0xffffffff]))
print(f"every length and place: {done} calls, {wrong} wrong")
never = [where for a, where in begins.items() if a not in ran]
if never: print(f"never ran: {never}")
uc.hook_del(looking)
for _ in range(calls):
    n = R.choice([R.randrange(20), R.randrange(140), R.randrange(700)]); d, s = R.randrange(0x40, 0x140), R.randrange(0x600, 0x700); what = R.randrange(7)
    if what == 0: copy("memcpy", d, s, n)
    elif what == 1: copy("memmove", d + 0x200, max(0, d + 0x200 + R.randrange(-n - 2, n + 3)), n)
    elif what == 2: fill(d, R.getrandbits(32), n)
    elif what == 3: compare(d, s, n, R.choice([None, R.randrange(n)]) if n else None)
    else: strings(d, s, n, R.choice([None, R.randrange(n + 1)]), R.choice([None, None, R.randrange(n + 3)]))
print(f"with random ones: {done} calls, {wrong} wrong")
sys.exit(1 if wrong or never else 0)
