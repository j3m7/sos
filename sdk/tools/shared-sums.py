#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""shared-sums.py <kit> <SOS's tree> <new directory> [--cc <tcc's source> <its config.h's directory>]

What sharing code would save (docs/design/shared-library-trial.md, section 2). <kit> has our compiler, its headers and the library it
built. The programs are compiled to object files; what a call and an address cost today is COUNTED in them, what they would cost with r9
comes from COST below, which nobody has built yet. "check" lines compare the sums for today with the files the linker really makes."""
import collections
import json
import os
import pathlib
import struct
import subprocess
import sys

COST = dict(
    save=4,         # str.w r9, [r7, #n]: once in a function that has to load it again
    reload=4,       # ldr.w r9, [r7, #n]: after a call
    through=6,      # a call through a pointer: ldr.w r9, [rn, #4]; ldr rn, [rn] in front of the blx (8 with rn = lr: `through_lr`)
    through_lr=8,
    addr_near=6,    # movw rd, #offset; add rd, r9           (today 10: movw, movt, add rd, pc)
    addr_far=10,    # movw, movt, add rd, r9
    addr_today=10,
    mem_near=4,     # movw lr, #offset, and the load or store with [r9, lr] in place of [lr]: 4 + the same 4
    table=4,        # ldr.w rd, [r9, #entry]: what may be in another module, or on the other side
    entry=4,        # ... its word in the data, one for each name in a module
    reloc=8,        # one relocation in the file, which stays in memory behind the code
    descriptor=8,   # a function whose address is taken
    plt=16, name=30,    # a function taken from the library: the jump to it, and its symbol, name and place in the hash table
)
NEAR_OBJECT = 1024  # variables up to this size lie within movw's 64 KB from r9, larger ones behind them
MATHS_DIR = "sdk/libc/musl"     # its *.c, not those in directories below: the maths

Ref = collections.namedtuple("Ref", "kind sym add far_ok func")


class Obj:
    """An object file: its sections' sizes, symbols, and in each function the calls and addresses."""

    def __init__(self, name, b):
        self.name = name
        shoff, = struct.unpack_from("<I", b, 32)
        n, strndx = struct.unpack_from("<HH", b, 48)
        sh = [struct.unpack_from("<10I", b, shoff + 40 * i) for i in range(n)]

        def text(at):
            return b[at:b.index(b"\0", at)].decode()
        names = [text(sh[strndx][4] + s[0]) for s in sh]
        self.size = collections.Counter()
        self.kind = {}
        for i, s in enumerate(sh):
            if s[2] & 2 and s[1] in (1, 8) and names[i] != ".note.sos":
                k = "text" if s[2] & 4 else "bss" if s[1] == 8 else "data" if s[2] & 1 else "const"
                if names[i].startswith(".data.rel.ro") or names[i].startswith(".data.ro.rel"):
                    k = "relro"
                self.kind[i] = k
                self.size[k] += s[5]
        self.syms = []
        for i, s in enumerate(sh):
            if s[1] != 2:
                continue
            strs = sh[s[6]][4]
            for j in range(s[5] // 16):
                nm, val, size, info, other, shndx = struct.unpack_from("<IIIBBH", b, s[4] + 16 * j)
                self.syms.append((text(strs + nm), val, size, info >> 4, info & 15, shndx))
                if shndx == 0xfff2:
                    self.size["bss"] += (size + 7) & -8
        self.defines = {s[0]: s for s in self.syms if s[3] and s[5]}
        self.wants = {s[0]: s[3] == 2 for s in self.syms if s[3] and not s[5] and s[0]}
        self.funcs, self.refs, self.words = {}, [], []
        self.direct = []            # (function, symbol)
        self.through = []           # (function, register)
        self.odd = collections.Counter()
        for i, s in enumerate(sh):
            if s[1] != 9:
                continue
            of = s[7]
            rel = {}
            for j in range(s[5] // 8):
                at, inf = struct.unpack_from("<II", b, s[4] + 8 * j)
                rel[at] = (inf & 255, inf >> 8)
            if self.kind.get(of) == "text":
                self.code(b[sh[of][4]:sh[of][4] + sh[of][5]], rel, of)
            elif of in self.kind:
                for at, (t, y) in rel.items():
                    if t == 2:
                        self.words.append((self.kind[of], y))
                    else:
                        self.odd[f"data relocation {t}"] += 1
        self.has_text_rel = {s[7] for s in sh if s[1] == 9}
        for i, k in self.kind.items():
            if k == "text" and i not in self.has_text_rel:
                self.code(b[sh[i][4]:sh[i][4] + sh[i][5]], {}, i)

    def code(self, c, rel, sec):
        fs = sorted((s[1] & ~1, s[2], s[0]) for s in self.syms if s[4] == 2 and s[5] == sec)
        for k, (at, size, name) in enumerate(fs):
            end = at + size if size else fs[k + 1][0] if k + 1 < len(fs) else len(c)
            f = (self.name, name, at)
            self.funcs[f] = end - at
            while at < end:
                h, = struct.unpack_from("<H", c, at)
                wide = h >= 0xe800
                t, y = rel.get(at, (0, 0))
                if t in (10, 30):
                    self.direct.append((f, y))
                elif t == 49:       # MOVW_PREL_NC; then movt, add rd, pc
                    h2, = struct.unpack_from("<H", c, at + 2)
                    rd = h2 >> 8 & 15
                    imm = (h & 15) << 12 | (h >> 10 & 1) << 11 | (h2 >> 12 & 7) << 8 | h2 & 255
                    add = (imm ^ 0x8000) - 0x8000 + 12
                    kind = "addr"
                    if rd == 14 and at + 12 <= len(c):
                        n1, n2 = struct.unpack_from("<HH", c, at + 10)
                        # a load or store (ldrb, ldrh, ldr, str ...) at [lr, #0], which has a form with [r9, lr]
                        if n1 & 0xfe0f == 0xf80e and n1 & 0x80 and not n2 & 0xfff:
                            kind = "mem"
                    self.refs.append(Ref(kind, y, add, True, f))
                elif t in (0, 50):
                    if not wide and h & 0xff87 == 0x4780:
                        self.through.append((f, h >> 3 & 15))
                elif t == 96:       # R_ARM_GOT_PREL: a weak name, by the table already
                    self.odd["weak"] += 1
                else:
                    self.odd[f"code relocation {t}"] += 1
                at += 4 if wide else 2


def archive(path):
    b = pathlib.Path(path).read_bytes()
    at, out, long = 8, [], b""
    while at + 60 <= len(b):
        name, size = b[at:at + 16].decode().strip(), int(b[at + 48:at + 58])
        body = b[at + 60:at + 60 + size]
        if name == "//":
            long = body
        elif name != "/":
            if name[0] == "/":
                name = long[int(name[1:]):].split(b"/")[0].split(b"\n")[0].decode()
            out.append(Obj(name.rstrip("/"), body))
        at += 60 + size + (size & 1)
    return out


def close(objs, *archives):
    """What a linker takes: the objects, and members of the archives until nothing is missing."""
    have, taken = {}, [[] for _ in archives]
    want = {}

    def add(o):
        have.update({n: o for n in o.defines if n not in have})
        for n, weak in o.wants.items():
            want[n] = want.get(n, True) and weak
    for o in objs:
        add(o)
    again = True
    while again:
        again = False
        for a, t in zip(archives, taken):
            for o in a:
                if o not in t and any(n in o.defines and n not in have for n in want):
                    t.append(o)
                    add(o)
                    again = True
    missing = [n for n, weak in want.items() if n not in have and not weak and not n.startswith("_") and n not in ("end", "main")]
    if missing:
        sys.exit(f"missing: {missing}")
    return taken


class Module:
    """Object files that become one program or library, and what is in it for each way of addressing."""

    def __init__(self, objs, others=()):
        self.objs = objs
        self.size = sum((o.size for o in objs), collections.Counter())
        self.where = {n: (o, s) for o in reversed(objs) for n, s in o.defines.items()}
        self.outside = {n: (o, s) for o in reversed(list(others)) for n, s in o.defines.items() if n not in self.where}

    def target(self, o, y):
        """('text' | 'const' | 'relro' | 'data' | 'bss', the same file, the module's own, size, key) of a symbol"""
        s = o.syms[y]
        same = bool(s[5])
        own = same or s[0] in self.where
        if not same:
            if s[0] not in self.where and s[0] not in self.outside:
                return ("none", False, True, 0, s[0])
            o, s = (self.where if own else self.outside)[s[0]]
        k = "bss" if s[5] == 0xfff2 else o.kind.get(s[5], "none")
        return (k, same, own, s[2], (o.name, s[0], s[5], s[1]))

    def count(self, near, descriptors, reloads):
        """The bytes this module gets more (or less) than today. near: objects up to this size are in movw's reach. reloads: 'none',
        'outside' (calls to other modules, whose names the compiler knows), 'file' (every direct call but to a static function of the
        same file), 'all'."""
        text, data, relocs = collections.Counter(), collections.Counter(), collections.Counter()
        table, described = set(), set()
        reload = collections.Counter()
        for o in self.objs:
            for r in o.refs:
                k, same, own, size, key = self.target(o, r.sym)
                far = size > near
                if k == "none":
                    continue
                if not own:
                    text["library's data"] += COST["table"] - COST["addr_today"]
                    table.add(key)
                elif k == "text":
                    if descriptors:
                        text["function's address"] += COST["addr_near"] - COST["addr_today"]
                        described.add(key)
                elif k in ("const", "relro") and not same:
                    text["another file's constant"] += COST["table"] - COST["addr_today"]
                    table.add(key)
                elif k == "const":
                    pass                                        # beside the code, by pc as today
                elif far:
                    text["large objects"] += COST["addr_far"] - COST["addr_today"]
                elif r.kind == "mem":
                    text["loads and stores"] += COST["mem_near"] - COST["addr_today"]
                else:
                    text["addresses of data"] += COST["addr_near"] - COST["addr_today"]
            for _, y in o.words:
                k, same, own, size, key = self.target(o, y)
                if k == "text" and descriptors:
                    described.add(key)
            for f, y in o.direct:
                s = o.syms[y]
                _, same, own, _, _ = self.target(o, y)
                static = same and not s[3]
                if reloads == "all" or reloads == "file" and not static or reloads == "outside" and not own:
                    reload[f] += 1
            for f, rn in o.through:
                if descriptors:
                    text["calls through pointers"] += COST["through_lr" if rn == 14 else "through"]
                    reload[f] += 1
        text["r9 loaded again"] = COST["reload"] * sum(reload.values())
        text["r9 saved"] = COST["save"] * len(reload)
        data["table"] = COST["entry"] * len(table)
        data["descriptors"] = COST["descriptor"] * len(described)
        relocs["relocations"] = COST["reloc"] * (len(table) + len(described))
        names = {o.syms[y][0] for o in self.objs for y in [d[1] for d in o.direct] + [r.sym for r in o.refs]
                 if not self.target(o, y)[2]}
        text["names"] = len(names) * (COST["plt"] + COST["name"])
        data["names"] = len(names) * COST["descriptor"]
        relocs["names"] = len(names) * COST["reloc"]
        return dict(code=sum(text.values()) + sum(relocs.values()), data=sum(data.values()), parts={**text, **relocs},
                    described=len(described), names=len(names), saves=len(reload), reloads=sum(reload.values()))

    def shared(self):       # today, as it could be shared: code, constants, relocations
        words = sum(len(o.words) for o in self.objs)
        return self.size["text"] + self.size["const"] + COST["reloc"] * words

    def stay(self):         # each copy's own whatever is done: constants with addresses in them
        return self.size["relro"]

    def own_data(self):
        return self.size["data"] + self.size["bss"]


def build(kit, tree, out, cc):
    """{name: its object files}, and the files that the linker makes of them"""
    shim = out / "shim"
    shim.mkdir(parents=True)
    (shim / "thumb-tcc").write_text(f"""#!{sys.executable}
import json, os, subprocess, sys
kit, a = {str(kit)!r}, []
for i in sys.argv[1:]:
    base = os.path.basename(i)
    if i.endswith((".o", ".a")) and base in ("start.o", "note.o", "libc.a", "thumb-libtcc1.a"): i = kit + "/lib/" + base
    if i.startswith("-B"): i = "-B" + kit
    a.append(i)
name = a[a.index("-o") + 1]
json.dump(a, open(name + ".args", "w"))
sys.exit(subprocess.call([kit + "/tcc", *a]))
""")
    (shim / "thumb-tcc").chmod(0o755)
    (shim / "include").symlink_to(kit / "include")
    run = lambda *a: subprocess.run([str(x) for x in a], check=True, cwd=out)
    run("bash", tree / "apps/mail/build.sh", shim, "-O2", out / "mail")
    run("bash", tree / "apps/irc/build.sh", shim, "-O2", out / "irc")
    run("bash", tree / "sdk/tools/cc.sh", shim, "--libc", "-O2", "-heap-size=16384", tree / "apps/tetris/tetris.c",
        tree / "apps/tetris/rules.c", "-o", out / "tetris")
    if cc:
        d = "-DONE_SOURCE=1 -DTCC_TARGET_ARM -DTCC_ARM_VFP -DTCC_ARM_EABI -DTCC_TARGET_THUMB -DCONFIG_TCC_STATIC " \
            "-DCONFIG_TCC_SEMLOCK=0 -DCONFIG_TCC_BACKTRACE=0 -DCONFIG_TCC_BCHECK=0".split() + ['-DCONFIG_TCCDIR="/b"']
        run(shim / "thumb-tcc", "-B", "-nostdlib", "-w", "-nostdinc", f"-I{kit}/headers", f"-I{kit}/include", *d, f"-I{cc[1]}",
            f"-I{cc[0]}", "-stack-size=262144", kit / "lib/start.o", kit / "lib/note.o", f"{cc[0]}/tcc.c", kit / "lib/libc.a",
            kit / "lib/thumb-libtcc1.a", "-o", out / "cc")
    programs = {}
    for name in ("mail", "irc", "tetris", *(["cc"] if cc else [])):
        a = json.loads((out / f"{name}.args").read_text())
        flags = [x for x in a if x[0] == "-" and x not in ("-o", "-nostdlib") and not x.startswith(("-heap", "-stack"))]
        objs = []
        for i, src in enumerate(x for x in a if x.endswith(".c")):
            o = out / f"{name}-{i}-{os.path.basename(src)[:-2]}.o"
            run(kit / "tcc", *flags, "-c", src, "-o", o)
            objs.append(Obj(src.replace(str(tree) + "/", ""), o.read_bytes()))
        programs[name] = objs
    return programs


def real(path):
    """Of a finished file: the bytes of its code segment, and of its data segment in memory"""
    b = path.read_bytes()
    n, = struct.unpack_from("<H", b, 44)
    got = {}
    for i in range(n):
        t, _, _, _, _, mem, fl, _ = struct.unpack_from("<8I", b, 52 + 32 * i)
        if t == 1:
            got["data" if fl & 2 else "code"] = mem
    return got


# What a program has beside its code: its heap as it is built (apps/*/link.opts, apps/cc/Makefile) and its stack.
HEAP = {"mail": 786432, "irc": 24576, "tetris": 16384, "cc": 2097152}
STACK = {"cc": 262144}
MIXES = {               # "small": a different program each, with Tetris's figures
    "4, all different": {"mail": 1, "irc": 1, "tetris": 1, "cc": 1},
    "6, all different": {"mail": 1, "irc": 1, "tetris": 1, "cc": 1, "small": 2},
    "8, all different": {"mail": 1, "irc": 1, "tetris": 1, "cc": 1, "small": 4},
    "4, two of each": {"mail": 2, "irc": 2},
    "6, two of each": {"mail": 2, "irc": 2, "tetris": 2},
    "8, two of each": {"mail": 2, "irc": 2, "tetris": 2, "cc": 2},
    "8 small, all different": {"small": 8},
}


def many(programs, rows, static, own_shared, both):
    def rest(n):
        m = rows[n, "one module, plain pointers"][0]
        return m.shared() + m.size["relro"] + m.own_data() + HEAP[n] + STACK.get(n, 32768) - static(n)

    print("\nMORE AT ONCE, bytes. First without each program's own variables, heap and stack; `rest` is those, the same in all")
    print(f"{'':26}{'static':>11}{'own code':>11}{'libc':>11}{'both':>11}{'rest':>12}{'all, static':>13}{'all, both':>12}")
    for title, mix in MIXES.items():
        apart = {n: k for n, k in mix.items() if n != "small"}
        small = mix.get("small", 0)                     # nothing of its own shared: counted as so many different ones
        st = sum(k * static(n) for n, k in apart.items()) + small * static("tetris")
        own = sum(own_shared(n, k, "one module, FDPIC") for n, k in apart.items()) + small * own_shared("tetris", 1, "one module, FDPIC")
        base = both({"tetris": 0})                      # the library's shared part alone, with nobody
        alone = both({"tetris": 1}) - base              # what one more small program brings
        libc = both(apart, shares=False) + small * alone if apart else base + small * alone
        all_ = both(apart) + small * alone if apart else base + small * alone
        r = sum(k * rest(n) for n, k in apart.items()) + small * rest("tetris")
        print(f"{title:26}{st:11,}{own:11,}{libc:11,}{all_:11,}{r:12,}{st + r:13,}{all_ + r:12,}")


def main():
    a = sys.argv[1:]
    cc = None
    if "--cc" in a:
        i = a.index("--cc")
        cc = [os.path.realpath(x) for x in a[i + 1:i + 3]]
        del a[i:i + 3]
    if len(a) != 3:
        sys.exit(__doc__)
    kit, tree, out = (pathlib.Path(os.path.realpath(x)) for x in a)
    programs = build(kit, tree, out, cc)
    start = Obj("start.o", (kit / "lib/start.o").read_bytes())
    libc, runtime = archive(kit / "lib/libc.a"), archive(kit / "lib/thumb-libtcc1.a")
    maths = {f"musl_{p.stem}.o" for p in (tree / MATHS_DIR).glob("*.c")}
    result = {}

    print("CHECK: today's sums against the linker's files, bytes")
    print(f"{'':8}{'code, sum':>12}{'file':>10}{'data, sum':>12}{'file':>10}")
    taken = {}
    for name, objs in programs.items():
        lib, rt = close([start, *objs], libc, runtime)
        taken[name] = [start, *lib], rt
        m = Module([start, *objs, *lib, *rt])
        r = real(out / name)
        print(f"{name:8}{m.shared():12,}{r['code']:10,}{m.size['relro'] + m.own_data():12,}{r['data']:10,}")

    print("\nHOW FAR r9 has to reach: bytes of variables in objects up to a size, and how many of the loads, stores and addresses go to them")
    for name, objs in [*programs.items()]:
        m = Module([start, *objs, *taken[name][0][1:], *taken[name][1]])
        sizes = [s[2] for o in m.objs for s in o.syms if s[4] == 1 and s[5] and (s[5] == 0xfff2 or o.kind.get(s[5]) in ("data", "bss", "relro"))]
        hits = [m.target(o, r.sym) for o in m.objs for r in o.refs]
        hits = [t[3] for t in hits if t[0] in ("data", "bss", "relro")]
        print(f"{name:8}" + "  ".join(f"{n:>6}: {sum(x for x in sizes if x <= n):7,} ({100 * sum(h <= n for h in hits) // max(1, len(hits))} %)"
                                      for n in (256, 1024, 2048, 4096, 8192, 1 << 30)) + f"  of {len(hits)}")

    print("\nWHAT IS THERE today, bytes")
    whole_objs = [o for o in libc if o.name not in maths]
    more, rt = close([start, *whole_objs], [o for o in libc if o.name in maths], runtime)
    library = Module([start, *whole_objs, *more, *rt])
    print(f"library without maths: {len(whole_objs)} files and {len(more)} of maths that they need; runtime {len(rt)}")
    print(f"  code and constants {library.shared():,}; data {library.own_data() + library.stay():,}")
    offers = {n for o in [start, *whole_objs] for n in o.defines if not n.startswith("_")}
    offered = len(offers) * COST["name"]
    print(f"  names it could offer {len(offers)}: {offered:,} bytes in its shared part (estimated, as COST's `name`)")
    left = [o for o in libc if o.name in maths and o not in more]
    print(f"  maths left out: {sum(o.size['text'] + o.size['const'] for o in left):,}")
    for name, objs in programs.items():
        own, lib, rt = Module(objs), Module(taken[name][0]), Module(taken[name][1])
        used = {o.syms[y][0] for o in objs for y in [d[1] for d in o.direct] + [r.sym for r in o.refs]} & set(Module(taken[name][0]).where)
        print(f"{name:8} own {own.shared():8,}  constants with addresses {own.stay():6,}  library: code {lib.shared():7,} data "
              f"{lib.own_data() + lib.stay():6,}  runtime {rt.shared():6,}  names of the library {len(used)}")

    print("\nWHAT r9 COSTS, bytes of code (relocations with it), and data of each copy")
    ways = (("one module, plain pointers", 0, "none"), ("one module, FDPIC", 1, "outside"),
            ("library apart, names known", 1, "outside"), ("library apart, by file", 1, "file"), ("library apart, all calls", 1, "all"))
    rows = {}
    for name, objs in [*programs.items(), ("library", None)]:
        for way, desc, rel in ways:
            apart = way.startswith("library")
            if objs is None:
                if not apart:
                    continue
                m = library
            elif apart:
                m = Module([*objs, *taken[name][1]], [*library.objs])
            else:
                m = Module([start, *objs, *taken[name][0][1:], *taken[name][1]])
            c = m.count(NEAR_OBJECT, desc, rel)
            rows[name, way] = m, c
            print(f"{name:8} {way:28} code {c['code']:+8,} data {c['data']:+6,}  reloads {c['reloads']:5,} in {c['saves']:5,}  "
                  f"descriptors {c['described']:4}  " + ", ".join(f"{k} {v:+,}" for k, v in c["parts"].items() if v))
    lib_m = rows["library", "library apart, names known"]
    print("\nMEMORY of what runs at once, bytes. Each program's own variables, heap and stack are left out: they are the same in all")

    def static(n):
        m = rows[n, "one module, plain pointers"][0]
        lib = Module(taken[n][0])
        return m.shared() + m.stay() + lib.own_data()

    def own_shared(n, times, way):
        m, c = rows[n, way]
        lib = Module(taken[n][0])
        return m.shared() + c["code"] + times * (m.stay() + c["data"] + lib.own_data())

    def both(names, rule="library apart, names known", shares=True):
        l, lc = rows["library", rule]
        total = l.shared() + lc["code"] + offered
        for n in names:
            m, c = rows[n, rule]
            part = m.shared() + c["code"]
            total += min(names[n], 1) * part if shares else part * names[n]
            total += names[n] * (m.stay() + c["data"] + l.stay() + l.own_data() + lc["data"])
        return total
    print(f"{'twice':24}{'static':>10}{'own code':>10}{'(FDPIC)':>10}{'and libc':>10}{'by file':>10}")
    for n in programs:
        print(f"{n:24}{2 * static(n):10,}{own_shared(n, 2, 'one module, plain pointers'):10,}{own_shared(n, 2, 'one module, FDPIC'):10,}"
              f"{both({n: 2}):10,}{both({n: 2}, 'library apart, by file'):10,}")
    print(f"{'different ones':24}{'static':>10}{'libc':>10}{'by file':>10}{'saved':>10}")
    sets = [{"mail": 1, "irc": 1}, {"irc": 1, "tetris": 1}, {"mail": 1, "tetris": 1}, {"mail": 1, "irc": 1, "tetris": 1}]
    if cc:
        sets += [{"mail": 1, "cc": 1}, {"mail": 1, "irc": 1, "tetris": 1, "cc": 1}]
    for s in sets:
        st = sum(static(n) for n in s)
        print(f"{'+'.join(s):24}{st:10,}{both(s):10,}{both(s, 'library apart, by file'):10,}{st - both(s):10,}")
    s = {"mail": 1, "irc": 1, "tetris": 2}
    print(f"{'mail+irc+2 tetris':24}{sum(static(n) * k for n, k in s.items()):10,}{both(s):10,}  own code of tetris shared too")
    if cc:
        many(programs, rows, static, own_shared, both)
    print("\nTHE FILE on the card, bytes less with a shared library")
    for n in programs:
        m, c = rows[n, "library apart, names known"]
        w = rows[n, "one module, plain pointers"][0]
        print(f"{n:8}{w.shared() + w.stay() + w.size['data'] - m.shared() - c['code'] - m.stay() - m.size['data'] - c['data']:8,}")


main()
