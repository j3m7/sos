#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""apart.py [-v] <file>...: takes program files apart and says where one breaks the rules of docs/design/program-file.md,
more strictly than the loader. Exits 1 if a file breaks one."""
import struct
import sys

TWO = 65            # the OS/ABI of an ELF file in two parts


def take_apart(name, verbose):
    with open(name, "rb") as f:
        b = f.read()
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
