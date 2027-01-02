#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Messages kept out of a command's output (docs/design/binary-pipes.md §5, #369): a usage line
# or a command's own error goes to shell_eprintf(), never shell_printf(), which writes into the
# pipe or the `>` file when the output is redirected. Two rules, on src/ and pkg:
#
#   A. shell_printf(sh, "usage: ...") anywhere.
#   B. shell_printf(sh, "<name>: ...") in the handler of command <name> (from the shell_cmd_t
#      tables) or in any function of the same file that it calls, directly or not.
#
# A hit that is right as it is goes in tools/lint-messages.allow, with why (the pipeline was
# refused before any data flows, a full-screen command that is never piped, ...). Review checks
# each new entry. An allow-list entry that matches nothing any more is reported too.
#
#   tools/lint-messages.py [<checkout>]      (`just lint`, ctest lint_messages)
#
# Exits 0 when clean, 1 listing the hits and stale entries, 2 on a bad allow-list.

import glob
import os
import re
import sys

root = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(__file__), "..")
os.chdir(root)

files = {f: open(f, encoding="utf-8", errors="replace").read()
         for f in sorted(glob.glob("src/**/*.c", recursive=True) + glob.glob("apps/base/pkg/*.c"))}

FDEF = re.compile(r"^(?:static\s+)?(?:__attribute__\s*\(\((?:[^()]|\([^()]*\))*\)\)\s*)?(?:inline\s+)?[\w\s\*]+?\b(\w+)\s*\(([^;{]*)\)\s*\{", re.M)


def functions(src):
    """name -> (offset of the body, body), for functions defined at the start of a line."""
    out = {}
    for m in FDEF.finditer(src):
        i, depth = m.end(), 1
        while depth and i < len(src):
            depth += {"{": 1, "}": -1}.get(src[i], 0)
            i += 1
        out[m.group(1)] = (m.end(), src[m.end():i])
    return out


def line_of(src, offset):
    return src.count("\n", 0, offset) + 1


handlers = {}       # handler function -> command names
for src in files.values():
    for t in re.finditer(r"shell_cmd_t\s+\w+\[\]\s*=\s*\{(.*?)(?:\n\};|END\};)", src, re.S):
        for e in re.finditer(r'\{\s*"([a-z0-9_-]+)"\s*,\s*(\w+)\s*,\s*(\w+)', t.group(1)):
            for fn in e.groups()[1:]:
                if fn not in ("NULL", "0"):
                    handlers.setdefault(fn, set()).add(e.group(1))

hits = {}           # (file, message) -> line, rule
for f, src in files.items():
    for m in re.finditer(r'shell_printf\(\s*sh\s*,\s*"(usage:[^"]*)"', src):
        hits.setdefault((f, m.group(1)), (line_of(src, m.start()), "A"))
    fs = functions(src)
    for h, names in handlers.items():
        if h not in fs:
            continue
        seen, todo = {h}, [h]
        while todo:
            off, body = fs[todo.pop()]
            for c in re.findall(r"\b(\w+)\s*\(", body):
                if c in fs and c not in seen:
                    seen.add(c)
                    todo.append(c)
            for name in names:
                for m in re.finditer(r'shell_printf\(\s*sh\s*,\s*"(%s: [^"]*)"' % re.escape(name),
                                     body):
                    hits.setdefault((f, m.group(1)), (line_of(src, off + m.start()), "B"))

# The allow-list: "<file> | <start of the message> | <why>" per line (the message may hold " | "
# itself); # comments.
allow, bad = [], 0
for n, raw in enumerate(open("tools/lint-messages.allow", encoding="utf-8"), 1):
    line = raw.split("#", 1)[0].strip() if raw.lstrip().startswith("#") else raw.strip()
    if not line:
        continue
    # The message may hold " | " itself: the file is the first field, the reason the last.
    parts = line.split(" | ")
    parts = [parts[0].strip(), " | ".join(parts[1:-1]).strip(), parts[-1].strip()]
    if len(line.split(" | ")) < 3 or not all(parts):
        print(f"tools/lint-messages.allow:{n}: want '<file> | <message start> | <why>'",
              file=sys.stderr)
        bad += 1
        continue
    allow.append((n, *parts))
if bad:
    sys.exit(2)

used, status = set(), 0
for (f, msg), (line, rule) in sorted(hits.items(), key=lambda x: (x[0][0], x[1][0])):
    ok = [a for a in allow if a[1] == f and msg.startswith(a[2])]
    if ok:
        used.update(a[0] for a in ok)
        continue
    print(f'{f}:{line}: rule {rule}: shell_printf("{msg[:60]}") is a message: use shell_eprintf(),'
          f" or allow it in tools/lint-messages.allow with why")
    status = 1
for n, f, start, _why in allow:
    if n not in used:
        print(f"tools/lint-messages.allow:{n}: matches nothing ({f} | {start}); remove it")
        status = 1
sys.exit(status)
