#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Restricted commands, said the same way in both places (#542, docs/design/users.md section 12):
# a command whose shell_cmd_t entry carries SHELL_ROOT (the handler refuses a shell that is not
# root: Tab offers it only in a root shell) must have a manual page whose every SYNOPSIS form is
# marked "(root)"; one that carries SHELL_CONSOLE (the serial console alone: what sets a board
# up or brings it back) must have every form marked "(console only)". The marks are what
# docs/commands.md's "where" column is made from (tools/man-docs.py). Hidden commands
# (SHELL_HIDDEN) have no page and are skipped. Forms that are restricted within an otherwise
# open command are words in its word tables, checked by their handlers and by tests/test_gates.c;
# not here.
#
#   tools/lint-console-only.py [<checkout>]      (`just lint`, ctest lint_console_only)
#
# Exits 0 when they agree, 1 listing each command whose page doesn't say so.

import glob
import os
import re
import sys

root = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(__file__), "..")
os.chdir(root)

ENTRY = re.compile(r'\{\s*"([^"]+)"\s*,[^{}"]*?,[^{}"]*?,[^{}"]*?,\s*([A-Z_| ]+)\}')
TABLE = re.compile(r'shell_cmd_t\s+\w+\[\]\s*=\s*\{(.*?)\};', re.S)

restricted = {}
for path in sorted(glob.glob("src/**/*.c", recursive=True)):
    text = open(path, encoding="utf-8", errors="replace").read()
    for table in TABLE.finditer(text):
        for m in ENTRY.finditer(table.group(1)):
            flags = m.group(2)
            if ("SHELL_ROOT" in flags or "SHELL_CONSOLE" in flags) and "SHELL_HIDDEN" not in flags:
                restricted[m.group(1)] = (path, "console only" if "SHELL_CONSOLE" in flags else "root")

bad = []
for name, (path, level) in sorted(restricted.items()):
    page = os.path.join("man", name + ".txt")
    if not os.path.exists(page):
        bad.append(f"{name} ({path}): SHELL_ROOT or SHELL_CONSOLE, but no man/{name}.txt")
        continue
    synopsis, inside = [], False
    for line in open(page, encoding="utf-8"):
        if re.match(r"^[A-Z][A-Z ]*$", line.rstrip()):
            inside = line.strip() == "SYNOPSIS"
            continue
        if inside and line.strip():
            synopsis.append(line.strip())
    mark = "(%s)" % level
    unmarked = [f for f in synopsis if mark not in f]
    if not synopsis or unmarked:
        bad.append(f"{name} ({path}): SHELL_ROOT or SHELL_CONSOLE, but man/{name}.txt doesn't mark "
                   f"{', '.join(repr(f) for f in unmarked) or 'its SYNOPSIS'} '{mark}'")

for b in bad:
    print("lint-console-only: " + b)
if not restricted:
    print("lint-console-only: no SHELL_ROOT or SHELL_CONSOLE commands found: is the table pattern still right?")
    sys.exit(1)
sys.exit(1 if bad else 0)
