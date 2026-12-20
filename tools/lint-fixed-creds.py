#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# The fixed credentials outside the file layer (docs/design/permissions.md §8, §14 "Lint"):
# every use of FS_SYSTEM, FS_ROOT or FS_USER in src/ (src/fs apart, whose own they are) is on the
# list tools/lint-fixed-creds.allow with its reason, so a new one fails until it is added and
# its reason checked in review. Two more kinds of use are held to the same list: a mention of
# FS_CRED_ROOT, the flag that makes a credential root's (a credential built or tested for it
# outside the layer), and a call of files_cred_own() or files_cred_of() whose argument is a
# number or a root-uid macro (CONFIG_UID_ROOT, SHELL_UID_ROOT, ...) and not a variable: the
# record of root, asked for by name. A call's argument is read on the call's own line. The rule the reasons answer: the system's credential is only
# for paths the firmware names itself; a path a user typed, or one that came from a file a user
# can write, is opened with that user's credential (files_cred(), sftp_fs_cred(), a Lua
# script's), never a fixed one.
#
# A use is a mention in the code (comments, strings and character literals don't count), in a
# function's body or outside any (a #define, a static's initial value). The list names it
#   <file>:<function> | <reason>           every use in that function's body
#   <file>:"<text>" | <reason>             every use on a line of the file that contains <text>
# A use that matches no entry fails, and so does an entry that matches no use (stale). A use
# through a macro is listed where the macro is defined: its uses are the macro's name, not the
# credential's.
#
#   tools/lint-fixed-creds.py [<checkout>] [<list>]   (`just lint`, ctest lint_fixed_creds)
#
# Exits 0 when clean, 1 listing what is wrong.

import glob
import os
import re
import sys

root = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(__file__), "..")
allow_path = sys.argv[2] if len(sys.argv) > 2 else os.path.join(root, "tools",
                                                                "lint-fixed-creds.allow")
os.chdir(root)

CRED = re.compile(
    r"\bFS_(?:SYSTEM|ROOT|USER)\b"
    r"|\bFS_CRED_ROOT\b"
    r"|\bfiles_cred_(?:own|of)\s*\(\s*(?:\(\s*[A-Za-z_][\w ]*\)\s*)?"
    r"(?:0[xX][0-9a-fA-F]+|[0-9]+[uUlL]*|\w*UID_ROOT\w*)\s*[,)]")
# A comment, a string, or a character literal (not a C23 digit separator such as 1'000).
LITERAL = re.compile(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\\n])*"'
                     r"|(?<![0-9A-Za-z_])'(?:\\.|[^'\\\n])*'", re.S)
NAME = re.compile(r"\b([A-Za-z_]\w*)\s*\(")
NOT_NAMES = {"__attribute__", "__declspec", "if", "while", "for", "switch", "sizeof", "return"}


def blank(src):
    """src with comments and literals turned to spaces, newlines kept (line numbers hold)."""
    return LITERAL.sub(lambda m: re.sub(r"[^\n]", " ", m.group(0)), src)


def uses(path):
    """(line number, function or None, the line's text) for each use in the file."""
    with open(path, encoding="utf-8", errors="replace") as f:
        text = f.read()
    code = blank(text)
    lines = text.split("\n")
    found = []
    depth, head, func = 0, "", None
    for n, line in enumerate(code.split("\n"), 1):
        if depth == 0 and line.lstrip().startswith("#"):
            if CRED.search(line):
                found.append((n, None, lines[n - 1]))
            head = ""
            continue
        for m in re.finditer(r"[{};]|[^{};]+", line):
            piece = m.group(0)
            if piece == "{":
                if depth == 0:
                    names = [x for x in NAME.findall(head) if x not in NOT_NAMES]
                    # A function's body follows its parameters: `name(...) {`; anything else at
                    # the top level (an initializer, a struct) is no function's.
                    func = names[0] if names and head.rstrip().endswith(")") else None
                depth += 1
            elif piece == "}":
                depth = max(depth - 1, 0)
                if depth == 0:
                    func, head = None, ""
            elif piece == ";":
                if depth == 0:
                    head = ""
            else:
                if depth == 0:
                    head += piece + " "
                if CRED.search(piece):
                    found.append((n, func if depth else None, lines[n - 1]))
    return found


def load_allow(path):
    entries = []        # (file, function or None, text or None, reason, list line)
    bad = []
    with open(path, encoding="utf-8") as f:
        for n, line in enumerate(f, 1):
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            where, sep, reason = line.partition("|")
            where, reason = where.strip(), reason.strip()
            m = re.fullmatch(r'([^:\s]+):(?:"(.+)"|(\w+))', where)
            if not sep or not reason or not m:
                bad.append(f"{path}:{n}: not '<file>:<function> | <reason>' or "
                           f"'<file>:\"<text>\" | <reason>'")
                continue
            entries.append((m.group(1), m.group(3), m.group(2), reason, n))
    return entries, bad


entries, problems = load_allow(allow_path)
matched = set()
for path in sorted(glob.glob("src/**/*.[ch]", recursive=True)):
    if path.startswith("src/fs/") or not os.path.isfile(path):
        continue
    for n, func, line in uses(path):
        hit = [e for e in entries if e[0] == path and
               ((e[1] and e[1] == func) or (e[2] and e[2] in line))]
        if hit:
            matched.update(e[4] for e in hit)
            continue
        where = f"in {func}()" if func else "outside any function"
        kind = ("the root flag" if re.search(r"\bFS_CRED_ROOT\b", line)
                else "root's record asked for by number" if re.search(r"\bfiles_cred_", line)
                else "a fixed credential")
        problems.append(f"{path}:{n}: {kind} {where}, not on the list: "
                        f"{line.strip()[:80]}")
        problems.append("    the system's credential is for paths the firmware names itself; a "
                        "path a user typed is opened as that user (permissions.md §8). If it is "
                        f"right, list it in {os.path.relpath(allow_path)} with its reason")
for e in entries:
    if e[4] not in matched:
        name = f'"{e[2]}"' if e[2] else e[1]
        problems.append(f"{os.path.relpath(allow_path)}:{e[4]}: {e[0]}:{name} matches no use: "
                        "remove the entry")

for p in problems:
    print(p)
sys.exit(1 if problems else 0)
