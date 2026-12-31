#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""apart.py [-v] <file>...: takes program files apart and says where one breaks the rules: YAFF 6 by SOS's
docs/design/native.md §12.1, ELF by docs/design/program-file.md, more strictly than the loader. Every fix-up's target is compared with the address the linker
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
TWO = 65            # the OS/ABI of an ELF file in two parts


def take_elf(b, verbose):
    wrong = []

    def rule(holds, text):
        if not holds:
            wrong.append(text)
        return holds

    head = struct.unpack_from("<16sHHIIIIIHHHHHH", b.ljust(52, b"\0"))
    entry, count = head[4], head[10]
    if not rule(len(b) >= 52 and head[0] == b"\x7fELF\1\1\1" + bytes([b[7]]) + bytes(8)
                and b[7] in (0, TWO) and head[1:4] == (3, 40, 1)
                and head[7] >> 24 == 5 and head[9] == 32, "header"):
        return wrong
    if not rule(1 <= count <= 8 and head[5] == 52 and 52 + 32 * count <= len(b), "program headers"):
        return wrong
    two = b[7] == TWO                   # code and data at any distance (-mfdpic)
    parts, end, code, data, dynamic, note, runs = [], 0, 0, 0, None, None, False
    for i in range(count):
        kind, off, at, _, size, memory, flags, align = struct.unpack_from("<8I", b, 52 + 32 * i)
        if kind == 1 and memory:
            rule(align & (align - 1) == 0 and align <= 4096 and off % max(align, 1) == at % max(align, 1), "alignment")
            rule(size <= memory and off + size <= len(b) and at >= end, "a segment's place")
            rule(flags & 3 != 3, "a segment to write and to run")
            rule(not data or flags & 2, "code behind data")
            rule(flags & 2 or size == memory, "code without bytes in the file")
            runs = runs or bool(flags & 1 and entry & 1 and at < entry < at + size)
            end = at + memory
            parts.append((off, at, size, flags & 2))
            if flags & 2:
                data = data or at
            else:
                code = end
        elif kind == 2:
            dynamic = at, size
        elif kind == 4:
            note = b[off:off + size]
        else:
            rule(kind in (1, 0x6474E551), f"a segment of type {kind:#x}")
    rule(runs, "entry")
    rule(note and len(note) == 28 and note[:16] == struct.pack("<III4s", 4, 12, 1, b"SOS\0")
         and note[24:] == bytes(4), "the note of a program for SOS")
    rule(two or not data or data & ~31 >= code, "data in the code's last 32 bytes")
    if wrong:
        return wrong

    def word(at):
        for off, start, size, _ in parts:
            if start <= at and at + 4 <= start + size:
                return struct.unpack_from("<I", b, off + at - start)[0]
        return None

    tags = {}
    for at in range(dynamic[0], dynamic[0] + dynamic[1], 8) if dynamic else ():
        tag, value = word(at), word(at + 4)
        if not tag:
            break
        rule(tag in ((3, 17, 18, 19) if two else (17, 18, 19)) and tag not in tags, f"an entry {tag} in the dynamic table")
        tags[tag] = value
    seen, count_of, length = set(), {}, tags.get(18, 0)
    if two:
        table = tags.get(3, -1)
        rule(dynamic and dynamic[0] + dynamic[1] <= code, "a file in two parts has its dynamic table in the code")
        rule(table % 4 == 0 and data <= table <= end, "where r9 leads to")
        rule(not length or tags.get(17, 0) + length <= code, "a file in two parts has its relocations in the code")
    rule(length % 8 == 0 and (not length or tags.get(19) == 8), "table of relocations")
    for at in range(tags.get(17, 0), tags.get(17, 0) + length, 8):
        where, info = word(at), word(at + 4)
        words = {where, where + 4} if two and info == 164 and where is not None else {where}
        if not rule(info in ((114, 115, 164) if two else (23,)) and where is not None and data and data <= where
                    and max(words) + 4 <= end and not words & seen, "a relocation"):
            break
        seen |= words
        if info == 164:
            rule((word(where) or 0) & 1 and word(where) < code and word(where + 4) == 0, "a function's descriptor")
        elif not two:
            rule((word(where) or 0) & ~1 <= end, "a relocated word")    # in two parts it may lie outside: §8.1
        count_of[info] = count_of.get(info, 0) + 1
    if verbose:
        print(f"{'two parts' if two else 'one part'}, code {code}, data {end - data if data else 0}, "
              f"relocations {sum(count_of.values())}, "
              f"heap {struct.unpack_from('<I', note, 20)[0]}")
    return wrong


def take_apart(name, verbose):
    b = open(name, "rb").read()
    if b[:4] == b"\x7fELF":
        return take_elf(b, verbose)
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
