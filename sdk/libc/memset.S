/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Julio Martinez
 *
 * memset() for the Cortex-M33. */
    .syntax unified
    .thumb
    .text
    .align 2
    .global memset
    .type memset, %function
    .thumb_func
memset:
    mov r12, r0                     /* r0 stays: it is the result */
    uxtb r1, r1
    orr r1, r1, r1, lsl #8
    orr r1, r1, r1, lsl #16
    cmp r2, #16
    bhs .Llong
.Lshort:                            /* the lower 4 bits of r2 say how much is left */
    lsls r3, r2, #29                /* carry: 8, negative: 4 */
    bcc 1f
    str r1, [r12], #4
    str r1, [r12], #4
1:  bpl 2f
    str r1, [r12], #4
2:  lsls r3, r2, #31                /* carry: 2, negative: 1 */
    bcc 3f
    strh r1, [r12], #2
3:  bpl 4f
    strb r1, [r12]
4:  bx lr

.Llong:                             /* to a word's border first */
    ands r3, r0, #3
    beq 2f
    rsb r3, r3, #4
    sub r2, r2, r3
    lsls r3, r3, #31
    bpl 1f
    strb r1, [r12], #1
1:  bcc 2f
    strh r1, [r12], #2
2:  mov r3, r1
    subs r2, r2, #32
    blo 4f
3:  strd r1, r3, [r12]
    strd r1, r3, [r12, #8]
    strd r1, r3, [r12, #16]
    strd r1, r3, [r12, #24]
    add r12, r12, #32
    subs r2, r2, #32
    bhs 3b
4:  lsls r3, r2, #28                /* carry: 16 */
    bcc .Lshort
    str r1, [r12], #4
    str r1, [r12], #4
    str r1, [r12], #4
    str r1, [r12], #4
    b .Lshort
    .size memset, .-memset
