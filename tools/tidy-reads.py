#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""The host tests' compile database without its repeats, for tools/tidy.sh.

  tools/tidy-reads.py <compile_commands.json> <output directory>      the files' paths on stdin

clang-tidy reads a file once for every entry it has in the database, and each test program that
builds a source adds one: src/fs/fs.c had over 100. Most differ only in what the source never
looks at. This writes <output directory>/compile_commands.json with the entries of the files
named, less each one that would read the same text as an entry kept. Two entries of a file do
when all of these are the same:

  - the files they include, in order, as clang-scan-deps finds them with the entry's own
    command (a stub or the real header, a header behind an #if), and which kind of include
    directory they are in (clang-tidy says nothing about those from an -isystem one);
  - each -D and -U whose name those files mention, in order. A name also counts as mentioned when
    another such flag's value has it, or when something pastes tokens (##) and the name can be
    put together from their words;
  - the include directories themselves, if a file of ours or a flag asks __has_include, or a file
    is below directories of two kinds;
  - every other option.

<output directory>/counts has how many are kept of each file, "<file> <n>" a line.

In doubt an entry is kept: one the scan has no answer for, one with a response file (@file) or
an option that hands others on (-Wp, -Xclang), a file it includes that can't be read. Prints one
line, "<entries> <kept> <kept in doubt>".

Exits 1, with nothing to use, when the scan fails, its answer fits no entry at all, or a file
named has no entry: the caller then reads every entry (tools/tidy.sh says so).
"""
import json
import os
import re
import shlex
import subprocess
import sys

WORD = re.compile(r"\w+")
DIRS = ("-I", "-isystem", "-iquote", "-idirafter")


def split_rules(text):
    """make's rules as {target: [prerequisites]}; a target seen twice is None."""
    rules = {}
    for line in text.replace("\\\n", " ").splitlines():
        target, colon, deps = line.partition(": ")
        if not colon:
            continue
        target = target.strip()
        rules[target] = None if target in rules else deps.split()
    return rules


def options(entry):
    """An entry's command as (output, macros, include directories, the rest), or None if it has
    something this doesn't take apart."""
    words = entry.get("arguments") or shlex.split(entry["command"])
    out, macros, dirs, rest = None, [], [], []
    it = iter(words)
    for w in it:
        if w.startswith(("@", "-Wp,", "-X", "--")):     # may hold a macro or a directory
            return None
        kind = next((d for d in DIRS if w.startswith(d)), None)
        if w == "-o":
            out = next(it, None)
        elif w[:2] in ("-D", "-U"):
            macros.append((w[:2], w[2:] or next(it, "")))
        elif kind:
            dirs.append((kind, w[len(kind):] or next(it, "")))
        else:
            rest.append(w)
    return (out, macros, dirs, rest) if out else None


def analyzed(entry):
    """The entry with the macro clang-tidy's analyzer defines, for the scan."""
    e = dict(entry)
    if "arguments" in e:
        e["arguments"] = e["arguments"] + ["-D__clang_analyzer__"]
    else:
        e["command"] += " -D__clang_analyzer__"
    return e


def pasting(text):
    """Whether it may paste tokens: ##, or the same in digraphs."""
    return "##" in text or "%:%:" in text


class Texts:
    """The words of each file, and whether it pastes tokens or asks __has_include."""

    def __init__(self):
        self.seen = {}

    def of(self, path):
        if path not in self.seen:
            with open(path, encoding="utf-8", errors="replace") as f:
                text = f.read()
            self.seen[path] = (frozenset(WORD.findall(text)), pasting(text),
                               "__has_include" in text)
        return self.seen[path]


def key(entry, rules, texts):
    """What an entry reads, to compare; None when that isn't known."""
    parts = options(entry)
    if not parts:
        return None
    out, macros, dirs, rest = parts
    deps = rules.get(out)
    here = entry["directory"]
    if not deps or any("\\" in d or "$" in d for d in deps):
        return None
    # As the compiler spells them: --header-filter goes by that.
    deps = [os.path.join(here, d) for d in deps]
    if os.path.normpath(deps[0]) != os.path.normpath(os.path.join(here, entry["file"])):
        return None
    words, pastes, asks = set(), False, False
    for d in deps:
        try:
            w, paste, ask = texts.of(d)
        except OSError:
            return None
        words |= w
        pastes |= paste
        # The compiler's and libc's headers ask it about each other, wherever ours are.
        asks |= ask and not os.path.normpath(d).startswith("/usr/")
    pastes |= any(pasting(text) for _, text in macros)
    asks |= any("__has_include" in text for _, text in macros)

    def mentioned(name):
        if name in words or not pastes:
            return name in words
        ends = {0}              # how far the name can be put together from their words
        for i in range(1, len(name) + 1):
            if any(name[j:i] in words for j in ends):
                ends.add(i)
        return len(name) in ends

    under = [(k, os.path.normpath(os.path.join(here, i)) + "/") for k, i in dirs]

    def name_of(text):
        return re.split(r"[=(]", text, maxsplit=1)[0]

    # A mentioned flag's value brings its own words, until no other flag is reached.
    used = set()
    more = True
    while more:
        more = False
        for k, (_, text) in enumerate(macros):
            if k not in used and mentioned(name_of(text)):
                used.add(k)
                words.update(WORD.findall(text))
                more = True
    kinds = tuple(tuple(sorted({k for k, i in under if d.startswith(i)}))
                  for d in map(os.path.normpath, deps))
    # One in directories of two kinds: which of them it was found by takes all of them to tell.
    asks |= any(len(k) > 1 for k in kinds)
    return (entry["file"], tuple(deps), kinds,
            tuple(m for k, m in enumerate(macros) if k in used),
            tuple(dirs) if asks else (), tuple(rest), here if asks else "")


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    want = {line.rstrip("\n") for line in sys.stdin if line.strip()}
    out = sys.argv[2]
    with open(sys.argv[1], encoding="utf-8") as f:
        entries = [e for e in json.load(f) if e["file"] in want]
    missing = want - {e["file"] for e in entries}
    if missing:
        # clang-tidy would make a command up from a neighbour's.
        sys.exit(f"tidy-reads: no entry for {min(missing)}")
    scan = os.path.join(out, "scan")
    os.makedirs(scan, exist_ok=True)
    with open(os.path.join(scan, "compile_commands.json"), "w", encoding="utf-8") as f:
        json.dump([analyzed(e) for e in entries], f)
    try:
        r = subprocess.run(["clang-scan-deps", "-compilation-database",
                            os.path.join(scan, "compile_commands.json"), "-format", "make",
                            "-j", str(os.cpu_count() or 4)], capture_output=True, text=True,
                           check=False)
    except OSError as e:
        sys.exit(f"tidy-reads: clang-scan-deps didn't run ({e})")
    if r.returncode:
        sys.exit(f"tidy-reads: clang-scan-deps failed:\n{r.stderr[-2000:]}")
    rules, texts = split_rules(r.stdout), Texts()
    kept, seen, doubt = [], set(), 0
    for e in entries:
        k = key(e, rules, texts)
        if k is None:
            doubt += 1
        elif k in seen:
            continue
        else:
            seen.add(k)
        kept.append(e)
    if entries and doubt == len(entries):
        sys.exit("tidy-reads: clang-scan-deps gave no usable answer for any entry")
    with open(os.path.join(out, "compile_commands.json"), "w", encoding="utf-8") as f:
        json.dump(kept, f)
    count = dict.fromkeys(sorted(want), 0)
    for e in kept:
        count[e["file"]] += 1
    with open(os.path.join(out, "counts"), "w", encoding="utf-8") as f:
        f.writelines(f"{name} {n}\n" for name, n in count.items())
    print(len(entries), len(kept), doubt)


if __name__ == "__main__":
    main()
