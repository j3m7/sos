#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# How fast is a commit, whatever the order its code is linked in? The place of a function in flash
# decides which others it meets in the cache, so one build timed against one build says little
# (docs/design/code-placement.md). This links the same objects in several orders, times each on a
# board with tools/board/bench.py, and prints the medians and how far apart the orders are; for two
# versions, whether one is faster by more than that.
#
#   tools/link-orders.py build DIR [--tree CHECKOUT] [--preset P] [--orders built,r1,r2,r3]
#   tools/link-orders.py build DIR2 --places DIR [--tree CHECKOUT]
#   tools/link-orders.py time DIR [DIR2] --who NAME [--board B] [--rounds 2] [--only lua,hash]
#   tools/link-orders.py report DIR [DIR2]
#
# build: the commit CHECKOUT is at (default: this one; a clean tree, just new-worktree makes one),
# into DIR, a new directory: an image for each order. No board. The preset is a release build,
# plus2w-release unless another is named. The orders:
#   built      as the build links it
#   r1, r2...  the libraries and SOS's directories (BLOCKS) in another order with other gaps between, both
#              worked out from the name: r1 is the same order today and in a year. What lies inside one
#              of them keeps its order, so a change can still be better in every order by its place:
#              --places tells
# The hot groups of the Plus 2 W stay where they are. The tree isn't changed: the linker finds
# another list (default_text_excludes.incl) first. At the end the build is linked as it was.
#
# build --places DIR: another version in the orders DIR has, each function and table of constants at
# the place in the cache that it has there, so that the change itself makes the difference. The tool
# names what isn't at its place, and so does the report. Not placed, and not named: what only one of
# the two has, strings, the linker's own veneers, the SDK's program information and its tables of
# functions to call at the start, and .native_fix, which has 32-byte lines of its own.
#
# time: flashes each image and runs bench.py on it, --rounds times over all of them; with two
# directories their images take turns. It takes the board's slot, deletes the figures of an earlier
# run in them, and gives the slot back at the end, also after an error or when it is stopped with
# Ctrl-C, TERM or HUP (--held: you hold it already, and keep it); a flash that is going on is waited
# for. What it runs on the board is bench.py's: /bench on the card, removed at the end. The board
# keeps the last image. It stops when the board isn't free (--wait: it waits), runs another commit,
# clock or program than it should, or has restarted in between.
#
# report: the table again. A figure's range is over its orders. Two versions differ when the ranges
# don't overlap, or, with the second at the places of the first, when it is faster (or slower) in
# every order, of three at least; and when the difference is larger than between two series of one
# image, which needs two rounds. Anything else is no verdict.
#
# Exits 0 when all went well, 1 when it couldn't start or go on, 2 for a mistake in the arguments.

import argparse
import contextlib
import hashlib
import json
import os
import re
import shlex
import shutil
import signal
import statistics
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools", "board"))
import benchlib  # noqa: E402
import boardio  # noqa: E402

LIST = "default_text_excludes.incl"
CONSTANTS = "default_rodata_excludes.incl"
MARK = "sos_link_order_start"   # a symbol where an order's lines begin, for reading the map
LAST_LINE = r"^ \*\((?:EXCLUDE_FILE\([^)]*\) ?)?\.text\*\)$"       # the same line (REST below) as the map shows it
WAY = 0x2000                    # one way of the cache: addresses this far apart share a place
PRESETS = {"pico2_w": "release", "pimoroni_pico_plus2_w_rp2350": "plus2w-release"}
# What an order moves: files by their path in the link.
BLOCKS = [*(f"*sos.dir/src/{d}/*" for d in (
              "chat", "core", "cron", "edit", "files", "fs", "httpd", "lua", "make", "man", "native",
              "net", "pkg", "script", "shell", "ssh", "time", "tls")),
          "*/lwext4/src/*", "*/lua-*/*", "*/wolfcrypt/src/*", "*/wolfssl-*/src/*",
          "*/wolfssh-*/src/*", "*/wolfssl_patched/*", "*/wolfssh_patched/*", "*/lib/lwip/src/*",
          "*/lwip_patched/*", "*/zlib-*/*", "*/pico-sdk/src/*",
          "*/lib/sdcard/*", "*/cyw43-driver/src/*", "*/tinyusb/*", "*/lib/tlsf/*", "*sos.dir/src/main.c.o",
          "*lib[cg].a:*"]


