/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Julio Martinez
 *
 * memcpy() for the Cortex-M33. Forwards, and never a byte ahead: what is loaded is stored before anything behind it is loaded, except
 * within 16 bytes, and those are stored in one go. So it is right for an overlap too when the target lies lower: memmove() uses that.
 * Words may lie at any address; the processor takes one cycle more for those across a word's border. */
    .syntax unified
    .thumb
    .text
    .align 2
    .global memcpy
    .type memcpy, %function
    .thumb_func
memcpy:
    mov r12, r0                     /* r0 stays: it is the result */
    cmp r2, #16
    bhs .Llong
.Lshort:                            /* the lower 4 bits of r2 say how much is left */
    lsls r3, r2, #29                /* carry: 8, negative: 4 */
    bcc 1f
    ldr r3, [r1], #4
    str r3, [r12], #4
    ldr r3, [r1], #4
    str r3, [r12], #4
1:  bpl 2f
    ldr r3, [r1], #4
    str r3, [r12], #4
2:  lsls r3, r2, #31                /* carry: 2, negative: 1 */
    bcc 3f
    ldrh r3, [r1], #2
    strh r3, [r12], #2
3:  bpl 4f
    ldrb r3, [r1]
    strb r3, [r12]
4:  bx lr

.Llong:                             /* the target to a word's border first */
    ands r3, r0, #3
    beq 2f
    rsb r3, r3, #4
    sub r2, r2, r3
    lsls r3, r3, #31
    bpl 1f
    ldrb r3, [r1], #1
    strb r3, [r12], #1
1:  bcc 2f
    ldrh r3, [r1], #2
    strh r3, [r12], #2
2:  cmp r2, #64
    blo 3f
    tst r1, #3
    beq .Lblocks
3:  subs r2, r2, #16
    blo .Lshort
4:  ldr r3, [r1], #4
    str r3, [r12], #4
    ldr r3, [r1], #4
    str r3, [r12], #4
    ldr r3, [r1], #4
    str r3, [r12], #4
    ldr r3, [r1], #4
    str r3, [r12], #4
    subs r2, r2, #16
    bhs 4b
    b .Lshort

.Lblocks:                           /* both at a word's border, 64 bytes or more */
    push {r4-r7}
    sub r2, r2, #32
5:  ldmia r1!, {r4-r7}
    stmia r12!, {r4-r7}
    ldmia r1!, {r4-r7}
    stmia r12!, {r4-r7}
    subs r2, r2, #32
    bhs 5b
    lsls r3, r2, #28                /* carry: 16 */
    bcc 6f
    ldmia r1!, {r4-r7}
    stmia r12!, {r4-r7}
6:  pop {r4-r7}
    b .Lshort
    .size memcpy, .-memcpy
