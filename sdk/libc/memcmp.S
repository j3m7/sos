/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Julio Martinez
 *
 * memcmp() for the Cortex-M33: the difference of the first two bytes that aren't the same. Words at any address; the last one may begin
 * in what was compared already. Nothing behind the two blocks is read. */
    .syntax unified
    .thumb
    .text
#ifdef __SOS_SHARED__            /* each program has its own beside the shared library (tools/libc-so.sh) */
    .hidden memcmp
#endif
    .align 2
    .global memcmp
    .type memcmp, %function
    .thumb_func
memcmp:
    subs r2, r2, #4
    blo .Lbytes
1:  ldr r3, [r0], #4
    ldr r12, [r1], #4
    cmp r3, r12
    bne .Lother
    subs r2, r2, #4
    bhs 1b
    cmn r2, #4                      /* 1 to 3 bytes left: the word that ends with them */
    beq .Lsame
    ldr r3, [r0, r2]
    ldr r12, [r1, r2]
    cmp r3, r12
    bne .Lother
.Lsame:
    movs r0, #0
    bx lr

.Lother:
    mov r2, r3
    mov r3, r12
    eor r12, r2, r3
    rbit r12, r12                   /* the lowest bit that says so is in the first such byte */
    clz r12, r12
    bic r12, r12, #7
    lsr r2, r2, r12
    lsr r3, r3, r12
    uxtb r2, r2
    uxtb r3, r3
    subs r0, r2, r3
    bx lr

.Lbytes:                            /* 0 to 3 in all */
    adds r2, r2, #4
    beq .Lsame
2:  ldrb r3, [r0], #1
    ldrb r12, [r1], #1
    subs r3, r3, r12
    bne 3f
    subs r2, r2, #1
    bne 2b
3:  mov r0, r3
    bx lr
    .size memcmp, .-memcmp
