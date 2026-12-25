#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""The host tests a change needs, from a build directory already built: all of them but the slow
ext4 sweeps (ctest label "sweep", tests/CMakeLists.txt) whose programs the change doesn't touch.
docs/testing.md.

  tools/test-changed.py [--print] <build directory> <base> [<ctest argument>...]
    --print   say which sweeps would run, and why, without running anything

What each sweep's program is built from is asked of ninja (its sources, and the headers the
compiler read), so there is no list of files to keep. A header counts only from src/fs,
src/files, src/mail, config/lwext4, tests/ and lib/: the others (shell.h, config.h, ...) are included almost
everywhere, and main's own CI run, which always runs every sweep, covers them. Every sweep runs
when cmake/lwext4.cmake or this script changes, when tests/CMakeLists.txt changes in lines about
them (CMAKE_LINES), when a C file is removed from those folders, and when what
the change reaches can't be worked out. Exits as ctest does.
"""
import json
import os
import re
import subprocess
import sys

ALWAYS = {"cmake/lwext4.cmake", "tools/test-changed.py"}
STORAGE = re.compile(r"^(src/(fs|files|mail)|config/lwext4|tests|lib)/")
CMAKE = "tests/CMakeLists.txt"
# Lines there that can change how the sweeps are built or run. Another suite's ext4 twin can't.
CMAKE_LINES = re.compile(r"^[-+](?![-+]{2} )"
                         r"(?!sos_ext4_twin\(test_(?!stage|mail_sync|mail_change|mail_reader))"
                         r".*(sweep|ext4|sos_split_test|two_failures|test_stage|mail_sync|"
                         r"mail_change|mail_reader|"
                         r"add_compile_(definitions|options)|add_link_options)", re.M | re.I)


def out(*cmd):
    return subprocess.run(cmd, check=True, stdout=subprocess.PIPE, text=True).stdout


def sweep_programs(build):
    """The sweeps' programs, relative to the build directory, each with its tests' names."""
    tests = json.loads(out("ctest", "--test-dir", build, "-L", "^sweep$",
                           "--show-only=json-v1"))["tests"]
    programs = {}
    for t in tests:
        program = os.path.relpath(os.path.realpath(t["command"][0]), os.path.realpath(build))
        programs.setdefault(program, []).append(t["name"])
    if not programs:
        raise RuntimeError("no test has the label sweep")
    return programs


def headers(build):
    """What the compiler read for each object, as ninja recorded it."""
    deps, files = {}, []
    for line in out("ninja", "-C", build, "--quiet", "-t", "deps").splitlines():
        if line.startswith(" "):
            files.append(line.strip())
        elif line:
            files = deps.setdefault(line.split(": #deps")[0], [])
    return deps


def built_from(build, root, program, deps):
    """The files under root that a program is built from, relative to root, headers from outside
    the storage folders left out."""
    top = os.path.realpath(build)
    files = set()
    for i in out("ninja", "-C", build, "--quiet", "-t", "inputs", program).splitlines():
        if not i.endswith(".o"):
            files.add(i)
        elif i in deps:
            files.update(deps[i])
        else:
            raise RuntimeError(f"ninja has no headers for {i}: not built?")
    paths = {os.path.relpath(os.path.realpath(os.path.join(top, f)), root) for f in files}
    return {p for p in paths if not p.startswith("../") and
            (not p.endswith(".h") or STORAGE.match(p))}


def why_all(base):
    """The changed paths, and why every sweep runs whatever they are built from (or None)."""
    status = [line.split("\t") for line in
              out("git", "diff", "--no-renames", "--name-status", base, "--").splitlines()]
    changed = {path for _, path in status}
    for what, path in status:
        if path in ALWAYS:
            return changed, f"{path} changed"
        if what == "D" and STORAGE.match(path) and path.endswith((".c", ".h")):
            return changed, f"{path} was removed"
    if CMAKE in changed and CMAKE_LINES.search(out("git", "diff", "-U0", base, "--", CMAKE)):
        return changed, f"{CMAKE} changed in lines about them"
    return changed, None


def reached(changed, inputs):
    """A changed path among a program's inputs, or above one (a submodule), or None."""
    return next((c for c in sorted(changed) if c in inputs or
                 any(i.startswith(c + "/") for i in inputs)), None)


def main():
    args = sys.argv[1:]
    show = args[:1] == ["--print"]
    args = args[show:]
    if len(args) < 2 or args[0].startswith("-"):
        sys.exit(__doc__)
    os.chdir(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
    build, base, rest = args[0], args[1], args[2:]
    skip, lines = [], []
    try:
        changed, why = why_all(base)
        if not why:
            deps = headers(build)
            for program, names in sorted(sweep_programs(build).items()):
                hit = reached(changed, built_from(build, os.path.realpath("."), program, deps))
                lines.append(f"  {program}: {f'runs, {hit} changed' if hit else 'left out'}")
                if not hit:
                    skip += names
    except (subprocess.CalledProcessError, OSError, ValueError, KeyError, IndexError,
            RuntimeError) as e:
        skip, lines, why = [], [], f"couldn't tell what the change reaches ({e})"
    if why:
        print(f"test-changed: every ext4 sweep runs: {why}", flush=True)
    else:
        print("\n".join([f"test-changed: the ext4 sweeps, by what changed since {base}:", *lines]),
              flush=True)
    if show:
        return 0
    # Names are [a-z0-9_-]: nothing to escape.
    leave = ["-E", f"^({'|'.join(skip)})$"] if skip else []
    return subprocess.call(["ctest", "--test-dir", build, "--output-on-failure",
                            f"-j{os.cpu_count()}", *leave, *rest])


if __name__ == "__main__":
    sys.exit(main())
