#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""The hardest cases for our C compiler, about 500 programs, each compared with what GCC and clang say on this PC.

    sdk/tests/hard-cases.py all --board <name> --who <who holds its slot>      build, try in the emulator, then run on the board
    sdk/tests/hard-cases.py build | emulate | board ... | compare <run> <run>
    sdk/tests/hard-cases.py expect                                            what is expected, anew, by gcc and clang

By hand only: after a change of the compiler's code generator or its run time library, of how SOS loads and switches programs, or of the
string and arithmetic functions of the C library. Some minutes on the PC (--jobs), about 15 on a board. Needs arm-none-eabi-objcopy, and for
the emulator Python's `unicorn`; `expect` also gcc with -m32, and clang.

The cases: hard/corners/ and hard/found/ (programs that once showed a fault), TinyCC's own tests and the generators of random programs from the
compiler's sources, which build-cc.sh fetches at a fixed commit; SOS_TINYCC=<directory> takes those of a compiler under work. hard/random.txt
has the seeds, with a hash of each program, as another generator makes another program of the same seed. hard/expected.json has what each
has to print. EXTRA=<directory> adds programs, <name>.c with <name>.expect.

Each case is compiled by itself, the object as it is; its main() gets another name and its other names are made local, so that one
program can hold many. Those programs run with the shared C library and with -static, from PSRAM, and the first ones also from flash, where SOS
copies them when root has installed them. A part of the cases is compiled by `cc` on the board: the file must be the one that `cc` makes in the
emulator, byte for byte, and then it runs.

A fault doesn't stop the run: the case is written down and the program goes on with the next one. If the connection breaks, or --minutes are over, the same
command with --run <directory> goes on where it was. Each run has a directory with run.json (commits, hashes, clock) and results.txt, a line for each case, in order."""
import argparse
import concurrent.futures
import hashlib
import importlib.util
import json
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

SOS = Path(__file__).resolve().parents[2]
SDK, HARD = SOS / "sdk", SOS / "sdk/tests/hard"
PC = ["-w", "-std=gnu11", "-fwrapv", "-funsigned-char", "-fno-strict-aliasing", "-m32", "-msse2", "-mfpmath=sse"]
GENERATOR = {"leaf": "leaf", "div": "leaf", "index": "index", "calls": "calls", "stmt": "stmtexpr", "vars": "vars"}
WHOLE = {"zero": ["thumb-zero-test.py"], "jump": ["thumb-jump-test.py"], **{f"types-{s}": ["thumb-types-test.py", str(s), "120", "3"] for s in (9, 20, 23, 35)}}
ANY = "(open)"
CLANG = {"minus_zero_bits"}                                                # where GCC is wrong, as the program says: what clang prints
OURS = {"rt": None, "neg": None, "unaligned": None, "inline": "right", "pitfalls": "a9ce37928279a0ad\n512 77\nright"}      # the compiler's tests/thumb-<name>-test.c; what GCC can't compile has to say that
HEAP, STACK = 1 << 20, 1 << 18
MARK = re.compile(r"^#(\d+) begins\n(.*?)\n#\1 ends, (-?\d+)$", re.M | re.S)
# TinyCC's tests that aren't for SOS, or not for a program that holds many: arguments or more files, other processors, messages of the compiler
NOT = re.compile(r"(31|46|60|96|98|99|104|112|113|114|115|116|119|120|124|125|126|127|128|132|138|139|14[01456789]|155|157|158|159|160)_|34_|40_|73_|85_|95_|106_|101_|108_|144_")


def sh(*a, **k):
    return subprocess.run([str(x) for x in a], capture_output=True, text=True, errors="replace", **k)


def need(p, what):
    if p.returncode:
        sys.exit(f"{what}: {(p.stderr or p.stdout)[-600:]}")
    return p.stdout


def sha(b):
    return hashlib.sha256(b if isinstance(b, bytes) else Path(b).read_bytes()).hexdigest()


def plain(text):
    """Blanks at the ends of lines don't count, nor empty lines at the end."""
    return "\n".join(x.rstrip() for x in text.replace("\r", "").split("\n")).rstrip("\n")