class Stop(Exception):
    """Why the run can't go on, for the person."""


def run(cmd, stop=signal.SIGTERM, wait=20, **kw):
    """The output of a command; Stop with its last lines when it fails. When this program is stopped
    meanwhile, the command gets the signal `stop` (None: it may finish) and `wait` seconds; then it
    and all it started are ended. SIGINT goes to the command alone, which cleans up with the help of
    what it started."""
    p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                         start_new_session=True,
                         # it hears SIGINT, also when this program was started with it ignored
                         preexec_fn=lambda: signal.signal(signal.SIGINT, signal.SIG_DFL),
                         **kw)
    try:
        out, err = p.communicate()
    except BaseException:
        with contextlib.suppress(ProcessLookupError, subprocess.TimeoutExpired):
            if stop == signal.SIGINT:
                p.send_signal(stop)
            elif stop:
                os.killpg(p.pid, stop)
            p.communicate(timeout=wait)
        with contextlib.suppress(ProcessLookupError):
            os.killpg(p.pid, signal.SIGKILL)
        raise
    if p.returncode:
        tail = "\n".join((out + err).strip().splitlines()[-12:])
        raise Stop(f"{cmd if isinstance(cmd, str) else ' '.join(cmd)[:120]}: exit "
                   f"{p.returncode}\n{tail}")
    return out


# --- the orders ---------------------------------------------------------------------------------

def number(*words):
    return int.from_bytes(hashlib.sha256("/".join(words).encode()).digest()[:4], "big")


def order_lines(name, but):
    """The linker's lines for the order `name`; `but` is the EXCLUDE_FILE(...) of the list's line for
    all other code, so that what it keeps out stays out."""
    if name == "built":
        return []
    lines = [f"/* link order {name} (tools/link-orders.py) */"]
    for block in sorted(BLOCKS, key=lambda b: number(name, b)):
        lines += [f". = . + {8 * (number(name, 'gap', block) % (WAY // 8))};",
                  f"{block}({but} .text*)".replace("( ", "(")]
    return lines


REST = r"\s*\*\((EXCLUDE_FILE\([^)]*\))? ?\.(?:text|rodata)\*\)\s*"   # a list's line for all other code, or constants


def split(text):
    """A list's lines, and which of them is the one for all other code (or constants). What follows it
    (Python's) is linked last in every order."""
    lines = text.rstrip("\n").split("\n")
    at = [i for i, x in enumerate(lines) if re.fullmatch(REST, x)]
    if len(at) != 1:
        raise Stop(f"a list has {len(at) or 'no'} lines for all other code or constants, not one")
    return lines, at[0]


def excluded(text):
    """What the list's line for all other code keeps out: its EXCLUDE_FILE(...)."""
    lines, at = split(text)
    return re.fullmatch(REST, lines[at]).group(1) or ""


def list_with(text, more):
    """The list `text` with the lines `more` before its line for all other code."""
    lines, at = split(text)
    return "\n".join(lines[:at] + [f"{MARK} = .;"] + more + lines[at:]) + "\n"


def link_dirs(command):
    """The directories the link command looks for its files in, in order."""
    return [d[2:] for word in shlex.split(command.split(" && ")[1]) if word.startswith("-Wl,-L")
            for d in word[4:].split(",") if d.startswith("-L")]


def link_with(command, directory):
    """The same command, looking in `directory` first."""
    head, compiler, rest = re.fullmatch(r"(: && )(\S+)( .*)", command, re.S).groups()
    return f"{head}{compiler} {shlex.quote('-Wl,-L' + directory)}{rest}"


def places(nm_text):
    """{(name, size): address} of the functions in flash whose name and size occur once."""
    seen, twice = {}, set()
    for f in (line.split() for line in nm_text.splitlines()):
        if len(f) == 4 and f[2] in "tTwW" and f[0].startswith("10"):
            key = (f[3], int(f[1], 16))
            if key in seen:
                twice.add(key)
            seen[key] = int(f[0], 16) & ~1
    return {k: v for k, v in seen.items() if k not in twice}


