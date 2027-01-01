/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Julio Martinez
 *
 * The memory functions of the run-time ABI for ARM (RTABI32, 4.3.4), which compilers call to copy and to clear structures, by
 * memcpy(), memmove() and memset(). They give nothing back, and may change what any call may: r0 to r3, r12, lr and the flags.
 * The names with 4 and 8 promise an alignment; the functions see for themselves.
 *
 * A jump is right only where those three are in the same file: in a program that has the library in it, and in the shared library. A
 * program that uses the shared one takes these names from the compiler's library (lib/thumb-mem.c there), which loads r9 again. */
    .syntax unified
    .thumb
    .text

    .hidden memcpy
    .hidden memmove
    .hidden memset

#define NAME(name) .global name; .hidden name; .type name, %function; .thumb_func; name:
#define NAMES(name) NAME(name) NAME(name ## 4) NAME(name ## 8)

NAMES(__aeabi_memcpy)
    b.w memcpy

NAMES(__aeabi_memmove)
    b.w memmove

NAMES(__aeabi_memset)           /* (where, how many, what), unlike memset() */
    mov r3, r1
    mov r1, r2
    mov r2, r3
    b.w memset

NAMES(__aeabi_memclr)           /* (where, how many) */
    mov r2, r1
    mov r1, #0
    b.w memset
