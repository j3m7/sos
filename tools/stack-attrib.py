#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Names the call chains at core 0's stack peak, from `mem stack trace` on an image built with
# -DSOS_STACK_TRACE=ON (src/core/stackmon.h):
#
#   tools/stack-attrib.py [--release DIR] [--addr2line T] [--objdump T] [--nm T] ELF < trace.txt
#
# ELF is the traced image's own sos.elf, in its build directory. The input is the command's output
# as the console or SSH printed it (other lines are skipped): two chains, the deepest entry ("any")
# and the deepest with no interrupt active ("thread"). For each call, outermost first: the stack
# in use once it was entered, what its frame added to its caller's, the function (the ELF's
# symbol: a clone keeps its suffix, foo.constprop.0), and where it was called from. A call whose
# return address is an EXC_RETURN value is an interrupt handler's: what it adds includes the
# registers the hardware pushed.
#
# Below each chain: the functions without the hooks (newlib, libgcc) that its innermost call
# calls, which is where the paint peak's extra bytes usually are.
#
# --release DIR: a build directory of the same commit without the option, configured with
# -DSOS_STACK_USAGE=ON, its sos.elf built. The chain is then also given as Release builds it:
# the traced build's frames are larger (each function calls the hooks, so no function is a
# leaf), and unevenly, so on a near tie the trace build can find another chain deepest than
# Release would. Call by call, the Release image says whether the callee is out of line there:
# a direct call to it (or to a clone of it) from the Release function the code is in, or a call
# through a pointer in the traced image. Then its frame is Release's (.su); otherwise it was
# inlined into that function in Release and adds nothing. A frame Release has no .su figure for
# is kept as traced and named. The traced build writes its own .su files (SOS_STACK_TRACE).

import argparse
import collections
import os
import re
import subprocess
import sys

HEAD = re.compile(r"stack trace, (any|thread): (\d+) bytes deepest instrumented \(paint peak (\d+)\); "
                  r"(\d+) calls")
SAME = re.compile(r"stack trace, thread: the same")
FRAME = re.compile(r"^\s*(\d+) 0x([0-9a-fA-F]{8}) 0x([0-9a-fA-F]{8})\s*$")
SU = re.compile(r"^(.*?):\d+:\d+:(\S+)\t(\d+)\t(\S+)")
FUNC = re.compile(r"^([0-9a-f]+) <([^>]+)>:$")
# A direct call, or a tail call (a branch to a function's start, not to a label inside one).
CALL = re.compile(r"\t(bl|b\.w|b)\s+[0-9a-f]+ <([^>+]+)>")


def run(cmd):
    return subprocess.run(cmd, check=True, capture_output=True, text=True).stdout


def base_name(sym):
    return sym.split(".", 1)[0]         # foo.isra.0.constprop.0 -> foo


def clone_name(sym):
    # The ELF numbers its clones (foo.constprop.0), the .su files don't (foo.constprop), so two
    # clones of one kind (foo.constprop.0 and .1) are one name here: the larger frame of them.
    return re.sub(r"\.\d+(?=\.|$)", "", sym)


def callee_name(target):
    # A long branch goes through a veneer; the function is the veneer's.
    if target.endswith("_veneer") and target.startswith("__"):
        return target[2:-len("_veneer")]
    return target


