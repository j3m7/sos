#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# What has become of the Plus 2 W's hot code (docs/design/code-placement.md)? The list in
# config/ld/plus2w/default_text_excludes.incl was made from a profile; the code changes under it.
#
#   tools/hot-code.py sizes ELF             each group's functions that have grown, shrunk, come or
#                                           gone since the sizes were recorded, and how many are at
#                                           another place in the cache now
#   tools/hot-code.py sizes ELF --record    record this image's sizes (hot-code.sizes beside the list)
#   tools/hot-code.py profile ELF SAMPLES...
#                                           the functions a profile finds hot that are in no group,
#                                           and those that compete for places in the cache
#
# ELF is sos.elf of a release build for the Plus 2 W; `profile` takes any board's. A SAMPLES file is
# one piece of work: lines of a core (A or B) and addresses in hex, as `sample dump` prints them (test builds with
# SOS_SAMPLER). Its samples must come from the same image as ELF.
#
# Each core is looked at by itself, without the samples in which it only waits.
#
# The cache has two places for each address modulo 8 KB, 8 bytes each (a line). Where three lines of
# hot code or more want the same two, some of them are read from flash again and again. The
# profile's last table counts the samples in all but the two hottest lines of each place. It is a hint where to
# look, not a time: an estimate from a profile once ranked link orders wrongly
# (code-placement.md §5). tools/link-orders.py measures.
#
# A report, for reading: it exits 0 whatever it finds, 1 when it can't read its input. That a listed function
# is in its group is checked at every link (cmake/hot-code.cmake).

import argparse
import bisect
import collections
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SIZES = os.path.join(ROOT, "config", "ld", "plus2w", "hot-code.sizes")
WAY, LINE, WAYS = 0x2000, 8, 2
HOT = 0.3                       # percent of the samples that make a function hot (§2)
WAITS = {"best_effort_wfe_or_timeout", "core1_main", "core1_sleep"}    # a core with nothing to do is here
FEWEST = 200                    # samples of a core at work, for its shares to say something


class Stop(Exception):
    """Why there is no report, for the person."""


def symbols(nm_text):
    """[(address, size, name)] of the functions and tables with a size, by address."""
    rows = re.findall(r"^([0-9a-f]+) ([0-9a-f]+) [tTwWrRdD] (\S+)$", nm_text, re.M)
    return sorted({(int(a, 16) & ~1, int(n, 16), name) for a, n, name in rows if int(n, 16)})


def with_assembly(syms, nm_text):
    """`syms`, and the functions without a size, as in assembly: each up to the next symbol
    (one with two entries counts as two)."""
    bare = {int(a, 16) & ~1: name for a, name in
            re.findall(r"^([0-9a-f]+) [tT] ([A-Za-z_]\w*)$", nm_text, re.M)}
    starts = sorted({a for a, _, _ in syms} | set(bare))
    ends = [a + n for a, n, _ in syms]              # by address: they don't overlap
    known = [a for a, _, _ in syms]
    out = list(syms)
    for a, after in zip(starts, starts[1:]):
        i = bisect.bisect_right(known, a) - 1
        if a in bare and not bare[a].startswith("sos_hot_") and (i < 0 or a >= ends[i]):
            out.append((a, after - a, bare[a]))
    return sorted(out)


def groups(nm_text):
    """{group: (start, end)}"""
    at = {m[2]: int(m[1], 16) for m in
          re.finditer(r"^([0-9a-f]+) \w (sos_hot_[a-z]+_(?:start|end))$", nm_text, re.M)}
    return {n[8:-6]: (a, at[n[:-6] + "_end"]) for n, a in at.items() if n.endswith("_start")}


def members(syms, span):
    """[(name, size, address)] of a group, in order; a name that comes again gets a number."""
    out, seen = [], collections.Counter()
    for a, n, name in syms:
        if span[0] <= a < span[1]:
            seen[name] += 1
            out.append((name if seen[name] == 1 else f"{name}#{seen[name]}", n, a))
    return out