def groups(nm_text):
    """[(start, end)] of the hot groups; none on a Pico 2 W."""
    at = {m[2]: int(m[1], 16) for m in re.finditer(r"^([0-9a-f]+) \w (sos_hot_\w+)$", nm_text, re.M)}
    return [(a, at[n[:-6] + "_end"]) for n, a in at.items() if n.endswith("_start")]


def moved(before, after):
    """(functions elsewhere in the cache, functions, those of them in a hot group)"""
    a, b, hot = places(before), places(after), groups(before)
    both = [k for k in a if k in b]
    off = [k for k in both if (a[k] - b[k]) % WAY]
    return len(off), len(both), sum(any(s <= a[k] < e for s, e in hot) for k in off)


def linked(map_text):
    """The code and constants in flash, from a linker's map: [(part, section, file, address, size)] in
    their order, the file as a list names it. The part of the link: a hot group, "list" (the list's
    other lines), "rest" (all other code) or "constants"."""
    text = map_text[map_text.find("Linker script and memory map"):]
    code, constants = (re.search(rf"^\.{name} +0x[0-9a-f]+ .*?(?=^\.?[A-Za-z_]\S* +0x|\Z)", text,
                                 re.M | re.S) for name in ("text", "rodata"))
    if not code or not constants or not re.search(LAST_LINE, code[0], re.M):
        raise Stop("the map isn't as expected: no .text, no .rodata, or no line for all other code")
    out, part = [], "list"
    marks = rf" sos_hot_(\w+)_(start|end) = \.$|( {MARK} = \.$|{LAST_LINE})"
    rows = r"^ (\.(?:text|rodata)\S*)\n? +0x([0-9a-f]+) +0x([0-9a-f]+) (\S+)$"
    for m in re.finditer(f"{marks}|{rows}", code[0] + "\n\0\n" + constants[0] + "\n", re.M):
        group, edge, last, section, addr, size, file = m.groups()
        if group:
            part = group if edge == "start" else "list"
        elif last:
            part = "rest"
        elif int(size, 16):
            a = re.fullmatch(r"(?:.*/)?([^/]+\.a)\(([^)]+)\)", file)
            out.append(("constants" if m.start() > len(code[0]) else part, section,
                        f"*{a[1]}:{a[2]}" if a else file, int(addr, 16), int(size, 16)))
    return out


def placeable(section):
    """Not strings and other constants that the linker merges: they have no place of their own."""
    return not re.search(r"\.(str\d|cst)\d*", section)


def constants_start(map_text):
    return int(re.search(r"^\.rodata +0x([0-9a-f]+)", map_text, re.M)[1], 16)


def shared(theirs, ours):
    """{(section, file) of `ours`: where `theirs` has the same}: by both, or by the section's name
    when each has only one of that name (it has moved to another file; not the numbered names,
    which the compiler gives anew in each file)."""
    have = {(s, f): addr for _, s, f, addr, _ in linked(theirs) if placeable(s)}
    names, mine = {}, {}
    for k in have:
        names.setdefault(k[0], []).append(k)
    want = [(s, f) for _, s, f, _, _ in linked(ours) if placeable(s)]
    for k in want:
        mine.setdefault(k[0], []).append(k)
    out = {}
    for k in want:
        if k in have:
            out[k] = have[k]
        elif k[0].count(".") > 1 and not re.search(r"\.\d+$", k[0]) \
                and len(mine[k[0]]) == 1 and \
                len(names.get(k[0], [])) == 1:
            out[k] = have[names[k[0]][0]]
    return out


def place_lines(theirs, ours, constants):
    """{part: the linker's lines} that put what is in the maps `theirs` and `ours` where `theirs` has
    it, modulo a way of the cache: in their order; one that has grown into the next goes to the
    end of its part. `constants`: where the section of constants starts in this link."""
    want = shared(theirs, ours)
    parts, start = {}, {}
    for part, s, f, addr, n in linked(ours):
        start.setdefault(part, addr)
        if (s, f) in want:
            parts.setdefault(part, []).append((want[s, f], n, f"{f}({s})"))
    out = {}
    for part, todo in parts.items():
        lines, late, at = [], [], start[part]
        # `.` counts from the start of its own section; .text's is a multiple of a way
        base = constants if part == "constants" else 0

        def put(addr, n, what, lines=lines, base=base):
            nonlocal at
            at += (addr - at) % WAY + n
            lines.extend([f". = . + (({(addr - base) % WAY:#x} - .) & {WAY - 1:#x});", what])
        todo.sort()
        for i, (addr, n, what) in enumerate(todo):
            if i + 1 < len(todo) and addr + n > todo[i + 1][0]:
                late.append((addr, n, what))
            else:
                put(addr, n, what)
        while late:             # the one whose place comes next
            late.sort(key=lambda x: (x[0] - at) % WAY)
            put(*late.pop(0))
        out[part] = lines
    return out