class Build:
    def __init__(self, build_dir, args, want_su):
        self.dir = os.path.abspath(build_dir)       # lexically: a build directory is often a link
        self.elf = os.path.join(self.dir, "sos.elf")
        self.home = self.dir
        cache = os.path.join(self.dir, "CMakeCache.txt")
        if os.path.exists(cache):
            with open(cache, encoding="utf-8", errors="replace") as f:
                for line in f:
                    if line.startswith("CMAKE_HOME_DIRECTORY:"):
                        self.home = os.path.normpath(line.split("=", 1)[1].strip())
        self.args = args
        self.syms, self.by_base = {}, collections.defaultdict(set)
        for line in run([args.nm, self.elf]).splitlines():
            p = line.split()
            if len(p) == 3 and p[1] in "tTwW":
                self.syms.setdefault(int(p[0], 16) & ~1, p[2])
                self.by_base[base_name(p[2])].add(p[2])
        self.calls = None
        if want_su:
            self.load_su()

    def key_path(self, path):
        # The source's path as both builds can agree on it, whatever their checkouts: relative to
        # the source tree when it's in it; absolute otherwise (a dependency outside it).
        path = os.path.normpath(path)
        rel = os.path.relpath(path, self.home)
        return path if rel.startswith("..") else rel

    def load_su(self):
        self.su = {}
        self.su_sym, self.su_base = collections.defaultdict(set), collections.defaultdict(set)
        for root, _, files in os.walk(self.dir):
            for f in files:
                if not f.endswith(".su"):
                    continue
                with open(os.path.join(root, f), encoding="utf-8", errors="replace") as fh:
                    for line in fh:
                        m = SU.match(line)
                        if not m:
                            continue
                        key = (self.key_path(os.path.join(self.dir, m[1])), clone_name(m[2]))
                        # A function in a header has one copy per file that uses it: the
                        # largest frame of them.
                        frame = (int(m[3]), m[4])
                        if key not in self.su or frame[0] > self.su[key][0]:
                            self.su[key] = frame
                        self.su_sym[key[1]].add(key)
                        self.su_base[(key[0], base_name(m[2]))].add(key)
        if not self.su:
            sys.exit(f"stack-attrib: no .su files under {self.dir}: configure it with "
                     "-DSOS_STACK_USAGE=ON")

    def frame(self, sym, path):
        # The .su figure for symbol sym, defined in path (a key_path), or None.
        sym = clone_name(sym)
        if (path, sym) in self.su:
            return self.su[(path, sym)]
        # The one function of that base name in that file (the other build split it another
        # way: foo.part in one, foo in the other), then the one of that name in the image.
        for keys in (self.su_base.get((path, base_name(sym)), ()), self.su_sym.get(sym, ())):
            if len(keys) == 1:
                return self.su[next(iter(keys))]
        return None

    def find(self, sym):
        # This image's symbol for the function sym names in the other one, or None (no copy out
        # of line: inlined wherever it is called).
        cands = self.by_base.get(base_name(sym), set())
        if sym in cands:
            return sym
        same = [c for c in cands if clone_name(c) == clone_name(sym)]
        if len(same) == 1:
            return same[0]
        return next(iter(cands)) if len(cands) == 1 else None

    def callees(self, sym):
        # The functions sym calls directly (or tail-calls): one objdump of the whole image, once.
        if self.calls is None:
            self.calls, cur = collections.defaultdict(dict), None
            out = subprocess.run([self.args.objdump, "-d", "--no-show-raw-insn", self.elf],
                                 capture_output=True, text=True).stdout
            for line in out.splitlines():
                m = FUNC.match(line)
                if m:
                    cur = m[2]
                    continue
                m = CALL.search(line)
                if m and cur:
                    name = callee_name(m[2])
                    self.calls[cur].setdefault(name, m[1] != "bl")    # True: a tail call
        return self.calls.get(sym, {})


def resolve(tool, elf, addrs):
    # One addr2line run for all of them. With -a each answer starts with the address; with -i an
    # address inside inlined code gives one function/location pair per level, innermost first.
    if not addrs:
        return {}
    out = run([tool, "-e", elf, "-a", "-f", "-i"] + [f"0x{a:x}" for a in addrs]).splitlines()
    names, cur, fn = {}, None, None
    for line in out:
        if re.fullmatch(r"0x[0-9a-fA-F]+", line):
            cur, fn = int(line, 16), None
            names[cur] = []
        elif fn is None:
            fn = line
        else:
            loc = re.sub(r" \(discriminator \d+\)", "", line)
            names[cur].append((fn, loc))
            fn = None
    return names


def disasm(tool, elf, sym):
    return subprocess.run([tool, "-d", "--no-show-raw-insn", f"--disassemble={sym}", elf],
                          capture_output=True, text=True).stdout