def recorded(text):
    """{group: [(name, size, address)]} from the file of sizes."""
    out = {}
    for line in text.splitlines():
        if line and not line.startswith("#"):
            group, name, size, addr = line.split()
            out.setdefault(group, []).append((name, int(size), int(addr, 16)))
    return out


def record_text(now):
    lines = ["# The functions of the hot groups, their sizes and addresses, as `tools/hot-code.py sizes",
             "# ELF --record` found them: what later images are compared with (docs/design/code-placement.md)."]
    return "\n".join(lines + [f"{g} {name} {size} {addr:x}" for g, rows in now.items()
                              for name, size, addr in rows]) + "\n"


def sizes_text(before, now):
    out = []
    for g, rows in now.items():
        old = {name: (n, a) for name, n, a in before.get(g, [])}
        new = {name: (n, a) for name, n, a in rows}
        total, was = sum(n for n, _ in new.values()), sum(n for n, _ in old.values())
        moved = [name for name in new if name in old and (new[name][1] - old[name][1]) % WAY]
        out.append(f"{g}: {len(new)} functions, {total:,} bytes (recorded: {len(old)}, {was:,}); "
                   f"{len(moved)} at another place in the cache"
                   + (f", from {moved[0]} on" if moved else ""))
        for name, (n, _) in new.items():
            if name not in old:
                out.append(f"  new      {name}: {n} bytes")
            elif n != old[name][0]:
                word = "grown   " if n > old[name][0] else "smaller "
                out.append(f"  {word} {name}: {old[name][0]} to {n} bytes")
        out += [f"  gone     {name}: {n} bytes" for name, (n, _) in old.items() if name not in new]
    out += [f"{g}: the group is gone from the image" for g in before if g not in now]
    return "\n".join(out)


# --- a profile ----------------------------------------------------------------------------------

def samples(text, core="AB"):
    return [int(a, 16) & ~1 for line in
            re.findall(rf"^[{core}]((?: [0-9a-fA-F]+)+)\s*$", text, re.M) for a in line.split()]


def finder(syms):
    """pc -> the function it is in, (address, size, name). Two functions may have one name."""
    starts = [a for a, _, _ in syms]

    def find(pc):
        i = bisect.bisect_right(starts, pc) - 1
        return syms[i] if i >= 0 and pc < syms[i][0] + syms[i][1] else (pc & ~0xff, 0, f"({pc & ~0xff:#x})")
    return find


def in_flash(pc):
    return pc >> 24 == 0x10