def placed_list(text, lines):
    """The list `text` with the lines of place_lines(): a part's own come first in it, and what they
    don't name follows as the list has it."""
    old, rest = split(text)
    out = [] if "sos_hot_" in text else list(lines.get("list", []))
    ends = [i for i, x in enumerate(old) if re.match(r"\s*sos_hot_\w+_end = \.;", x)]
    for i, x in enumerate(old[:rest]):
        out.append(x)
        if m := re.match(r"\s*sos_hot_(\w+)_start = \.;", x):
            out += lines.get(m[1], [])
        elif ends and i == ends[-1]:
            out += lines.get("list", [])
    return "\n".join(out + [f"{MARK} = .;"] + lines.get("rest", []) + old[rest:]) + "\n"


def placed_constants(text, lines):
    """The list `text` of constants with the lines of place_lines() before its line for all others."""
    old, rest = split(text)
    return "\n".join(old[:rest] + lines.get("constants", []) + old[rest:]) + "\n"


def off_places(theirs, ours):
    """What both maps have and isn't at the same place: [name], functions first, and how many
    functions and constants are in both. Strings aren't counted."""
    a = shared(theirs, ours)
    both = [x for x in linked(ours) if (x[1], x[2]) in a]
    off = [f"{s.removeprefix('.text.')}" if s.startswith(".text.") else f"{s} of {os.path.basename(f)}"
           for _, s, f, addr, _ in both if (addr - a[s, f]) % WAY]
    return off, len(both)


def some(names, most=12):
    return ", ".join(names[:most]) + (" ..." if len(names) > most else "")


def options(build):
    """The build's own switches, SOS_* of type BOOL: two versions must have the same."""
    return dict(re.findall(r"^(SOS_\w+):BOOL=(\w+)$", read(build, "CMakeCache.txt"), re.M))


def same_options(a, b):
    differ = [k for k in a.get("options", {}) if b.get("options", {}).get(k, a["options"][k])
              != a["options"][k]]
    if differ:
        raise Stop("the two are built with different options: " + ", ".join(differ))


def read(*path):
    with open(os.path.join(*path)) as f:
        return f.read()


