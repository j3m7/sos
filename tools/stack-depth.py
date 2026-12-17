#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# The deepest stack below a function, from GCC's call graph: compile with -fcallgraph-info=su
# (one .ci file per object: each function's frame and its calls), then
#
#   tools/stack-depth.py [--indirect BYTES] [--top N] [--root FUNC]... file.ci...
#
# For each root (default: every function nothing in the files calls), the path from it whose
# frames add up to the most, and that sum. A call to a function the files don't define counts
# as 0 bytes and is listed, as is a call through a pointer (counted as --indirect bytes, 0 by
# default); recursion is cut at the first repeat and named, as its depth isn't in the graph.
# Frames are GCC's own figures: "dynamic" ones (alloca, variable-length arrays) are flagged.
# Used for docs/design/ext4.md §9, H3 (tools/ext4-stack.sh).

import argparse
import re
import sys

NODE = re.compile(r'node: \{ title: "([^"]+)" label: "([^"]*)"')
EDGE = re.compile(r'edge: \{ sourcename: "([^"]+)" targetname: "([^"]+)"')
FRAME = re.compile(r'\\n(\d+) bytes \(([^)]*)\)')


def short(name):
    # A static function's title is "path/file.c:name": the file's base name is enough.
    if ":" in name:
        path, fn = name.rsplit(":", 1)
        return f"{path.rsplit('/', 1)[-1]}:{fn}"
    return name


def load(paths):
    frames, dynamic, calls, defined = {}, set(), {}, set()
    for path in paths:
        with open(path, encoding="utf-8", errors="replace") as f:
            text = f.read()
        for title, label in NODE.findall(text):
            m = FRAME.search(label)
            if m:
                defined.add(title)
                frames[title] = int(m.group(1))
                if "dynamic" in m.group(2):
                    dynamic.add(title)
            calls.setdefault(title, [])
        for src, dst in EDGE.findall(text):
            calls.setdefault(src, []).append(dst)
    return frames, dynamic, calls, defined


def deepest(root, frames, calls, defined, indirect, memo, recursion, missing):
    # Depth-first with the path on a stack: a function seen on the current path is recursion.
    def go(fn, path):
        if fn in path:
            recursion.add(" -> ".join(short(f) for f in path[path.index(fn):] + [fn]))
            return 0, []
        if fn in memo:
            return memo[fn]
        if fn == "__indirect_call":
            return indirect, ["(indirect call)"]
        if fn not in defined:
            missing.add(fn)
            return 0, [fn + " (not in the files)"]
        best, best_path = 0, []
        for callee in calls.get(fn, []):
            depth, sub = go(callee, path + [fn])
            if depth > best:
                best, best_path = depth, sub
        result = (frames[fn] + best, [f"{short(fn)} ({frames[fn]})"] + best_path)
        memo[fn] = result
        return result
    return go(root, [])


def main():
    ap = argparse.ArgumentParser(
        description="The deepest stack below a function, from GCC's call graph (.ci files).")
    ap.add_argument("--indirect", type=int, default=0,
                    help="bytes to count for a call through a pointer")
    ap.add_argument("--root", action="append", default=[],
                    help="a function to start from (repeatable)")
    ap.add_argument("--top", type=int, default=0, help="also list the N largest frames")
    ap.add_argument("files", nargs="+")
    args = ap.parse_args()

    frames, dynamic, calls, defined = load(args.files)
    roots = args.root
    if not roots:
        called = {c for cs in calls.values() for c in cs}
        roots = sorted(f for f in defined if f not in called)
    memo, recursion, missing = {}, set(), set()
    rows = []
    for root in roots:
        if root not in defined:
            print(f"stack-depth: no function {root} in the files", file=sys.stderr)
            return 1
        rows.append((root,) + deepest(root, frames, calls, defined, args.indirect, memo,
                                     recursion, missing))
    width = max(len(r[0]) for r in rows)
    for root, depth, path in sorted(rows, key=lambda r: -r[1]):
        print(f"{root:<{width}}  {depth:6} B  " + " -> ".join(path))
    if args.top:
        print("\nlargest frames:")
        for fn in sorted(defined, key=lambda f: -frames[f])[:args.top]:
            print(f"  {frames[fn]:6} B  {short(fn)}" + ("  (dynamic)" if fn in dynamic else ""))
    if dynamic:
        print("\ndynamic frames (alloca or variable-length arrays): " +
              ", ".join(sorted(short(f) for f in dynamic)))
    if recursion:
        print("\nrecursion (cut at the repeat; its depth isn't counted):")
        for r in sorted(recursion):
            print("  " + r)
    if missing:
        print("\ncalled but not in the files (counted as 0): " + ", ".join(sorted(missing)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
