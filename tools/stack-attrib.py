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


def load_su(build_dir):
    # (file's base name, function) -> (bytes, kind); a name alone where it's unique.
    by_file, by_name = {}, collections.defaultdict(set)
    for root, _, files in os.walk(build_dir):
        for f in files:
            if not f.endswith(".su"):
                continue
            with open(os.path.join(root, f), encoding="utf-8", errors="replace") as fh:
                for line in fh:
                    m = SU.match(line)
                    if m:
                        key = (os.path.basename(m[1]), m[2])
                        by_file[key] = (int(m[3]), m[4])
                        by_name[m[2]].add(key)
    if not by_file:
        sys.exit(f"stack-attrib: no .su files under {build_dir}: configure it with "
                 "-DSOS_STACK_USAGE=ON")
    return by_file, by_name


def su_frame(su, name, path):
    by_file, by_name = su
    key = (os.path.basename(path.split(":")[0]), name)
    if key in by_file:
        return by_file[key]
    if len(by_name.get(name, ())) == 1:
        return by_file[next(iter(by_name[name]))]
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


def report(kind, head, frames, args, traced_su, release_su):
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
    prev, rel_total, unknown, last = None, None, [], None
    for depth, fn, site in frames:
        add = None if prev is None else depth - prev
        prev = depth
        fname, fpath = (names.get(fn & ~1) or [("??", "")])[0]
        last = fname
        rel = ""
        if rel_col:
            if add is None:
                rel_total = depth                 # what was open before the hooks were armed
            elif add == 0:
                rel = "+0"                        # inlined: no frame of its own
            else:
                t, r = su_frame(traced_su, fname, fpath), su_frame(release_su, fname, fpath)
                if t is None:
                    unknown.append(fname)
                    rel_add = add
                else:
                    # What isn't the frame (the registers an exception pushes) stays as it is; a
                    # function inlined away in Release has no frame there.
                    rel_add = add - t[0] + (r[0] if r else 0)
                    if "dynamic" in t[1] or (r and "dynamic" in r[1]):
                        unknown.append(fname + " (dynamic frame)")
                rel = f"{rel_add:+d}"
                rel_total += rel_add
        if site >= 0xFFFFFF00:
            where = f"interrupt entry, EXC_RETURN 0x{site:08x}"
        else:
            chain = names.get((site & ~1) - 1, [])
            # Innermost first: the call itself, then the functions it was inlined into.
            where = " in ".join(f"{f} {os.path.basename(l)}" for f, l in chain) or f"0x{site:08x}"
        print(f"{depth:5} {'' if add is None else f'{add:+d}':>5}" +
              (f" {rel:>5}" if rel_col else "") + f"  {fname}  ({where})")
    if rel_col:
        print(f"as Release builds the same chain: {rel_total} bytes")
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

    traced_su = release_su = None
    if args.release:
        traced_su = load_su(os.path.dirname(os.path.abspath(args.elf)))
        release_su = load_su(args.release)
    for kind in ("any", "thread"):
        if kind in traces:
            report(kind, *traces[kind], args, traced_su, release_su)
        elif kind == "thread" and same:
            print("deepest entry with no interrupt active: the same (no interrupt was active at "
                  "the deepest point)")
        if kind == "any":
            print()


if __name__ == "__main__":
    main()
