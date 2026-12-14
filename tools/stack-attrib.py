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
import bisect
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
# A direct call, or a tail call: a branch, of any width and condition, to a function's start (not
# to a label inside one, which objdump writes <name+0x..>). bl is tried first, so "bls" (branch
# if lower or same) is a branch, not a call.
CALL = re.compile(r"\t(bl|b(?:eq|ne|cs|hs|cc|lo|mi|pl|vs|vc|hi|ls|ge|lt|gt|le|al)?(?:\.[nw])?)"
                  r"\s+[0-9a-f]+ <([^>+]+)>")
# A tail call by compare-and-branch (rare): cbz/cbnz reach only 126 bytes ahead.
CBZ = re.compile(r"\t(cbn?z)\s+\w+, [0-9a-f]+ <([^>+]+)>")
# find()'s answer when several of this image's functions could be the one asked for.
AMBIGUOUS = object()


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
        self.starts = sorted(self.syms)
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

    def candidates(self, sym, cands):
        # Of cands, those that could be the function sym names in the other image.
        return sorted(c for c in cands if base_name(c) == base_name(sym))

    def pick(self, sym, cands):
        # Of cands (this image's symbols), the one for the function sym names in the other image:
        # the same symbol, else the one clone of the same kind, else the only one of that base
        # name; None if there are none, AMBIGUOUS if no rule picks one.
        cands = [c for c in cands if base_name(c) == base_name(sym)]
        if not cands:
            return None
        if sym in cands:
            return sym
        same = [c for c in cands if clone_name(c) == clone_name(sym)]
        if len(same) == 1:
            return same[0]
        return cands[0] if len(cands) == 1 else AMBIGUOUS

    def find(self, sym):
        # This image's symbol for sym: None means no copy out of line (inlined wherever called).
        return self.pick(sym, sorted(self.by_base.get(base_name(sym), ())))

    def function_at(self, addr):
        i = bisect.bisect_right(self.starts, addr) - 1
        return self.starts[i] if i >= 0 else None

    def callees(self, host):
        # The functions host's symbols (several when it isn't settled which one it is: what any
        # of them calls) branch to directly: callee -> True if every such branch is a tail call
        # (a b, not a bl).
        out = {}
        for sym in host:
            for name, tail in self.callees_of(sym).items():
                out[name] = out.get(name, True) and tail
        return out

    def callees_of(self, sym):
        # One objdump of the whole image, once.
        if self.calls is None:
            self.calls, cur = collections.defaultdict(dict), None
            out = subprocess.run([self.args.objdump, "-d", "--no-show-raw-insn", self.elf],
                                 capture_output=True, text=True).stdout
            for line in out.splitlines():
                m = FUNC.match(line)
                if m:
                    cur = m[2]
                    continue
                m = CALL.search(line) or CBZ.search(line)
                if m and cur:
                    name = callee_name(m[2])
                    if name == cur:
                        continue                # a branch back to its own start: a loop
                    tail = m[1] != "bl"
                    self.calls[cur][name] = self.calls[cur].get(name, True) and tail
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


