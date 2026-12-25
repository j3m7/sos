#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""apart.py [-v] <file>...: takes program files (YAFF 6) apart by the rules of SOS's docs/design/native.md
§12.1 and says where one breaks them. Every fix-up's target is compared with the address the linker
wrote in its place. Exits 1 if a file breaks a rule."""
import struct
import sys

FIELDS = """magic:4s type:B arch:H version:B code:I init:I data:I bss:I entry:I libraries:H align:B separate:B
major:H minor:H symbol_relocs:I local_relocs:I data_relocs:I copy_relocs:I exports:I imports:I got:I got_plt:I
plt:I arch_at:I libraries_at:I relocs_at:I imports_at:I exports_at:I text_at:I import_lookup_at:I
export_lookup_at:I import_hash_at:I export_hash_at:I stack:I heap:I constants:I data_align:I data_phase:I
memory:I debug_at:I debug:I""".split()
NAMES, KINDS = zip(*(f.split(":") for f in FIELDS))
HEADER = struct.Struct("<" + "".join(KINDS))
CODE, DATA = 0, 1


def take_apart(name, verbose):
    b = open(name, "rb").read()
    wrong = []

    def rule(holds, text):
        if not holds:
            wrong.append(text)

    def words(at, n=1):
        return struct.unpack_from(f"<{n}I", b, at)

    if len(b) < HEADER.size + 12:
        return ["too short"]
    h = dict(zip(NAMES, HEADER.unpack_from(b)))
    rule(h["magic"] == b"YAFF" and h["version"] == 6, "magic or version")
    rule(h["type"] == 1 and h["arch"] == 4, "not a program for this processor")
    rule(h["separate"] == 1, "code and data aren't separate")
    rule(h["libraries"] == 0 and h["imports"] == 1, "imports")
    rule(h["exports"] == 1 and h["symbol_relocs"] == 0, "names (-fvisibility=hidden is missing)")
    rule(h["copy_relocs"] == 0 and h["init"] == 0, "a part that isn't used")
    rule(HEADER.size <= h["arch_at"] <= len(b) - 12, "architecture section")
    if wrong:
        return wrong
    size, arch, _fpu, abi, flags, _, needs = struct.unpack_from("<HBBBBHI", b, h["arch_at"])
    rule(size >= 12 and arch == h["arch"] and flags & 1, "architecture section")
    rule(needs & ~1 == 0, "needs hardware that is closed")
    end = h["debug_at"] or len(b)
    text = h["code"] + h["plt"]
    constants_at = h["text_at"] + text
    got_at = constants_at + h["data"]
    region = h["data"] + h["bss"]
    rule(h["got"] % 8 == 0 and h["got"] >= 32, "table of addresses")
    rule(got_at + h["got"] == end, "the sections don't end where the file does")
    rule(h["entry"] & 1 and h["entry"] < h["code"], "entry")
    rule(h["constants"] <= h["data"], "constants")
    align = h["data_align"]
    rule(align and align & (align - 1) == 0 and h["data_phase"] < align, "alignment")
    relocs = h["local_relocs"] + h["data_relocs"]
    rule(h["relocs_at"] + 8 * relocs <= min(h["text_at"], len(b)), "relocations")
    if wrong:
        return wrong

    linked = text                       # the constants' address as the linker had it
    while not h["constants"] and linked % align != h["data_phase"]:
        linked += 1

    def target(section, offset, what):
        rule(section in (CODE, DATA), f"{what}: section {section}")
        rule(offset < text if section == CODE else offset <= region, f"{what}: target {offset:#x}")
        return offset if section == CODE else linked + offset

    named, at = set(), h["relocs_at"]
    for i in range(h["local_relocs"]):
        place, offset = words(at + 8 * i, 2)
        rule(place >> 2 < h["got"] // 8, "local relocation's place")
        named.add(place >> 2)
        t = target(place & 3, offset, "local relocation")
        if verbose:
            print(f"  table[{place >> 2}] = {t:#x}")
    at += 8 * h["local_relocs"]
    for i in range(h["data_relocs"]):
        place, source = words(at + 8 * i, 2)
        rule(place <= h["data"] - 4, f"data relocation's place {place:#x}")
        t = target(source & 3, source >> 2, "data relocation")
        if not wrong:
            rule(words(constants_at + place)[0] == t, f"data[{place:#x}] isn't what the linker wrote")
        if verbose:
            print(f"  data[{place:#x}] = {t:#x}")
    labels = 0
    for i in range(3, h["got"] // 8):
        value = words(got_at + 8 * i)[0]
        if i not in named and value:
            rule(value & 1 and value < text, f"table[{i}] holds {value:#x} and nothing says what it is")
            labels += 1
    if verbose:
        print("  " + ", ".join(f"{k} {v}" for k, v in h.items() if v and k != "magic"))
    print(f"{name}: {len(b)} bytes; code {text}, data {h['data']}, zeroed {h['bss']}, "
          f"fix-ups {relocs}, labels {labels}: {'WRONG' if wrong else 'ok'}")
    return wrong


def main():
    verbose = "-v" in sys.argv[1:]
    failed = False
    for name in [a for a in sys.argv[1:] if a != "-v"]:
        for text in sorted(set(take_apart(name, verbose))):
            print(f"{name}: {text}")
            failed = True
    sys.exit(failed)


if __name__ == "__main__":
    main()
