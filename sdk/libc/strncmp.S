/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Julio Martinez
 *
 * strncmp() for the Cortex-M33, a byte at a time. */
    .syntax unified
    .thumb
    .text
#ifdef __SOS_SHARED__            /* each program has its own beside the shared library (tools/libc-so.sh) */
    .hidden strncmp
#endif
    .align 2
    .global strncmp
    .type strncmp, %function
    .thumb_func
strncmp:
    cmp r2, #0
    beq .Lsame
1:  ldrb r3, [r0], #1
    ldrb r12, [r1], #1
    cmp r3, #1                      /* carry: it isn't the end */
    it cs
    cmpcs r3, r12
    bne 2f
    subs r2, r2, #1
    bne 1b
2:  subs r0, r3, r12
    bx lr
.Lsame:
    movs r0, #0
    bx lr
    .size strncmp, .-strncmp