def cmd_build(a):
    tree = os.path.abspath(a.tree)
    other = load(a.places) if a.places else None
    names = a.orders.split(",") if a.orders else \
        [o["name"] for o in other["orders"]] if other else ["built", "r1", "r2", "r3"]
    if other:
        a.preset = other["preset"]
        for n in names:
            if not os.path.exists(os.path.join(a.places, n + ".map")):
                raise Stop(f"{a.places} has no order {n}")
    for n in names:
        if not re.fullmatch(r"built|r\d+", n) or names.count(n) > 1:
            raise Stop(f"no order {n!r}: built, r1, r2 and so on, each once")
    if os.path.exists(a.dir):
        raise Stop(f"{a.dir} exists: name a new directory")
    if run(["git", "-C", tree, "status", "--porcelain", "--untracked-files=no"]).strip():
        raise Stop(f"{tree} has changes that aren't committed: an image must say what it is")
    commit = run(["git", "-C", tree, "rev-parse", "HEAD"]).strip()
    build = os.path.join(tree, f"build-{a.preset}")
    if not os.path.exists(os.path.join(build, "build.ninja")):
        if os.path.exists(os.path.join(tree, "tools", "build-dir.sh")):
            run(["tools/build-dir.sh", os.path.basename(build)], cwd=tree)
        run(["cmake", "--preset", a.preset], cwd=tree)
    print(f"building {commit[:12]} ({a.preset})", flush=True)
    jobs = ["-j", str(a.jobs)] if a.jobs else []
    run(["nice", "cmake", "--build", "--preset", a.preset, *jobs], cwd=tree)
    record = {"commit": commit, "preset": a.preset, "options": options(build), "orders": []}
    if other:
        same_options(other, record)
        record["places_of"] = other["commit"]
    command = run(["ninja", "-C", build, "-t", "commands", "-s", "sos.elf"]).strip().split("\n")[-1]
    if not re.match(r": && \S+ .*-o sos\.elf ", command, re.S):
        raise Stop("the link of sos.elf isn't the command expected: " + command[:100])
    text = {}
    for name in (LIST, CONSTANTS):
        found = [q for d in link_dirs(command) if os.path.exists(q := os.path.join(build, d, name))]
        if not found:
            raise Stop(f"the link has no {name}")
        text[name] = read(found[0])
    nm = next(iter(re.findall(r"\S+(?=g\+\+ )", command)), "arm-none-eabi-") + "nm"
    elf = os.path.join(build, "sos.elf")

    def link(name=None, lists=()):
        """As the build does, or for an order with its lists."""
        d = os.path.abspath(os.path.join(a.dir, f"list-{name}"))
        for file, new in dict(lists).items():
            os.makedirs(d, exist_ok=True)
            with open(os.path.join(d, file), "w") as f:
                f.write(new)
        run(["bash", "-c", link_with(command, d) if lists else command], cwd=build)

    os.makedirs(a.dir)
    try:
        link()                          # whatever an earlier run may have left there
        as_built, built_map = run([nm, "-S", elf]), read(elf + ".map")
        for name in names:
            if other:
                theirs = read(a.places, name + ".map")
                at = 0
                for _ in range(2):      # where the constants start is known once the code is placed
                    lines = place_lines(theirs, built_map, at)
                    link(name, {LIST: placed_list(text[LIST], lines),
                                CONSTANTS: placed_constants(text[CONSTANTS], lines)})
                    at = constants_start(read(elf + ".map"))
            elif name == "built":
                link()
            else:
                link(name, {LIST: list_with(text[LIST], order_lines(name, excluded(text[LIST])))})
            for ext in ("bin", "elf", "elf.map"):
                shutil.copyfile(os.path.join(build, "sos." + ext),
                                os.path.join(a.dir, f"{name}.{ext.removeprefix('elf.')}"))
            if other:
                off, of = off_places(theirs, read(elf + ".map"))
                record["orders"].append({"name": name, "off": off, "of": of})
                print(f"  {name}: {of - len(off)} of {of} functions and constants at their places in "
                      f"{other['commit'][:12]}" + (f", not: {some(off)}" if off else ""), flush=True)
                continue
            off, of, hot = moved(as_built, run([nm, "-S", elf]))
            if name != "built" and off < of / 2:
                raise Stop(f"order {name} moved only {off} of {of} functions: the list isn't used")
            record["orders"].append({"name": name, "moved": off, "of": of})
            print(f"  {name}: {off} of {of} functions at another place in the cache"
                  + (f", {hot} of them in a hot group" if hot else ""), flush=True)
    finally:
        link()
    with open(os.path.join(a.dir, "images.json"), "w") as f:
        json.dump(record, f, indent=1)
        f.write("\n")
    return 0


# --- the board ----------------------------------------------------------------------------------

def uptime_s(text):
    m = re.search(r"^up (\d+)d (\d+):(\d+):(\d+)", text, re.M)
    if not m:
        raise Stop(f"no uptime: {text[:80]!r}")
    d, h, mi, s = map(int, m.groups())
    return ((d * 24 + h) * 60 + mi) * 60 + s


def state(ssh):
    """What must stay the same: the commit, when the board started (this machine's clock), the
    processor's clock; and what runs on core 1."""
    v = re.search(r"^SOS .*?\b([0-9a-f]{12})(-dirty)?\b", ssh.run("version", 30), re.M)
    clock = re.search(r"^\s*sys\b.*$", ssh.run("clocks", 30), re.M)
    mhz = re.findall(r"([\d.]+) MHz", clock.group(0)) if clock else []
    return {"commit": v.group(1) + (v.group(2) or "") if v else None,
            "started": time.time() - uptime_s(ssh.run("uptime", 30)),
            "clock": f"{float(mhz[-2]):.0f} MHz" if len(mhz) > 1 else None,     # now, then the limit
            "programs": re.findall(r"^\s*\d+\s+\S+\s+\S.*$", ssh.run("ps", 30), re.M)}