class Work:
    heap, stack = HEAP, STACK

    def __init__(self, a):
        self.dir, self.jobs = Path(a.out).resolve(), a.jobs
        self.cc = self.dir / "cc"
        self.source = Path(os.environ.get("SOS_TINYCC") or self.cc / "source").resolve()    # as build-cc.sh takes it
        self.tests = self.source / "tests"
        self.src, self.obj, self.bin = self.dir / "tests2", self.dir / "obj", self.dir / "bin"
        self.root = self.dir / "root"

    def tools(self):
        """The compiler, the library and the board's `cc`, each made again only if something changed."""
        self.dir.mkdir(parents=True, exist_ok=True)
        for t in ("build-cc.sh", "libc.sh", "build-self.sh"):
            need(sh(SDK / "tools" / t, self.cc), t)
        if not self.tests.is_dir():
            sys.exit(f"{self.tests} isn't there: the compiler's sources must be the whole repository")

    def sources(self, seeds=None):
        """{name: source file}; the random ones are made from their seeds."""
        shutil.rmtree(self.src, ignore_errors=True)
        self.src.mkdir(parents=True)
        for d in [HARD / "corners", HARD / "found"] + [Path(x) for x in os.environ.get("EXTRA", "").split() if x]:
            for f in sorted(d.glob("*.c")):
                shutil.copy(f, self.src)
        for f in sorted((self.tests / "tests2").iterdir()):
            if f.suffix == ".h" or re.match(r"\d+_.*\.c$", f.name) and not NOT.match(f.name):
                shutil.copy(f, self.src / f.name)
        for n in OURS:
            shutil.copy(self.tests / f"thumb-{n}-test.c", self.src / f"{n}.c")
        for n, line in WHOLE.items():
            (self.src / f"{n}.c").write_text(need(sh(sys.executable, self.tests / line[0], *line[1:]), line[0]))
        for n, h in (seeds or self.seeds()).items():
            text = self.program(n)
            if h and sha(text.encode())[:16] != h:
                sys.exit(f"{n}: the generator makes another program now; choose again and run 'expect'")
            (self.src / f"{n}.c").write_text(text)
        return {f.stem: f for f in sorted(self.src.glob("*.c"))}

    @staticmethod
    def seeds():
        return dict(x.split() for x in (HARD / "random.txt").read_text().splitlines() if x and x[0] != "#")

    loaded = {}

    def program(self, name):
        kind, seed = name.split("-")
        if kind not in self.loaded:
            os.environ["DIV"] = "1" if kind == "div" else "0"       # read when the generator is loaded
            spec = importlib.util.spec_from_file_location("gen_" + kind, self.tests / f"thumb-{GENERATOR[kind]}-test.py")
            self.loaded[kind] = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(self.loaded[kind])
        text = self.loaded[kind].program(int(seed))
        return (text if isinstance(text, str) else "\n".join(text)) + "\n"

    def map(self, f, items):
        with concurrent.futures.ThreadPoolExecutor(self.jobs) as p:
            return list(p.map(f, items))

    def compile(self, name):
        """The case's object, with one name to the outside. exit() leads back to the program that holds it."""
        o = self.obj / f"{name}.o"
        p = sh(self.cc / "thumb-tcc", f"-B{self.cc}", "-nostdinc", f"-I{SDK}/libc/include", f"-I{SDK}/libc/musl/include", f"-I{self.cc}/include", "-D__SOS_SHARED__", "-w",
               "-c", f"{name}.c", "-o", o, cwd=self.src)
        if p.returncode:
            return p.stderr[-300:]
        entry = "case_" + re.sub(r"\W", "_", name)
        p = sh("arm-none-eabi-objcopy", "--redefine-sym", f"main={entry}", "--redefine-sym", "exit=case_exit", f"--keep-global-symbol={entry}", o)
        if p.returncode:
            return p.stderr[-300:]
        s = {x[0]: int(x[1]) for x in (l.split()[:2] for l in need(sh("arm-none-eabi-size", "-A", o), "size").splitlines()[2:]) if len(x) == 2 and x[1].isdigit()}
        zero = sum(v for k, v in s.items() if "bss" in k)
        return sum(v for k, v in s.items() if k in (".text", ".rodata", ".data.ro") or k.startswith((".data", ".sdata")) and "bss" not in k), zero

    def shares(self, name):
        """Whether it can use the shared library: a program that declares the library's functions itself can't."""
        return not sh(SDK / "tools/cc.sh", self.cc, "--libc", "-w", self.dir / "one.c", self.obj / f"{name}.o", "-o", self.obj / f"{name}.try").returncode

    def holders(self, sizes):
        """Which cases go into which program: first those with little data of their own, all kinds mixed, for the programs in flash."""
        order = sorted(sizes, key=lambda n: (sizes[n][1] > 20000, sha(n.encode())))
        out, code, zero = [[]], 0, 0
        for n in order:
            c, z = sizes[n]
            if out[-1] and (code + c > 330000 or zero + z > 1500000):
                out.append([])
                code = zero = 0
            out[-1].append(n)
            code, zero = code + c, zero + z
        return out

    def hold(self, item):
        k, names, forms = item
        c = self.obj / f"hold{k}.c"
        e = ["case_" + re.sub(r"\W", "_", n) for n in names]
        c.write_text("#include <stdio.h>\n#include <stdlib.h>\n#include <setjmp.h>\n" + "".join(f"int {x}(int, char **);\n" for x in e) +
                     "static int (*const all[])(int, char **) = { " + ", ".join(e) + " };\nstatic jmp_buf back; static volatile int left;\n"
                     "void case_exit(int n) { left = n; longjmp(back, 1); }\n"
                     "int main(int argc, char **argv) {\n"
                     "    static char *args[] = { \"case\", NULL };\n    volatile int from = argc > 1 ? atoi(argv[1]) : 0, to = argc > 2 ? atoi(argv[2]) : (int)(sizeof all / sizeof *all);\n"
                     "    for (volatile int i = from; i < to; i++) {\n        printf(\"#%d begins\\n\", i);\n        fflush(stdout);\n"
                     "        if (!setjmp(back)) left = all[i](1, args);\n        printf(\"\\n#%d ends, %d\\n\", i, left & 255);\n        fflush(stdout);\n    }\n    return 0;\n}\n")
        said = []
        for form, shared in (("shared", "1"), ("static", "")):
            if form not in forms:
                continue
            p = sh(SDK / "tools/cc.sh", self.cc, "--libc", "-w", f"-heap-size={HEAP}", f"-stack-size={STACK}", c, *[self.obj / f"{n}.o" for n in names], "-o", self.bin / f"{form}{k}",
                   env={**os.environ, "SOS_SHARED": shared})
            said += [p.stderr[-500:]] if p.returncode else []
        return said

    def emulator(self, program, *args, mem=8 << 20, cwd=None, limit=300):
        env = {**os.environ, "MEM": str(mem), "DCP": "1", "LIBS": str(self.root / "var/lib")}
        try:
            return sh(sys.executable, SDK / "tools/run.py", SOS, ".", program, *args, cwd=cwd or self.root, env=env, timeout=limit)
        except subprocess.TimeoutExpired:
            return subprocess.CompletedProcess([], 124, "", "no end")


