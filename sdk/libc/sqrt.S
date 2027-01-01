/* SPDX-License-Identifier: GPL-3.0-or-later AND BSD-3-Clause
 * Copyright (C) 2026 Julio Martinez
 *
 * sqrt() by the RP2350's double-precision coprocessor, for programs of our own compiler (sdk/README.md).
 *
 * The coprocessor's instructions, and those between them, are the sequence "with correct rounding" of the Raspberry Pi Pico SDK
 * (src/rp2_common/hardware_dcp/include/hardware/dcp_canned.inc.S), which is under this licence. A program that is passed on has to
 * have it with it:
 *
 * Copyright 2020 (c) 2020 Raspberry Pi (Trading) Ltd.
 *
 * Redistribution and use in source and binary forms, with or without modification, are permitted provided that the
 * following conditions are met:
 *
 * 1. Redistributions of source code must retain the above copyright notice, this list of conditions and the following
 *    disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright notice, this list of conditions and the following
 *    disclaimer in the documentation and/or other materials provided with the distribution.
 *
 * 3. Neither the name of the copyright holder nor the names of its contributors may be used to endorse or promote products
 *    derived from this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES,
 * INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
 * DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
 * SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY,
 * WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF
 * THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE. */

/* The root of a normal number is a normal number, rounded right by the coprocessor. The others are for musl's sqrt(), which is
 * __sqrt_soft here (tools/libc.sh): zero, subnormal and negative numbers, infinity and NaN, those from 2^1010 on, for a check in one
 * instruction, and all when this program may not use the coprocessor. The compiler's library has the word that says so
 * (lib/thumb-has.S there).
 *
 * With the chip's table for 1/sqrt(X), for all numbers: 1/sqrt(X) is less than 2^-28.4 off after the two steps, what the root's upper half
 * leaves fits into its word, and the root is off by less than a third of half a unit before the last step, which then rounds it right
 * (tests/sqrt-proof.c). The table is an RP2350 A2's, and an A4 has the same. On a newer chip
 * run tests/dcp-tables.c first. */
    .syntax unified
    .arch armv8-m.main
    .text

    .hidden __thumb_dcp_open
    .align 2
where:
#ifdef __FDPIC__
    .word __thumb_dcp_open(GOTOFF)
#else
    .word __thumb_dcp_open - . - 12
#endif
    .global sqrt
    .hidden sqrt
    .type sqrt, %function
    .thumb_func
sqrt:
    ldr r12, where
#ifdef __FDPIC__
    add r12, r9
#else
    add r12, pc                 /* 12 after the word */
#endif
    ldr r12, [r12]
    cmp r12, #0
    beq __sqrt_soft
    sub r12, r1, #0x00100000    /* exponents 1 to 2032, as in the format, and no sign */
    cmp r12, #0x7f000000
    bhs __sqrt_soft
    mcrr p4, #1, r0, r1, c0
    cdp p4, #2, c0, c0, c1, #0  /* half the exponent, and the mantissa m from 1 to 4 */
    mrrc p4, #4, r2, r3, c1     /* about 1/sqrt(m), and m's upper half */
    umull r0, r1, r2, r2
    umull r0, r1, r1, r3
    lsl r1, r1, #3
    sub r1, r1, #0x80000000
    smmlsr r2, r2, r1, r2       /* better */
    umull r0, r1, r2, r2
    umull r0, r1, r1, r3
    lsrs r0, r0, #28
    adc r1, r0, r1, lsl #4
    smmulr r0, r1, r2
    sub r2, r2, r0, asr #1      /* and once more */
    umull r0, r1, r2, r3
    lsr r1, r1, #1              /* the root's upper half */
    umull r3, r0, r1, r1
    mrrc p4, #6, r0, r12, c4
    sub r3, r0, r3
    smmulr r3, r3, r2
    add r1, r1, r3, asr #28
    lsl r3, r3, #4
    bic r3, r3, #255            /* up to half a unit: is its square larger than m? */
    orr r3, r3, #128
    umull r12, r2, r3, r3
    mul r12, r1, r1
    umlal r2, r12, r1, r3
    umlal r2, r12, r1, r3
    sub r12, r12, r0
    orr r3, r3, r12, lsr #24
    sub r3, r3, #11
    mcrr p4, #5, r3, r1, c0
    cdp p4, #8, c0, c0, c0, #1
    mrrc p4, #9, r0, r1, c0
    bx lr
    .size sqrt, . - sqrt
