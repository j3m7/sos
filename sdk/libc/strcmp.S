/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Julio Martinez
 *
 * strcmp() for the Cortex-M33: a word at a time when both strings lie alike in their words, otherwise a byte at a time. Whole words
 * are read only at a word's border, and only when the string isn't over before: so never beyond the word that has its end. */
    .syntax unified
    .thumb
    .text
#ifdef __SOS_SHARED__            /* each program has its own beside the shared library (tools/libc-so.sh) */
    .hidden strcmp
#endif
    .align 2
    .global strcmp
    .type strcmp, %function
    .thumb_func
strcmp:
    ldrb r2, [r0]
    ldrb r3, [r1]
    cmp r2, #1                      /* carry: it isn't the end */
    it cs
    cmpcs r2, r3
    bne .Lout
    eor r2, r0, r1
    tst r2, #3
    bne .Lbytes

    ands r12, r0, #3                /* the bytes before the strings count as the same, and not as an end */
    beq 2f
    lsl r12, r12, #3
    mov r3, #-1
    lsl r3, r3, r12
    mvn r12, r3
    bic r0, r0, #3
    bic r1, r1, #3
    ldr r2, [r0], #4
    ldr r3, [r1], #4
    orr r2, r2, r12
    orr r3, r3, r12
    b 1f
    .align 2
2:  ldr r2, [r0], #4
    ldr r3, [r1], #4
1:  sub r12, r2, #0x01010101        /* a byte that is 0 gets its highest bit; the ones above it may, too */
    bic r12, r12, r2
    ands r12, r12, #0x80808080
    it eq
    cmpeq r2, r3
    beq 2b
    eor r0, r2, r3
    orr r12, r12, r0
    rbit r12, r12                   /* the lowest bit that says so is in the first such byte */
    clz r12, r12
    bic r12, r12, #7
    lsr r2, r2, r12
    lsr r3, r3, r12
    uxtb r2, r2
    uxtb r3, r3
    subs r0, r2, r3
    bx lr

    .align 2
.Lbytes:
    ldrb r2, [r0, #1]
    ldrb r3, [r1, #1]
    cmp r2, #1                      /* carry: it isn't the end */
    it cs
    cmpcs r2, r3
    bne .Lout
    ldrb r2, [r0, #2]!
    ldrb r3, [r1, #2]!
    cmp r2, #1                      /* carry: it isn't the end */
    it cs
    cmpcs r2, r3
    beq .Lbytes
.Lout:
    subs r0, r2, r3
    bx lr
    .size strcmp, .-strcmp