def look(host, user, connect=boardio.Ssh):
    ssh = connect(host, user)
    try:
        ssh.login()
        return state(ssh)
    finally:
        ssh.close()


def check(now, commit, before=None):
    """Stop unless the board is as a series needs it; `before` is its state at the series' start."""
    if not now["commit"] or not commit.startswith(now["commit"]):
        raise Stop(f"the board runs {now['commit']}, not {commit[:12]}")
    if now["programs"]:
        raise Stop("something runs on core 1: " + now["programs"][0].strip())
    if before and abs(now["started"] - before["started"]) > 5:
        raise Stop("the board restarted during the series")
    if before and now["clock"] != before["clock"]:
        raise Stop(f"the processor ran at {before['clock']}, now at {now['clock']}")


def flash(image, commit, board, host, a, first):
    """Flash and wait until the board is back with it; returns its state."""
    env = dict(os.environ, SOS_BOARD_WHO=a.who, SOS_FLASH_SERIAL=board["serial"] or "")
    t0 = time.time()
    run([os.path.join(ROOT, "tools", "flash.sh"), image], stop=None, wait=180, env=env,
        stdin=subprocess.DEVNULL)
    why = "no answer"
    while time.time() - t0 < 240:
        time.sleep(3)
        try:
            now = look(host, a.user)
        except (boardio.Error, OSError, Stop) as e:
            why = str(e).splitlines()[0]
            continue
        if now["started"] < t0 - 5:
            why = "it hasn't restarted"
            continue
        time.sleep(a.settle)
        check(now, commit)
        if first and now["clock"] != first["clock"]:
            raise Stop(f"the first image ran at {first['clock']}, this one at {now['clock']}")
        return now
    raise Stop(f"the board isn't back after the flash: {why}")


def load(directory):
    try:
        with open(os.path.join(directory, "images.json")) as f:
            return json.load(f)
    except (OSError, ValueError) as e:
        raise Stop(f"{directory}: {e} (build makes it)") from e


def cmd_time(a):
    dirs = [a.dir] + ([a.dir2] if a.dir2 else [])
    records = [load(d) for d in dirs]
    if len({r["preset"] for r in records}) > 1:
        raise Stop("the two were built with different presets")
    board, host, why = boardio.pick_target(a.board, None)
    if why:
        raise Stop(why)
    preset = PRESETS.get(board.get("board") or "pico2_w")
    if records[0]["preset"] != preset:
        raise Stop(f"{board['name']} takes images of {preset}, these are {records[0]['preset']}")
    series = [(d, r, o["name"], n) for n in range(1, a.rounds + 1)
              for i in range(max(len(r["orders"]) for r in records))
              for d, r in zip(dirs, records) for o in r["orders"][i:i + 1]]
    if a.dir2:
        same_options(*records)
    lock = os.path.join(ROOT, "tools", "board", "lock.sh")
    where = ["--board", board["name"]]

    def slot(*cmd):
        return subprocess.run([lock, *cmd], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                              text=True, check=False).stdout
    holder = slot("holder", *where).strip()         # nothing when the board is free
    if a.held != (holder == a.who):
        raise Stop(f"{board['name']} is " + ("not yours" if a.held else "yours already: --held"))
    # Two runs may have one name: the slot is this one's when `take` said so, or its note does.
    mine, taken = f"(tools/link-orders.py, process {os.getpid()})", False
    first = None
    try:
        if not a.held:
            run([lock, "take", *where, "--who", a.who, "--expect", f"{len(series) * a.minutes}m",
                 "--note", f"link orders: {len(series)} images timed {mine}"]
                + (["--wait"] if a.wait else []))
            taken = True
        for d, _, name, _ in series:
            for old in os.listdir(d):
                if re.fullmatch(rf"{name}-\d+\.(json|md|log)", old):
                    os.remove(os.path.join(d, old))
        for d, r, name, n in series:
            print(f"{r['commit'][:12]} {name}, round {n}: {time.strftime('%H:%M:%S')}", flush=True)
            before = flash(os.path.join(d, name + ".bin"), r["commit"], board, host, a, first)
            first = first or before
            out = os.path.join(d, f"{name}-{n}")
            cmd = [sys.executable, os.path.join(ROOT, "tools", "board", "bench.py"), "run",
                   "--who", a.who, "--board", board["name"], "--only", a.only, "--no-reboot",
                   "--no-cold", "--repeat", str(a.repeat), "--label", name, "--out", out]
            try:
                text = run(cmd + (["--user", a.user] if a.user else []), stop=signal.SIGINT, wait=90)
                with open(out + ".log", "w") as f:
                    f.write(text)
                check(look(host, a.user), r["commit"], before)
            except BaseException:       # a series that can't be trusted isn't reported
                with contextlib.suppress(FileNotFoundError):
                    os.remove(out + ".json")
                raise
    finally:
        if not a.held and (taken or mine in slot("status", *where).split("\n")[0]):
            slot("release", *where, "--who", a.who)
    return cmd_report(a)