def indirect_call(tool, elf, ret):
    # Whether the call returning to ret (a Thumb return address) went through a register.
    a = (ret & ~1)
    out = subprocess.run([tool, "-d", "--no-show-raw-insn", f"--start-address=0x{a - 4:x}",
                          f"--stop-address=0x{a:x}", elf], capture_output=True, text=True).stdout
    insns = [ln for ln in out.splitlines() if re.match(r"^\s*[0-9a-f]+:\t", ln)]
    return bool(insns) and re.search(r"\tblx\s+r\d+|\tblx\s+(ip|lr)", insns[-1]) is not None


def unhooked_callees(tool, elf, fn_name):
    # The functions fn_name calls directly that don't call the entry hook: newlib's, libgcc's.
    seen, out = set(), []
    for _, target in CALL.findall(disasm(tool, elf, fn_name)):
        name = callee_name(target)
        if name in seen or name.startswith("__cyg_profile_func_") or name == fn_name:
            continue
        seen.add(name)
        if "__cyg_profile_func_enter" not in disasm(tool, elf, name):
            out.append(name)
    return out


def release_row(traced, release, sym, path, add, outermost, interrupt, indirect, host, notes,
                site_fn=None):
    # What this call adds as Release builds the chain, and the Release function the code is in
    # after it. host is the Release function the code was in before it (None: not known).
    t = traced.frame(sym, path)
    t_frame = t[0] if t else None
    if outermost or interrupt or indirect:
        # Out of line in Release too, if it's there at all: the outermost call (what calls it
        # isn't in the chain), a handler (the vector table calls it), a call through a pointer.
        r_sym = release.find(sym)
    elif host is None:
        notes["unknown"].append(f"{sym} (its caller's Release function isn't known)")
        return add, None, "?"
    else:
        r_sym = next((c for c in release.callees(host) if base_name(c) == base_name(sym)), None)
        if r_sym and release.callees(host)[r_sym]:
            notes["tail"].append(sym)
    if r_sym is None:
        # Inlined into host (or, outermost, into a caller below the chain) in Release: no frame
        # of its own. What wasn't the traced frame (below the outermost call, what was open
        # before the hooks were armed; for a handler, what the exception pushed) stays.
        gap = max(0, add - t_frame) if t_frame is not None else 0
        if add:
            notes["gone"].append(sym)
        if outermost and site_fn:
            host = release.find(site_fn)        # the function it was called from holds it
        return gap, host, None
    r = release.frame(r_sym, path)
    if r is None:
        notes["unknown"].append(f"{sym} (no Release .su figure)")
        return add, r_sym, "?"
    if add == 0:
        notes["outofline"].append(f"{sym} ({r[0]})")
    if "dynamic" in r[1] or (t and "dynamic" in t[1]):
        notes["unknown"].append(f"{sym} (dynamic frame)")
    gap = max(0, add - t_frame) if t_frame is not None else 0
    return gap + r[0], r_sym, None


