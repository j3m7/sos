/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Julio Martinez
 *
 * setjmp and longjmp for a Cortex-M33 with its float unit: r4 to r11 (r9 is the program's table of addresses),
 * sp and lr, and s16 to s31. 26 of the 32 words of a jmp_buf. */
    .syntax unified
    .thumb
    .text

    .global setjmp
    .hidden setjmp
    .type setjmp, %function
    .thumb_func
setjmp:
    mov r2, sp
    stmia r0!, {r4, r5, r6, r7, r8, r9, r10, r11}
    str r2, [r0, #0]
    str lr, [r0, #4]
    add r0, r0, #8
    vstmia r0, {s16-s31}
    mov r0, #0
    bx lr

    .global longjmp
    .hidden longjmp
    .type longjmp, %function
    .thumb_func
longjmp:
    ldmia r0!, {r4, r5, r6, r7, r8, r9, r10, r11}
    ldr r2, [r0, #0]
    ldr lr, [r0, #4]
    add r0, r0, #8
    vldmia r0, {s16-s31}
    mov sp, r2
    movs r0, r1
    bne 1f
    mov r0, #1
1:
    bx lr