# --- the table ----------------------------------------------------------------------------------

def figures(directory):
    """{figure: {"unit", "better", "orders": {order: [median of each series]}}}"""
    out = {}
    for o in load(directory)["orders"]:
        n = 1
        while os.path.exists(p := os.path.join(directory, f"{o['name']}-{n}.json")):
            with open(p) as f:
                doc = json.load(f)
            for bid, r in doc["results"].items():
                e = out.setdefault(bid, {"unit": r["unit"], "better": r["better"], "orders": {}})
                e["orders"].setdefault(o["name"], []).append(r["value"])
            n += 1
    return out


def summary(f):
    """The figure of each order, their lowest and highest, and the largest difference between two
    series of one image in percent (None when an order has only one)."""
    each = {o: statistics.median(v) for o, v in f["orders"].items()}
    pairs = [(max(v) - min(v)) / statistics.median(v) * 100 for v in f["orders"].values()
             if len(v) > 1 and statistics.median(v)]
    return each, min(each.values()), max(each.values()), \
        max(pairs) if len(pairs) == len(f["orders"]) else None


def verdict(a, b, placed=False):
    """(change in percent, what it is worth) from version a to version b: of the middle order, or,
    with b at a's places (placed), the middle of the changes of each order"""
    (ea, la, ha, na), (eb, lb, hb, nb) = summary(a), summary(b)
    ma, mb = statistics.median(ea.values()), statistics.median(eb.values())
    if not ma:
        return None, ""
    pct = (mb - ma) / ma * 100
    if placed:
        each = [(eb[o] - ea[o]) / ea[o] * 100 for o in ea if o in eb and ea[o]]
        if not each:
            return None, "no order in both"
        pct = statistics.median(each)
    if na is None or nb is None:
        return pct, "an order with one series: no verdict"
    if placed and len(each) < 3:
        return pct, "fewer than three orders: no verdict"
    if placed:
        apart = min(each) > 0 or max(each) < 0
    elif len(ea) < 2 or len(eb) < 2:
        return pct, "one order: no verdict"
    else:
        apart = lb > ha or la > hb
    if not apart or abs(pct) <= max(na, nb):
        return pct, ""
    return pct, "better" if (pct > 0) == (b["better"] == "higher") else "worse"


def table(rows):
    wide = [max(len(r[i]) for r in rows) for i in range(len(rows[0]))]
    return "\n".join("  ".join(c.ljust(w) if i == 0 else c.rjust(w)
                               for i, (c, w) in enumerate(zip(r, wide))).rstrip() for r in rows)