def indirect_call(build, ret):
    # Whether the call returning to ret (a Thumb return address) went through a register: the
    # instruction that ends at ret, decoded from its function's start (Thumb-2 instructions are 2
    # or 4 bytes, so a start in between could decode the wrong one).
    a = ret & ~1
    start = build.function_at(a - 2)
    if start is None:
        return False
    out = subprocess.run([build.args.objdump, "-d", f"--start-address=0x{start:x}",
                          f"--stop-address=0x{a:x}", build.elf],
                         capture_output=True, text=True).stdout
    for line in reversed(out.splitlines()):
        m = re.match(r"^\s*([0-9a-f]+):\t((?:[0-9a-f]{4} ?)+)\s*\t(.*)$", line)
        if m:
            size = 2 * len(m[2].split())
            ends_at_ret = int(m[1], 16) + size == a
            return ends_at_ret and re.match(r"blx\s+(r\d+|ip|lr)\b", m[3]) is not None
    return False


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
                site_fn=None, site_path=None):
    # What this call adds as Release builds the chain, and the Release function the code is in
    # after it, as (symbols, frame or None): several symbols when it isn't settled which of them
    # it is. host is the one the code was in before it (None: not known). The decision is per
    # caller, not per call site: if the Release function calls the callee anywhere, it is taken
    # as out of line here too.
    t = traced.frame(sym, path)
    t_frame = t[0] if t else None
    # What wasn't the traced frame (below the outermost call, what was open before the hooks were
    # armed; for a handler, what the exception pushed) stays. The header copies' largest frame
    # can exceed what this copy added: never below 0.
    whole = False                               # the row kept as traced, frame included
    if t_frame is not None:
        gap = max(0, add - t_frame)
    elif outermost or interrupt:
        whole = True
        # Without its traced frame, what isn't the frame here (all that was open before, or the
        # exception's registers) can't be told from it: the whole row is kept as it is.
        notes["unknown"].append(f"{sym} (no traced .su figure)")
        gap = add
    else:
        gap = 0                                 # a plain call: all it adds is its frame
    tail = False
    if outermost or interrupt or indirect:
        # Out of line in Release too, if it's there at all: the outermost call (what calls it
        # isn't in the chain), a handler (the vector table calls it), a call through a pointer.
        cands = sorted(release.by_base.get(base_name(sym), ()))
    elif host is None:
        if not notes["unresolved"]:             # else said once, for the first row
            notes["unknown"].append(f"{sym} (its caller's Release function isn't known)")
        return add, None, "?"
    else:
        callees = release.callees(host[0])
        cands = sorted(callees)
    r_sym = release.pick(sym, cands)
    if r_sym is AMBIGUOUS:
        # Several Release functions could be it: carry them all on as the host, so the calls
        # below are still looked up (in what any of them calls). Their frame, if they agree.
        cands = release.candidates(sym, cands)
        frames = {f[0] if f else None for f in (release.frame(c, path) for c in cands)}
        if len(frames) == 1 and None not in frames:
            r = frames.pop()
            if whole:
                return add, (tuple(cands), r), "?"
            return gap + r, (tuple(cands), r), None
        notes["unknown"].append(f"{sym} (one of {', '.join(cands)}, frames differ)")
        return add, (tuple(cands), None), "?"
    if not (outermost or interrupt or indirect) and r_sym is not None:
        tail = callees[r_sym]
    if r_sym is None:
        # Inlined into host (or, outermost, into a caller below the chain) in Release: no frame
        # of its own.
        if add:
            notes["gone"].append(sym)
        if outermost and site_fn:
            # The function it was called from holds it.
            cs = release.candidates(site_fn, release.by_base.get(base_name(site_fn), ()))
            if not cs:
                notes["unresolved"] = f"{sym}: {site_fn}, which calls it, isn't in the Release image"
                return gap, None, None
            r = release.frame(cs[0], site_path) if len(cs) == 1 else None
            return gap, (tuple(cs), r[0] if r else None), None
        return gap, host, None
    r = release.frame(r_sym, path)
    if r is None:
        notes["unknown"].append(f"{sym} (no Release .su figure)")
        return add, ((r_sym,), None), "?"
    if add == 0:
        notes["outofline"].append(f"{sym} ({r[0]})")
    if "dynamic" in r[1] or (t and "dynamic" in t[1]):
        notes["unknown"].append(f"{sym} (dynamic frame)")
    if whole:
        return add, ((r_sym,), r[0]), "?"     # its Release frame is in add already, as traced
    rel_add = gap + r[0]
    if tail:
        # Its caller's frame is gone before it runs: it takes that frame's place.
        if host[1] is None:
            notes["tail"].append(f"{sym} (its caller's frame not known: counted high)")
        else:
            rel_add -= host[1]
            notes["tail"].append(f"{sym} (in place of {'/'.join(host[0])}'s {host[1]})")
    return rel_add, ((r_sym,), r[0]), None