def profile(syms, spans, pcs):
    """(hot functions in flash outside every group: [(percent, function)], the functions that want
    the same places, with the samples beyond each place's two hottest lines: [(percent, names)],
    percent of samples in flash) of one piece of work."""
    find, total = finder(syms), len(pcs)
    share = collections.Counter(find(pc) for pc in pcs if in_flash(pc))
    lines = collections.defaultdict(collections.Counter)
    inside = collections.defaultdict(collections.Counter)       # a line can hold two functions' ends
    for pc in pcs:
        if in_flash(pc):
            lines[pc % WAY // LINE][pc // LINE] += 1
            inside[pc // LINE][find(pc)[2]] += 1
    crowd = collections.Counter()
    for want in lines.values():
        if len(want) > WAYS:
            ranked = want.most_common()
            names = tuple(sorted({inside[line].most_common(1)[0][0] for line, _ in ranked[:WAYS + 1]}))
            crowd[names] += sum(n for _, n in ranked[WAYS:])
    return ([(100 * n / total, f) for f, n in share.most_common()
             if 100 * n / total >= HOT and not any(a <= f[0] < b for a, b in spans.values())],
            [(100 * n / total, names) for names, n in crowd.most_common()],
            100 * sum(share.values()) / total)


def profile_text(syms, spans, works, top):
    """`works`: {name of the work: its samples}"""
    out, worst, find, looked = [], {}, finder(syms), 0
    for work, every in works.items():
        pcs = [pc for pc in every if find(pc)[2] not in WAITS]
        if len(pcs) < FEWEST:
            out.append(f"{work}: at work in {len(pcs)} of {len(every)} samples: too few")
            continue
        looked += 1
        outside, crowd, flash = profile(syms, spans, pcs)
        for pct, f in outside:
            worst.setdefault(f, []).append((pct, work))
        out.append(f"{work}: at work in {len(pcs)} of {len(every)} samples, {flash:.0f} % of them in flash; "
                   f"{sum(p for p, _ in crowd):.1f} % beyond the two hottest lines of their place")
        out += [f"  {p:5.1f} %  {', '.join(names)}" for p, names in crowd[:top] if p >= HOT]
    if not looked:
        out.append("nothing to say about hot code: too few samples")
    elif spans:
        out.append(f"hot and in no group ({HOT} % of a core's work or more): "
                   + ("none" if not worst else ""))
        ranked = sorted(worst.items(), key=lambda x: -max(x[1])[0])
        for (_, size, name), seen in ranked[:4 * top]:
            pct, work = max(seen)
            out.append(f"  {pct:5.1f} %  {name}, {size} bytes ({work}"
                       + (f" and {len(seen) - 1} more)" if len(seen) > 1 else ")"))
        if len(ranked) > 4 * top:
            out.append(f"  ... and {len(ranked) - 4 * top} more")
    else:
        out.append("this image has no hot groups")
    return "\n".join(out)


def read(path):
    try:
        with open(path) as f:
            return f.read()
    except OSError as e:
        raise Stop(str(e)) from e


def read_nm(a):
    p = subprocess.run([a.nm, "-S", a.elf], capture_output=True, text=True)
    if p.returncode or not p.stdout:
        raise Stop(f"{a.elf}: {p.stderr.strip() or 'no symbols'}")
    return p.stdout


def cmd_sizes(a):
    text = read_nm(a)
    syms = with_assembly(symbols(text), text)
    now = {g: members(syms, span) for g, span in groups(text).items()}
    if not now:
        raise Stop(f"{a.elf} has no hot groups: is it a build for the Plus 2 W?")
    if a.record:
        with open(SIZES, "w") as f:
            f.write(record_text(now))
        print(f"recorded: {', '.join(f'{g} {len(r)} functions' for g, r in now.items())}")
    else:
        print(sizes_text(recorded(read(SIZES)), now))


def cmd_profile(a):
    text = read_nm(a)
    works = {}
    short = [os.path.splitext(os.path.basename(p))[0] for p in a.samples]
    for p, name in zip(a.samples, short):
        both, name = read(p), name if short.count(name) == 1 else p
        cores = {f"{name}, core {i}": samples(both, c) for i, c in enumerate("AB")}
        if not any(cores.values()):
            raise Stop(f"no samples in {p}")
        works.update({w: pcs for w, pcs in cores.items() if pcs})
    print(profile_text(with_assembly(symbols(text), text), groups(text), works, a.top))


def main():
    p = argparse.ArgumentParser(description="The hot code of an image "
                                "(docs/design/code-placement.md).")
    p.add_argument("--nm", default="arm-none-eabi-nm")
    sub = p.add_subparsers(dest="cmd", required=True)
    s = sub.add_parser("sizes", help="the groups' functions against the recorded sizes")
    s.add_argument("--record", action="store_true", help="record this image's sizes")
    q = sub.add_parser("profile", help="hot code outside the groups, and what competes")
    q.add_argument("--top", type=int, default=8, help="rows of competing functions for each file, and four times as many hot ones (default 8)")
    for x in (s, q):
        x.add_argument("elf", help="sos.elf")
    q.add_argument("samples", nargs="+", help="a profile's samples")
    a = p.parse_args()
    try:
        {"sizes": cmd_sizes, "profile": cmd_profile}[a.cmd](a)
    except Stop as e:
        print(f"hot-code: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