def report(one, two=None, placed=False):
    known = list(benchlib.catalog(benchlib.load_modules()))
    ids = sorted(one, key=lambda i: (known.index(i) if i in known else len(known), i))
    if not two:
        orders = list(dict.fromkeys(o for f in one.values() for o in f["orders"]))
        rows = [["figure", "unit", *orders, "apart", "series"]]
        for i in ids:
            each, lo, hi, noise = summary(one[i])
            rows.append([i, one[i]["unit"], *(benchlib.fmt(each[o]) if o in each else "-"
                                             for o in orders),
                         f"{(hi - lo) / lo * 100:.1f} %" if lo else "-",
                         "-" if noise is None else f"{noise:.1f} %"])
        return table(rows)
    rows = [["figure", "unit", "first", "second", "change", "series", ""]]
    for i in ids:
        if i in two:
            a, b = summary(one[i]), summary(two[i])
            pct, word = verdict(one[i], two[i], placed)
            noise = [n for n in (a[3], b[3]) if n is not None]
            rows.append([i, one[i]["unit"], *(f"{benchlib.fmt(s[1])}..{benchlib.fmt(s[2])}"
                                             for s in (a, b)),
                         "-" if pct is None else f"{pct:+.1f} %",
                         f"{max(noise):.1f} %" if noise else "-", word])
    return table(rows)


def cmd_report(a):
    one = figures(a.dir)
    two = figures(a.dir2) if a.dir2 else None
    if not one or two == {}:
        raise Stop("nothing timed yet")
    first = load(a.dir)["commit"]
    placed = bool(two) and load(a.dir2).get("places_of") == first
    print(report(one, two, placed))
    print("\napart: the slowest order against the fastest. " if not two else
          "\nfirst, second: the fastest and slowest order. " + (
              "change: at equal places, the middle of the orders. " if placed else
              "change: of the middle one. "), end="")
    print("series: the largest difference between two series of one image.")
    if placed:
        for o in load(a.dir2)["orders"]:
            if o["off"]:
                print(f"NOT at equal places in {o['name']}: {len(o['off'])} of {o['of']}: "
                      f"{some(o['off'])}")
    return 0


def main():
    p = argparse.ArgumentParser(description="Time a commit linked in several orders "
                                "(docs/design/code-placement.md).")
    sub = p.add_subparsers(dest="cmd", required=True)
    b = sub.add_parser("build", help="link a commit in several orders")
    b.add_argument("dir", help="a new directory for the images")
    b.add_argument("--tree", default=".", help="the checkout to build, clean (default: this one)")
    b.add_argument("--preset", default="plus2w-release", choices=sorted(PRESETS.values()))
    b.add_argument("--orders", help="default built,r1,r2,r3")
    b.add_argument("--places", metavar="DIR", help="put each function where the images in DIR have it")
    b.add_argument("--jobs", type=int, help="compile this many files at a time")
    t = sub.add_parser("time", help="flash and time them")
    t.add_argument("--who", required=True, help="your name in the board slot")
    t.add_argument("--board", help="the board's name in boards.conf")
    t.add_argument("--user", help="SSH user on the board (default: ssh's own choice)")
    t.add_argument("--only", default="lua,hash", help="bench.py's groups (default lua,hash)")
    t.add_argument("--repeat", type=int, default=5, help="samples of each figure (default 5)")
    t.add_argument("--rounds", type=int, default=2, help="series of each image (default 2)")
    t.add_argument("--settle", type=int, default=20, help="seconds to wait after a start")
    t.add_argument("--minutes", type=int, default=4, help="expected for each image, for the slot")
    t.add_argument("--wait", action="store_true", help="queue for the board")
    t.add_argument("--held", action="store_true", help="the slot is yours already; keep it")
    r = sub.add_parser("report", help="the table again")
    for x in (t, r):
        x.add_argument("dir", help="what build made")
        x.add_argument("dir2", nargs="?", help="another version, to compare")
    a = p.parse_args()
    def stopped(*_):
        for sig in stops:
            signal.signal(sig, signal.SIG_IGN)      # once is enough: what follows cleans up
        with contextlib.suppress(OSError):          # the terminal may be gone
            print("link-orders: stopping (a flash ends first)", file=sys.stderr, flush=True)
        sys.exit(1)
    stops = [sig for sig in (signal.SIGTERM, signal.SIGHUP, signal.SIGINT)
             if signal.getsignal(sig) != signal.SIG_IGN]        # nohup's stays ignored
    for sig in stops:
        signal.signal(sig, stopped)
    try:
        return {"build": cmd_build, "time": cmd_time, "report": cmd_report}[a.cmd](a)
    except (Stop, boardio.Error, OSError) as e:
        print(f"link-orders: {e}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
