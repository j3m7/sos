#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""apart.py [-v] [-with-strex | -only-strex] <file>...: takes program files and shared libraries apart and says where one breaks the rules of docs/design/program-file.md
and shared-code.md §11, more strictly than the loader. Exits 1 if a file breaks one.
-with-strex: a strex is meant, for a variable in the chip's SRAM. -only-strex: says nothing but where there is one."""
import hashlib
import re
import struct
import sys

TWO = 65            # the OS/ABI of an ELF file in two parts
PRIVATE = 0x40000000    # SOS_NOTE_PRIVATE (src/native/abi.h): cc -private-code
RUNS_LINES = 0x20000000     # SOS_NOTE_RUNS_LINES: cc -runs-lines, for programs alone


def lib_note(b, count):
    """The hash that a library's note should have; None: it is a program."""
    for i in range(count):
        kind, off, _, _, size = struct.unpack_from("<5I", b, 52 + 32 * i)
        if kind == 4 and size == 60 and off + size <= len(b):
            return hashlib.sha256(b[:off + 28] + bytes(32) + b[off + 60:]).digest()
    return None


def take_names(tags, needs, library, word, code, rule):
    """A file that has or needs shared libraries: its symbols, as (name, value, bytes, info, other, section)."""
    if not rule(not needs or 4 in tags, "libraries without a table of names") or 4 not in tags:
        return []
    if not rule(all(t in tags for t in (5, 6, 10, 11)) and tags[11] == 16 and library == (14 in tags) and len(needs) <= 4, "the tables of names"):
        return []

    def text(at):
        s = b""
        while at < tags[10] and len(s) < 256:
            at_word = tags[5] + at
            byte = (word(at_word) or 0) & 255
            if not byte:
                return s.decode("latin-1")
            s, at = s + bytes([byte]), at + 1
        rule(False, "a name without an end")
        return ""

    for at in needs + ([tags[14]] if library else []):
        rule(re.fullmatch(r"[A-Za-z0-9_+-][A-Za-z0-9._+-]{0,30}", text(at)), "a library's name")
    buckets, n = word(tags[4]), word(tags[4] + 4)
    if not rule(buckets and n and tags[4] + 8 + 4 * (buckets + n) <= code and tags[6] + 16 * n <= code and tags[5] + tags[10] <= code, "the tables of names"):
        return []
    symbols = [tuple(word(tags[6] + 16 * i + k) for k in (0, 4, 8, 12)) for i in range(n)]
    hashed = set()
    for h in range(buckets):
        i = word(tags[4] + 8 + 4 * h)
        while i and rule(i < n and i not in hashed, "the table of hashes"):
            value = 0
            for c in text(symbols[i][0]).encode("latin-1"):
                value = (value << 4) + c
                value = (value ^ (value & 0xF0000000) >> 24) & 0x0FFFFFFF
            rule(value % buckets == h, "a name in another's place")
            hashed.add(i)
            i = word(tags[4] + 8 + 4 * buckets + 4 * i)
    rule(len(hashed) == n - 1, "names that nobody finds")
    rule(library or all(s[3] >> 16 == 0 for s in symbols), "a program that offers names")
    return symbols