def report(kind, head, frames, args, traced, release):
    deepest, paint, calls = int(head[2]), int(head[3]), int(head[4])
    fns = sorted({fn & ~1 for _, fn, _ in frames})
    sites = sorted({(s & ~1) - 1 for _, _, s in frames if s and s < 0xFFFFFF00})
    names = resolve(args.addr2line, args.elf, fns + sites)

    title = "deepest entry" if kind == "any" else "deepest entry with no interrupt active"
    print(f"{title}: {deepest} bytes; paint peak {paint}", end="")
    print(f" ({paint - deepest} deeper: code without the hooks, or the hooks' own frames)"
          if paint > deepest else "")
    rel_col = release is not None
    print(f"{'depth':>5} {'+':>5}" + (f" {'rel +':>5}" if rel_col else "") +
          "  function  (called from)")
    prev, rel_total, host, last = None, 0, None, None
    notes = collections.defaultdict(list)
    for i, (depth, fn, site) in enumerate(frames):
        add = depth if prev is None else depth - prev
        prev = depth
        dwarf = names.get(fn & ~1) or [("??", "")]
        sym = traced.syms.get(fn & ~1, dwarf[0][0])      # the ELF's symbol, clone suffix kept
        path = traced.key_path(dwarf[0][1].rsplit(":", 1)[0]) if dwarf[0][1] else None
        last = sym
        interrupt = site >= 0xFFFFFF00
        rel = ""
        if rel_col:
            indirect = not interrupt and i > 0 and indirect_call(args.objdump, args.elf, site)
            # The function the call site is in, out of line: the last of addr2line's levels.
            site_chain = names.get((site & ~1) - 1, []) if not interrupt else []
            site_fn = site_chain[-1][0] if site_chain else None
            rel_add, host, mark = release_row(traced, release, sym, path, add, i == 0, interrupt,
                                              indirect, host, notes, site_fn)
            rel = f"{rel_add:+d}" + (mark or "")
            rel_total += rel_add
        if interrupt:
            where = f"interrupt entry, EXC_RETURN 0x{site:08x}"
        else:
            chain = names.get((site & ~1) - 1, [])
            # Innermost first: the call itself, then the functions it was inlined into.
            where = " in ".join(f"{f} {os.path.basename(l)}" for f, l in chain) or f"0x{site:08x}"
        # The outermost call's "+" would be everything below it: left blank.
        plus = "" if i == 0 else f"{add:+d}"
        print(f"{depth:5} {plus:>5}" + (f" {rel:>5}" if rel_col else "") + f"  {sym}  ({where})")
    if rel_col:
        print(f"as Release builds the same chain: {rel_total} bytes")
        if notes["outofline"]:
            print("  inlined in the traced build, out of line in Release (its frame counted): " +
                  ", ".join(notes["outofline"]))
        if notes["gone"]:
            print("  inlined into their callers in Release (no frame of their own): " +
                  ", ".join(notes["gone"]))
        if notes["tail"]:
            print("  tail-called in Release (the caller's frame is gone by then: counted as a "
                  "call, so the figure is high): " + ", ".join(notes["tail"]))
        if notes["unknown"]:
            print("  taken as traced (?): " + ", ".join(notes["unknown"]))
    if last and last != "??":
        callees = unhooked_callees(args.objdump, args.elf, last)
        if callees:
            print(f"{last} calls, without the hooks: " + ", ".join(callees))
    if len(frames) != calls:
        print(f"stack-attrib: {calls} calls announced, {len(frames)} read: the output was cut",
              file=sys.stderr)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("elf", help="the traced image's sos.elf, in its build directory")
    ap.add_argument("--release", metavar="DIR",
                    help="a build directory without the option, configured with "
                         "-DSOS_STACK_USAGE=ON: the chain as Release builds it")
    ap.add_argument("--addr2line", default="arm-none-eabi-addr2line")
    ap.add_argument("--objdump", default="arm-none-eabi-objdump")
    ap.add_argument("--nm", default="arm-none-eabi-nm")
    args = ap.parse_args()

    traces, cur, same = {}, None, False
    for line in sys.stdin:
        line = line.replace("\r", "")
        m = HEAD.search(line)
        if m:
            cur = m[1]
            traces[cur] = (m, [])                   # the last trace of each kind wins
            same = same and cur != "thread"
            continue
        if SAME.search(line):
            same, cur = True, None
            continue
        m = FRAME.match(line)
        if m and cur:
            traces[cur][1].append((int(m[1]), int(m[2], 16), int(m[3], 16)))
    if not traces:
        sys.exit("stack-attrib: no `mem stack trace` output on stdin")

    traced = Build(os.path.dirname(os.path.abspath(args.elf)), args, bool(args.release))
    traced.elf = os.path.abspath(args.elf)
    release = Build(args.release, args, True) if args.release else None
    for kind in ("any", "thread"):
        if kind in traces:
            report(kind, *traces[kind], args, traced, release)
        elif kind == "thread" and same:
            print("deepest entry with no interrupt active: the same (no interrupt was active at "
                  "the deepest point)")
        if kind == "any":
            print()


if __name__ == "__main__":
    main()