def expected():
    return json.loads((HARD / "expected.json").read_text())


def verdict(want, got):
    """'' if what came is right."""
    text, rc = got
    a, b = plain(want["text"]).split("\n"), plain(text).split("\n")
    if ANY in a and len(a) == len(b):
        a = [y if x == ANY else x for x, y in zip(a, b)]
    if a == b and rc == want["rc"]:
        return ""
    k = next((i for i in range(min(len(a), len(b))) if a[i] != b[i]), min(len(a), len(b)))
    return f"line {k + 1}: {(b[k:] or ['nothing'])[0][:100]!r}, not {(a[k:] or ['nothing'])[0][:100]!r}" + (f"; returns {rc}, not {want['rc']}" if rc != want["rc"] else "")


def through(start, names, ask):
    """All cases of one program by `ask(from)` -> (output, how it ended). After a fault it goes on behind the case. Yields (name, text, rc) or (name, None, what)."""
    at = 0
    while at < len(names):
        out, how = ask(at)
        seen = at
        for m in MARK.finditer(out):
            if int(m[1]) != seen:
                break
            yield names[seen], m[2], int(m[3])
            seen += 1
        if seen < len(names):
            part = out.rsplit(f"#{seen} begins", 1)
            yield names[seen], None, f"{start}: no end ({how.strip()[-200:]}); it said {part[1][-200:]!r}" if len(part) == 2 else f"{start}: didn't begin ({how.strip()[-200:]})"
            seen += 1
        at = seen