def hooked_at(traced, addr, cache={}):
    # Whether the function holding addr calls the entry hook: its calls are in the list.
    start = traced.function_at(addr)
    if start is None:
        return False
    if start not in cache:
        sym = traced.syms[start]
        cache[start] = "__cyg_profile_func_enter" in disasm(traced.args.objdump, traced.elf, sym)
    return cache[start]


def drop_stale(frames, names, traced):
    # The list can hold calls that are over: their exit never ran (a handler left another way),
    # and no later entry could tell them from its callers. A call's call site names its caller
    # (with what it is inlined in), so from the innermost call outwards the call before it must
    # be one of those; rows between are leftovers. A function inlined into another gets the
    # same call site as its host (the host's return address) at the same depth: such rows are
    # one group, checked as one. A handler can land on anything. A call site in code without the
    # hooks (newlib's malloc calling __malloc_lock, the SDK's chain of shared interrupt handlers)
    # names a caller that isn't in the list: it says nothing about the rows before. If no row is
    # the caller, it is below the chain (main), and every row before is a leftover.
    def name(fn):
        dwarf = (names.get(fn & ~1) or [("??", "")])[0][0]
        return {base_name(traced.syms.get(fn & ~1, dwarf)), base_name(dwarf)}

    keep, stale = set(), []
    i = len(frames) - 1
    while i >= 0:
        depth, _, site = frames[i]
        i0 = i
        while i0 > 0 and frames[i0 - 1][0] == depth and frames[i0 - 1][2] == site:
            i0 -= 1
        keep.update(range(i0, i + 1))
        if i0 == 0:
            break
        if site >= 0xFFFFFF00 or not hooked_at(traced, (site & ~1) - 1):
            i = i0 - 1
            continue
        callers = {base_name(f) for f, _ in names.get((site & ~1) - 1, [])}
        j = next((j for j in range(i0 - 1, -1, -1) if name(frames[j][1]) & callers), None)
        if j is None:
            stale += range(0, i0)
            break
        stale += range(j + 1, i0)
        i = j
    stale_names = [sorted(name(frames[k][1]))[0] for k in sorted(stale)]
    return [frames[k] for k in sorted(keep)], stale_names


def report(kind, head, frames, args, traced, release):
    deepest, paint, calls = int(head[2]), int(head[3]), int(head[4])
    fns = sorted({fn & ~1 for _, fn, _ in frames})
    sites = sorted({(s & ~1) - 1 for _, _, s in frames if s and s < 0xFFFFFF00})
    names = resolve(args.addr2line, args.elf, fns + sites)
    frames, stale = drop_stale(frames, names, traced)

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
            indirect = not interrupt and i > 0 and indirect_call(traced, site)
            # The function the call site is in, out of line: the last of addr2line's levels.
            site_chain = names.get((site & ~1) - 1, []) if not interrupt else []
            site_fn = site_chain[-1][0] if site_chain else None
            site_path = (traced.key_path(site_chain[-1][1].rsplit(":", 1)[0])
                         if site_chain else None)
            rel_add, host, mark = release_row(traced, release, sym, path, add, i == 0, interrupt,
                                              indirect, host, notes, site_fn, site_path)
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
    if stale:
        print("  left out, calls that were over (their exits never ran): " + ", ".join(stale))
    if rel_col:
        print(f"as Release builds the same chain: {rel_total} bytes")
        if notes["outofline"]:
            print("  inlined in the traced build, out of line in Release (its frame counted): " +
                  ", ".join(notes["outofline"]))
        if notes["gone"]:
            print("  inlined into their callers in Release (no frame of their own): " +
                  ", ".join(notes["gone"]))
        if notes["tail"]:
            print("  tail-called in Release: " + ", ".join(notes["tail"]))
        if notes["unresolved"]:
            print("  every call after the first is taken as traced, because of the first, " +
                  notes["unresolved"])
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