def exclusives(code):
    """Where a strex follows its ldrex, of any size: in PSRAM, where a program's data is, it never stores (RP2350 datasheet, 2.1.6)."""
    load, found = -99, []
    for at in range(0, len(code) - 3, 2):
        one, two = struct.unpack_from("<HH", code, at)
        sized = two >> 4 & 15 in (4, 5, 7, 12, 13, 14, 15)
        if one & 0xFFF0 == 0xE850 and two & 0xF00 == 0xF00 or one & 0xFFF0 == 0xE8D0 and two & 0xF00 == 0xF00 and sized:
            load = at
        elif (one & 0xFFF0 == 0xE840 and two >> 12 != 15 or one & 0xFFF0 == 0xE8C0 and sized and two & 15 < 13) and at - load <= 64:
            found.append(at)
    return found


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
    library = lib_note(b, count)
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
    rule(runs or library is not None, "entry")
    if library is not None:
        rule(two and library == note[28:], "a library's hash isn't its file's (lib-hash.py)")
        note = note[:4] + struct.pack("<I", 12) + note[8:28]
    rule(note and len(note) == 28 and note[:16] == struct.pack("<III4s", 4, 12, 1, b"SOS\0")
         and struct.unpack("<I", note[24:])[0] & ~(PRIVATE | (RUNS_LINES if library is None else 0)) == 0, "the note of a program for SOS")
    rule(two or not data or data & ~31 >= code, "data in the code's last 32 bytes")
    stuck = [f"strex at {at + x:#x}: it never stores in PSRAM, and the program hangs there (our cc: -mplain-atomics; meant: -with-strex)"
             for off, at, size, writable in parts if not writable for x in exclusives(b[off:off + size])]
    if wrong:
        return wrong + stuck

    def word(at):
        for off, start, size, _ in parts:
            if start <= at and at + 4 <= start + size:
                return struct.unpack_from("<I", b, off + at - start)[0]
        return None

    tags, needs = {}, []
    for at in range(dynamic[0], dynamic[0] + dynamic[1], 8) if dynamic else ():
        tag, value = word(at), word(at + 4)
        if not tag:
            break
        if tag == 1 and two:
            needs.append(value)
            continue
        rule(tag in ((3, 17, 18, 19, 4, 5, 6, 10, 11, 14) if two else (17, 18, 19)) and tag not in tags, f"an entry {tag} in the dynamic table")
        tags[tag] = value
    symbols = take_names(tags, needs, library is not None, word, code, rule)
    seen, count_of, length = set(), {}, tags.get(18, 0)
    if two:
        table = tags.get(3, -1)
        rule(dynamic and dynamic[0] + dynamic[1] <= code, "a file in two parts has its dynamic table in the code")
        rule(table % 4 == 0 and data <= table <= end, "where r9 leads to")
        rule(not length or tags.get(17, 0) + length <= code, "a file in two parts has its relocations in the code")
    rule(length % 8 == 0 and (not length or tags.get(19) == 8), "table of relocations")
    for at in range(tags.get(17, 0), tags.get(17, 0) + length, 8):
        where, info = word(at), word(at + 4)
        kind, symbol = info & 255, info >> 8
        if symbols and symbol:                  # by a name: the library's, or offered by this one
            rule(kind in (2, 21, 163, 164) and symbol < len(symbols), "a relocation with a name")
            info = 164 if kind == 164 else 115
        elif symbols and info == 163:           # the address of a descriptor that the loader makes
            info = 115
        words = {where, where + 4} if two and info == 164 and where is not None else {where}
        if not rule(info in ((114, 115, 164) if two else (23,)) and where is not None and data and data <= where
                    and max(words) + 4 <= end and not words & seen, "a relocation"):
            break
        seen |= words
        if kind == 164 and not (symbols and symbol):
            rule((word(where) or 0) & 1 and word(where) < code and word(where + 4) == 0, "a function's descriptor")
        elif not two:
            rule((word(where) or 0) & ~1 <= end, "a relocated word")    # in two parts it may lie outside: §8.1
        count_of[info] = count_of.get(info, 0) + 1
    if verbose:
        print(f"{'two parts' if two else 'one part'}, code {code}, data {end - data if data else 0}, "
              f"relocations {sum(count_of.values())}, "
              f"heap {struct.unpack_from('<I', note, 20)[0]}")
    return wrong + stuck


def main():
    options = [a for a in sys.argv[1:] if a in ("-v", "-with-strex", "-only-strex")]
    failed = False
    for name in [a for a in sys.argv[1:] if a not in options]:
        for text in sorted(set(take_apart(name, "-v" in options))):
            if "-with-strex" in options and text.startswith("strex") or "-only-strex" in options and not text.startswith("strex"):
                continue
            print(f"{name}: {text}")
            failed = True
    sys.exit(failed)


if __name__ == "__main__":
    main()
