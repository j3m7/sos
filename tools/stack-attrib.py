#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Names the call chains at core 0's stack peak, from `mem stack trace` on an image built with
# -DSOS_STACK_TRACE=ON (src/core/stackmon.h):
#
#   tools/stack-attrib.py [--release DIR] [--addr2line TOOL] [--objdump TOOL] ELF < trace.txt
#
# ELF is the traced image's own sos.elf, in its build directory. The input is the command's output
# as the console or SSH printed it (other lines are skipped): two chains, the deepest entry ("any")
# and the deepest with no interrupt active ("thread"). For each call, outermost first: the stack
# in use once it was entered, what its frame added to its caller's, the function, and where it was
# called from. A call whose return address is an EXC_RETURN value is an interrupt handler's: what
# it adds includes the registers the hardware pushed.
#
# Below each chain: the functions without the hooks (newlib, libgcc) that its innermost call
# calls, which is where the paint peak's extra bytes usually are.
#
# --release DIR: a build directory of the same commit without the option, configured with
# -DSOS_STACK_USAGE=ON. Every frame of the chain is then also given as Release builds
# it: the traced build's frames are larger (each function calls the hooks, so no function is a
# leaf), and unevenly, so on a near tie the trace build can find another chain deepest than
# Release would. The traced build writes its own .su files (CMakeLists.txt, SOS_STACK_TRACE).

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
BL = re.compile(r"\bbl\s+[0-9a-f]+ <([^>+]+)>")


def resolve(tool, elf, addrs):
    # One addr2line run for all of them. With -a each answer starts with the address; with -i an
    # address inside inlined code gives one function/location pair per level, innermost first.
    if not addrs:
        return {}
    out = subprocess.run([tool, "-e", elf, "-a", "-f", "-i"] + [f"0x{a:x}" for a in addrs],
                         check=True, capture_output=True, text=True).stdout.splitlines()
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


def load_syms(tool, elf):
    # Function address -> the ELF's symbol: GCC's clones keep their suffix there
    # (foo.constprop.0), as in the .su files, where DWARF (addr2line) says foo.
    syms = {}
    out = subprocess.run([tool, elf], check=True, capture_output=True, text=True).stdout
    for line in out.splitlines():
        p = line.split()
        if len(p) == 3 and p[1] in "tTwW":
            syms.setdefault(int(p[0], 16) & ~1, p[2])
    return syms


def base_name(sym):
    return sym.split(".", 1)[0]         # foo.isra.0.constprop.0 -> foo


def clone_name(sym):
    # The ELF numbers its clones (foo.constprop.0), the .su files don't (foo.constprop).
    return re.sub(r"\.\d+(?=\.|$)", "", sym)


def load_su(build_dir):
    # (source's full path, symbol) -> (bytes, kind); the paths are the compiler's, relative to
    # the build directory, made absolute without resolving links, as addr2line gives them.
    by_key, by_sym, by_base = {}, collections.defaultdict(set), collections.defaultdict(set)
    build_dir = os.path.abspath(build_dir)      # lexically: a build directory is often a link
    for root, _, files in os.walk(build_dir):
        for f in files:
            if not f.endswith(".su"):
                continue
            with open(os.path.join(root, f), encoding="utf-8", errors="replace") as fh:
                for line in fh:
                    m = SU.match(line)
                    if m:
                        key = (os.path.normpath(os.path.join(build_dir, m[1])), clone_name(m[2]))
                        # A function in a header has one copy per file that uses it: the
                        # largest frame of them.
                        frame = (int(m[3]), m[4])
                        if key not in by_key or frame[0] > by_key[key][0]:
                            by_key[key] = frame
                        by_sym[key[1]].add(key)
                        by_base[(key[0], base_name(m[2]))].add(key)
                        by_base[(None, base_name(m[2]))].add(key)
    if not by_key:
        sys.exit(f"stack-attrib: no .su files under {build_dir}: configure it with "
                 "-DSOS_STACK_USAGE=ON")
    return by_key, by_sym, by_base


def su_frame(su, sym, path):
    # The frame of symbol sym, defined in path, or None. The other build may have cloned the
    # function another way (foo in one, foo.constprop.0 in the other): then the one function of
    # that name in that file, or in the whole image.
    by_key, by_sym, by_base = su
    path = os.path.normpath(path) if path else None
    sym = clone_name(sym)
    if (path, sym) in by_key:
        return by_key[(path, sym)]
    for keys in (by_base.get((path, base_name(sym)), ()), by_sym.get(sym, ()),
                 by_base.get((None, base_name(sym)), ())):
        if len(keys) == 1:
            return by_key[next(iter(keys))]
    return None


def disasm(tool, elf, sym):
    return subprocess.run([tool, "-d", "--no-show-raw-insn", f"--disassemble={sym}", elf],
                          capture_output=True, text=True).stdout