def make_expected(w, a):
    w.tools()
    w.sources()
    made, left_out = {}, {}
    (w.dir / "pc").mkdir(exist_ok=True)

    def one(name):
        said = []
        for k, c in enumerate((["gcc", "-O0"], ["clang", "-O0"])):
            p = sh(*c, *PC, "-o", w.dir / f"pc/{name}.{k}", f"{name}.c", "-lm", cwd=w.src)
            if p.returncode:
                said.append(None)
                continue
            try:
                r = sh(w.dir / f"pc/{name}.{k}", timeout=60, stdin=subprocess.DEVNULL)
                said.append((r.stdout, r.returncode & 255))
            except subprocess.TimeoutExpired:
                said.append(None)
        gcc, clang = said
        if name in CLANG and clang:
            return name, {"text": plain(clang[0]), "rc": clang[1], "by": "clang"}, ""
        if OURS.get(name):
            return name, {"text": OURS[name], "rc": 0, "by": "the test itself"}, ""
        file = w.tests / "tests2" / (name + ".expect")
        if name[0].isdigit() and name != "117_builtins" and file.exists():
            want = re.sub(r"(?m)^.*: warning: .*\n", "", file.read_text(errors="replace"))
            m = re.search(r"\[returns (\d+)\]\s*$", want)
            rc = int(m[1]) if m else 0
            want = want[:m.start()] if m else want
            by = [n for n, s in (("gcc", gcc), ("clang", clang)) if s and plain(s[0]) == plain(want)]
            if gcc and plain(gcc[0]) == plain(want):
                rc = gcc[1]
            return name, {"text": plain(want), "rc": rc, "by": "its file" + "".join(", " + x for x in by)}, ""
        if name.startswith("types-") and gcc and clang:             # a line for each expression: where the two differ C leaves it open
            a, b = plain(gcc[0]).split("\n"), plain(clang[0]).split("\n")
            if len(a) == len(b) and (gcc[1], sum(x != y for x, y in zip(a, b)) * 10 < len(a)) == (clang[1], True):
                return name, {"text": "\n".join(x if x == y else ANY for x, y in zip(a, b)), "rc": gcc[1], "by": "gcc, clang"}, ""
        if "-" in name:                 # random: a large number made an int, or a place outside of an array, has no right result
            p = sh("clang", *PC, "-fsanitize=address,float-cast-overflow", "-o", w.dir / f"pc/{name}.s", f"{name}.c", cwd=w.src)
            if p.returncode or "runtime error" in (e := sh(w.dir / f"pc/{name}.s", timeout=120).stderr) or "AddressSanitizer" in e:
                return name, None, "the sanitizer finds something"
        if gcc is None or clang and (plain(gcc[0]), gcc[1]) != (plain(clang[0]), clang[1]):
            return name, None, "gcc can't" if gcc is None else "gcc and clang differ"
        return name, {"text": plain(gcc[0]), "rc": gcc[1], "by": "gcc" + (", clang" if clang else "")}, ""

    for name, want, why in w.map(one, sorted(f.stem for f in w.src.glob("*.c"))):
        if want:
            made[name] = want
        else:
            left_out[name] = why
    (HARD / "expected.json").write_text(json.dumps(made, indent=0, sort_keys=True) + "\n")
    print(f"{len(made)} expected, left out: {left_out}")
    only = [n for n, v in made.items() if v["by"] == "its file"]
    print(f"neither gcc nor clang says what the file of these says: {only}")


def build(w, a):
    w.tools()
    want = expected()
    have = w.sources()
    for d in (w.obj, w.bin, w.root):
        shutil.rmtree(d, ignore_errors=True)
        d.mkdir(parents=True)
    for d in os.environ.get("EXTRA", "").split():
        for f in Path(d).glob("*.expect"):
            want[f.stem] = {"text": plain(f.read_text()), "rc": 0, "by": "its file"}
    skip = [n for n in a.skip.split(",") if n]
    if unknown := set(skip) - set(have):
        sys.exit(f"--skip: no such case: {sorted(unknown)}")
    names = [n for n in have if n in want and n not in skip]
    sizes, bad = {}, {}
    for n, r in zip(names, w.map(w.compile, names)):
        (bad if isinstance(r, str) else sizes)[n] = r
    for n, r in bad.items():
        print(f"{n}: not compiled: {r.strip()}")
    (w.dir / "one.c").write_text("void case_exit(int n) { }\nint main(void) { return 0; }\n")
    shared = dict(zip(sizes, w.map(lambda n: w.shares(n), sizes)))
    groups = w.holders({n: v for n, v in sizes.items() if shared[n]})
    forms = [["shared", "static"]] * len(groups)
    groups += w.holders({n: v for n, v in sizes.items() if not shared[n]})
    forms += [["static"]] * (len(groups) - len(forms))
    for k, said in enumerate(w.map(w.hold, [(k, g, forms[k]) for k, g in enumerate(groups)])):
        if said:
            sys.exit(f"program {k} can't be linked: {said}")
    shutil.copytree(SDK / "out/card/var", w.root / "var")
    singles = [n for n in sizes if shared[n] and (HARD / "corners" / f"{n}.c").exists() or (HARD / "found" / f"{n}.c").exists()]
    rest = sorted((n for n in sizes if shared[n] and n not in singles), key=lambda n: sha(b"x" + n.encode()))
    singles += rest[:max(0, a.singles - len(singles))]
    plan = {"groups": groups, "forms": forms, "singles": sorted(singles), "want": {n: want[n] for n in sizes}, "not compiled": bad, "sos": need(sh("git", "-C", SOS, "describe", "--always", "--dirty", "--abbrev=40", "--exclude=*"), "git").strip(),
            "compiler": need(sh("git", "-C", w.source, "describe", "--always", "--dirty", "--abbrev=40", "--exclude", "*"), "git").strip(), "cc": sha(SDK / "out/cc"), "libc": sha(SDK / "out/libc.so.1"), "made": {}, "skipped": skip}
    (w.dir / "plan.json").write_text(json.dumps(plan))
    size = sum(f.stat().st_size for f in w.bin.iterdir())
    print(f"{len(sizes)} cases in {len(groups)} programs, twice ({size >> 10} KB); {len(singles)} for cc itself")


