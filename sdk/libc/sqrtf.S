/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Julio Martinez
 *
 * sqrtf() by the processor's own instruction, for programs of our own compiler, in place of musl's in whole numbers. It rounds right, as
 * IEEE 754 says; a program starts with rounding to nearest and with subnormal numbers as they are (FPSCR 0). -0 stays -0. A number below
 * zero gives a NaN, maybe with other bits than musl's. tests/libc/sqrtf-all.c compares every float with the PC's. */
    .syntax unified
    .arch armv8-m.main
    .text
    .global sqrtf
    .hidden sqrtf
    .type sqrtf, %function
    .thumb_func
sqrtf:                          /* the number is in r0, and the result, as in all calls here */
    vmov s0, r0
    vsqrt.f32 s0, s0
    vmov r0, s0
    bx lr
    .size sqrtf, . - sqrtf
