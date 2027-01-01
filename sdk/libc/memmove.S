/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Julio Martinez
 *
 * memmove() for the Cortex-M33: memcpy() when the target begins below the source or behind its end, otherwise backwards. */
    .syntax unified
    .thumb
    .text

    .hidden memcpy
    .align 2
    .global memmove
    .type memmove, %function
    .thumb_func
memmove:
    subs r3, r0, r1                 /* below the source: a large number */
    cmp r3, r2
    bhs memcpy
    add r1, r1, r2
    add r3, r0, r2
    cmp r2, #16
    blo .Lshort
    lsls r12, r3, #31               /* the target's end to a word's border; carry: 2, negative: 1 */
    bpl 1f
    ldrb r12, [r1, #-1]!
    strb r12, [r3, #-1]!
    sub r2, r2, #1
1:  bcc 2f
    ldrh r12, [r1, #-2]!
    strh r12, [r3, #-2]!
    sub r2, r2, #2
2:  subs r2, r2, #16
    blo .Lshort
    tst r1, #3
    beq .Lblocks
3:  ldr r12, [r1, #-4]!
    str r12, [r3, #-4]!
    ldr r12, [r1, #-4]!
    str r12, [r3, #-4]!
    ldr r12, [r1, #-4]!
    str r12, [r3, #-4]!
    ldr r12, [r1, #-4]!
    str r12, [r3, #-4]!
    subs r2, r2, #16
    bhs 3b
.Lshort:                            /* the lower 4 bits of r2 say how much is left */
    lsls r12, r2, #29               /* carry: 8, negative: 4 */
    bcc 4f
    ldr r12, [r1, #-4]!
    str r12, [r3, #-4]!
    ldr r12, [r1, #-4]!
    str r12, [r3, #-4]!
4:  bpl 5f
    ldr r12, [r1, #-4]!
    str r12, [r3, #-4]!
5:  lsls r12, r2, #31               /* carry: 2, negative: 1 */
    bcc 6f
    ldrh r12, [r1, #-2]!
    strh r12, [r3, #-2]!
6:  bpl 7f
    ldrb r12, [r1, #-1]
    strb r12, [r3, #-1]
7:  bx lr

.Lblocks:
    push {r4-r7}
8:  ldmdb r1!, {r4-r7}
    stmdb r3!, {r4-r7}
    subs r2, r2, #16
    bhs 8b
    pop {r4-r7}
    b .Lshort
    .size memmove, .-memmove