def emulate(w, a):
    """All of it in the emulator, and the files that the board's `cc` has to make."""
    plan = json.loads((w.dir / "plan.json").read_text())
    (w.root / "tests2").mkdir(exist_ok=True)
    wrong, count = [], 0

    def many(item):
        form, k = item
        ask = lambda at: (lambda p: (p.stdout, f"{p.returncode} {p.stderr}"))(w.emulator(w.bin / f"{form}{k}", at))
        return [(f"{form} {n}", verdict(plan["want"][n], (t, rc)) if t is not None else rc) for n, t, rc in through(f"{form}{k}", plan["groups"][k], ask)]

    def one(n):
        d = w.root / "tests2"
        shutil.copy(w.src / f"{n}.c", d)
        p = w.emulator(SDK / "out/cc", "-w", f"-heap-size={HEAP}", f"-stack-size={STACK}", f"tests2/{n}.c", "-o", f"tests2/{n}", mem=6 << 20)
        if p.returncode or not (d / n).exists():
            return n, None, f"cc: {p.returncode} {(p.stdout + p.stderr)[-200:]}"
        r = w.emulator(d / n)
        return n, sha(d / n), verdict(plan["want"][n], (r.stdout, r.returncode))

    for f in w.src.glob("*.h"):
        shutil.copy(f, w.root / "tests2")
    with concurrent.futures.ThreadPoolExecutor(w.jobs) as p:
        programs = p.map(many, [(f, k) for k in range(len(plan["groups"])) for f in plan["forms"][k]])
        alone = p.map(one, plan["singles"])
        for rows in programs:
            count += len(rows)
            wrong += [r for r in rows if r[1]]
        for n, h, why in alone:
            count += 1
            wrong += [(f"cc {n}", why)] if why else []
            plan["made"][n] = h
    plan["emulated"] = {"cases": count, "wrong": wrong}
    (w.dir / "plan.json").write_text(json.dumps(plan))
    for n, why in wrong:
        print(f"WRONG {n}: {why}")
    print(f"emulator: {count} results, {len(wrong)} wrong")
    return not wrong


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("what", choices=["expect", "build", "emulate", "board", "all", "compare"])
    ap.add_argument("runs", nargs="*", help="compare: two directories")
    ap.add_argument("--out", default=str(SOS / "build-hard"))
    ap.add_argument("--jobs", type=int, default=6)
    ap.add_argument("--singles", type=int, default=150, help="how many cases `cc` compiles on the board")
    ap.add_argument("--skip", default="", help="build: cases to leave out, with commas")
    ap.add_argument("--board")
    ap.add_argument("--who")
    ap.add_argument("--user", help="board: who runs the programs, a user of the board; root installs those for flash")
    ap.add_argument("--image", help="the file that was flashed, for its hash")
    ap.add_argument("--parts", default="shared,static,cc,flash")
    ap.add_argument("--minutes", type=float, default=20, help="stop then; --run goes on")
    ap.add_argument("--run", help="a run's directory: go on with it")
    a = ap.parse_args()
    if a.what in ("board", "all") and not (a.board and a.user):
        ap.error("a board run needs --board and --user")
    if a.what == "compare":
        sys.path.insert(0, str(HARD))
        from board import compare
        sys.exit(compare(*a.runs))
    w = Work(a)
    if a.what == "expect":
        make_expected(w, a)
    if a.what in ("build", "all"):
        build(w, a)
    if a.what in ("emulate", "all") and not emulate(w, a):
        sys.exit(1)
    if a.what in ("board", "all"):
        sys.path.insert(0, str(HARD))
        from board import board
        sys.exit(board(w, a, verdict, through))


if __name__ == "__main__":
    main()