def unhooked_callees(tool, elf, fn_name):
    # The functions fn_name calls directly that don't call the entry hook: newlib's, libgcc's.
    seen, out = set(), []
    for target in BL.findall(disasm(tool, elf, fn_name)):
        name = target
        if name.endswith("_veneer"):            # a long branch: the function is the veneer's
            name = name[2:-len("_veneer")]
        if name in seen or name.startswith("__cyg_profile_func_"):
            continue
        seen.add(name)
        if "__cyg_profile_func_enter" not in disasm(tool, elf, name):
            out.append(name)
    return out


def report(kind, head, frames, args, syms, traced_su, release_su):
    deepest, paint, calls = int(head[2]), int(head[3]), int(head[4])
    fns = sorted({fn & ~1 for _, fn, _ in frames})
    sites = sorted({(s & ~1) - 1 for _, _, s in frames if s and s < 0xFFFFFF00})
    names = resolve(args.addr2line, args.elf, fns + sites)

    title = "deepest entry" if kind == "any" else "deepest entry with no interrupt active"
    print(f"{title}: {deepest} bytes; paint peak {paint}", end="")
    print(f" ({paint - deepest} deeper: code without the hooks, or the hooks' own frames)"
          if paint > deepest else "")
    rel_col = release_su is not None
    print(f"{'depth':>5} {'+':>5}" + (f" {'rel +':>5}" if rel_col else "") +
          "  function  (called from)")
    prev, rel_total, unknown, inlined, gone, last = None, None, [], [], [], None
    outermost = True
    for depth, fn, site in frames:
        add = depth if prev is None else depth - prev
        prev = depth
        dwarf = names.get(fn & ~1) or [("??", "")]
        # The ELF's symbol (a clone's suffix included) for the lookups; DWARF's name if none.
        sym = syms.get(fn & ~1, dwarf[0][0])
        fpath = dwarf[0][1].rsplit(":", 1)[0]
        last = sym
        rel = ""
        if rel_col:
            r = su_frame(release_su, sym, fpath)
            if add == 0:
                # Inlined into its caller here, so no frame of its own. If Release has it out of
                # line, it may have a frame there that this chain doesn't count.
                rel = "+0"
                if r and r[0]:
                    rel = "+0?"
                    inlined.append(f"{sym} ({r[0]})")
                rel_add = 0
            else:
                t = su_frame(traced_su, sym, fpath)
                if t is None:
                    unknown.append(sym)
                    rel_add = add
                else:
                    # What isn't the frame stays as it is: below the outermost call, what was
                    # open before the hooks were armed; for a handler, the registers the
                    # exception pushed. A function inlined away in Release has no frame there.
                    rel_add = add - t[0] + (r[0] if r else 0)
                    if r is None:
                        gone.append(sym)
                    if "dynamic" in t[1] or (r and "dynamic" in r[1]):
                        unknown.append(sym + " (dynamic frame)")
            rel = rel or f"{rel_add:+d}"
            rel_total = rel_add if rel_total is None else rel_total + rel_add
        if site >= 0xFFFFFF00:
            where = f"interrupt entry, EXC_RETURN 0x{site:08x}"
        else:
            chain = names.get((site & ~1) - 1, [])
            # Innermost first: the call itself, then the functions it was inlined into.
            where = " in ".join(f"{f} {os.path.basename(l)}" for f, l in chain) or f"0x{site:08x}"
        # The outermost call's "+" would be everything below it: left blank.
        plus = "" if outermost else f"{add:+d}"
        outermost = False
        print(f"{depth:5} {plus:>5}" + (f" {rel:>5}" if rel_col else "") + f"  {sym}  ({where})")
    if rel_col:
        print(f"as Release builds the same chain: {rel_total} bytes")
        if inlined:
            print("  inlined here but out of line in Release, maybe with a frame there (not "
                  "counted): " + ", ".join(inlined))
        if gone:
            print("  inlined into their callers in Release, so counted there or not at all: " +
                  ", ".join(gone))
        if unknown:
            print("  frames taken as traced (not in the .su files): " + ", ".join(unknown))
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
                         "-DSOS_STACK_USAGE=ON: frames as Release builds them")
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

    syms = load_syms(args.nm, args.elf)
    traced_su = release_su = None
    if args.release:
        traced_su = load_su(os.path.dirname(os.path.abspath(args.elf)))
        release_su = load_su(args.release)
    for kind in ("any", "thread"):
        if kind in traces:
            report(kind, *traces[kind], args, syms, traced_su, release_su)
        elif kind == "thread" and same:
            print("deepest entry with no interrupt active: the same (no interrupt was active at "
                  "the deepest point)")
        if kind == "any":
            print()


if __name__ == "__main__":
    main()
