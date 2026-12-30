#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""lost.py <program>...: looks in a program's code for a value loaded into a borrowed register and lost.

The compiler pushes a register, uses it, and pops it. If all that lies between is a load into that same register, the
loaded value is gone, and an offset from the stack pointer may be the wrong one: a mistake of the compiler
(patches/borrowed-registers.patch). A register saved in the frame instead is left out: spilled values look the same.
"""
import struct
import sys


def pushed(a, b):
    """(size, register) if these halfwords push one register."""
    if a & 0xff00 == 0xb400 and (a & 0xff).bit_count() == 1:
        return 2, (a & 0xff).bit_length() - 1
    if a == 0xf84d and b & 0xfff == 0xd04:                      # str.w rN, [sp, #-4]!
        return 4, b >> 12
    return None


def popped(a, b):
    """The register, if these halfwords pop one."""
    if a & 0xff00 == 0xbc00 and (a & 0xff).bit_count() == 1:
        return (a & 0xff).bit_length() - 1
    if a == 0xf85d and b & 0xfff == 0xb04:                      # ldr.w rN, [sp], #4
        return b >> 12
    return None


def loaded(a, b):
    """(size, registers) if these halfwords load from memory."""
    if a & 0xf800 in (0x4800, 0x9800):                          # from the code, from the stack
        return 2, {a >> 8 & 7}
    if a & 0xf800 in (0x6800, 0x7800, 0x8800) or a & 0xfe00 in (0x5600, 0x5800, 0x5a00, 0x5c00, 0x5e00):
        return 2, {a & 7}
    if a & 0xfe50 == 0xe850 and a & 0x0120:                     # ldrd
        return 4, {b >> 12, b >> 8 & 15}
    if a & 0xfe10 == 0xf810:
        return 4, {b >> 12}
    return None


def lost(code):
    half = struct.unpack(f"<{len(code) // 2}H", code[:len(code) // 2 * 2]) + (0,) * 6
    for i in range(len(half) - 6):
        save = pushed(half[i], half[i + 1])
        if not save:
            continue
        j = i + save[0] // 2
        load = loaded(half[j], half[j + 1])
        if load and save[1] in load[1]:
            k = j + load[0] // 2
            if popped(half[k], half[k + 1]) == save[1]:
                yield i * 2, save[1]


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    found = 0
    for name in sys.argv[1:]:
        with open(name, "rb") as f:
            for at, register in lost(f.read()):
                print(f"{name}: at 0x{at:x} a value is loaded into r{register} and lost", file=sys.stderr)
                found += 1
    if found:
        sys.exit(1)
    print(f"lost.py: no loaded value is lost in {len(sys.argv) - 1} programs")


if __name__ == "__main__":
    main()
