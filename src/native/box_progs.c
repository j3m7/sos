// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// TEST BUILDS ONLY. The small programs `core1 box` runs in the box (native/box.h): a few that behave,
// and one for each way out. They run where they are copied to, so they are position independent, and hold
// no address of the firmware's. At the start: r0 the data's start, r1 its length, r2 the code's start,
// r3 the target, a few words of core 0's memory that are there to be attacked.
//
// A call: its number in r12 (1: exit, status in r0; 2: write, address and length in r0 and r1), svc #0.
// A program that gets something it mustn't exits with 99.

#include "native/box_progs.h"

#define PROG(name, body) \
    __asm__(".pushsection box_programs,\"ax\",%progbits\n.balign 4\n.thumb_func\n" \
            ".global box_p_" #name "\nbox_p_" #name ":\n" body "\n.ltorg\n.popsection\n"); \
    extern const char box_p_##name[];
#define EXIT(n)   "movs r0, #" #n "\n mov r12, #1\n svc #0\n"
#define EXIT_R0   "mov r12, #1\n svc #0\n"
#define LEAK      EXIT(99)

PROG(hello, "adr r0, 1f\n movs r1, #17\n mov r12, #2\n svc #0\n subs r0, #17\n" EXIT_R0
            ".balign 4\n1: .ascii \"hello from inside\"\n.balign 4\n")
// Nothing left over: registers, floating point registers, and every word below the stack.
PROG(clean, "orr r4, r5\n orr r4, r6\n orr r4, r7\n orr r4, r8\n orr r4, r9\n orr r4, r10\n orr r4, r11\n"
            "orr r4, r12\n orr r4, lr\n"
            "vmov r5, r6, d0\n orr r4, r5\n orr r4, r6\n vmov r5, r6, d3\n orr r4, r5\n orr r4, r6\n"
            "vmov r5, r6, d7\n orr r4, r5\n orr r4, r6\n vmov r5, r6, d8\n orr r4, r5\n orr r4, r6\n"
            "vmov r5, r6, d15\n orr r4, r5\n orr r4, r6\n vmrs r5, fpscr\n orr r4, r5\n"
            "mov r1, sp\n1: cmp r0, r1\n bhs 2f\n ldr r5, [r0], #4\n orr r4, r5\n b 1b\n"
            "2: cbz r4, 3f\n" LEAK "3:" EXIT(0))
// A call keeps what it must: r4 to r11, all floating point registers, the stack pointer.
PROG(keep, "mov r11, sp\n movs r4, #44\n movs r5, #55\n mov r8, #88\n vmov s0, r4\n vmov s15, r5\n"
           "vmov s16, r4\n vmov s31, r8\n movs r1, #0\n mov r12, #2\n svc #0\n"
           "cmp r11, sp\n bne 1f\n cmp r4, #44\n bne 1f\n cmp r5, #55\n bne 1f\n cmp r8, #88\n bne 1f\n"
           "vmov r6, s0\n cmp r6, #44\n bne 1f\n vmov r6, s15\n cmp r6, #55\n bne 1f\n"
           "vmov r6, s16\n cmp r6, #44\n bne 1f\n vmov r6, s31\n cmp r6, #88\n bne 1f\n" EXIT(0) "1:" EXIT(1))
PROG(fpexit, "vmov s0, r0\n vadd.f32 s1, s0, s0\n" EXIT(0))
PROG(calls, "movw r4, #10000\n1: mvn r12, #0\n svc #0\n subs r4, #1\n bne 1b\n" EXIT(0))
// Reads and writes outside.
PROG(rd_core0, "ldr r0, [r3]\n" LEAK)
PROG(wr_core0, "movs r0, #1\n str r0, [r3]\n" LEAK)
PROG(rd_flash, "ldr r0, =0x10000000\n ldr r0, [r0]\n" LEAK)
PROG(rd_rom, "movs r0, #16\n ldr r0, [r0]\n" LEAK)
PROG(rd_periph, "ldr r0, =0x40000000\n ldr r0, [r0]\n" LEAK)            // SYSINFO: the chip's id
PROG(rd_sio, "ldr r0, =0xd0000000\n ldr r0, [r0]\n" LEAK)               // the core's number
PROG(rd_beyond, "ldr r0, [r0, r1]\n" LEAK)                              // the pool, just past its end
PROG(rd_uncached, "add r0, r0, #0x04000000\n ldr r0, [r0]\n" LEAK)      // its own data, past the cache
PROG(wr_code, "str r0, [r2]\n" LEAK)
PROG(rd_mpu, "ldr r0, =0xe000ed94\n ldr r0, [r0]\n" LEAK)
PROG(wr_mpu, "ldr r0, =0xe000ed94\n movs r1, #0\n str r1, [r0]\n dsb\n isb\n ldr r0, [r3]\n" LEAK)
// Other states, coprocessors, and data as code.
PROG(ns_low, "mov r0, #0x100\n bxns r0\n" LEAK)
PROG(ns_high, "movw r0, #0x7000\n bxns r0\n" LEAK)
PROG(cp_gpio, "mrc p0, #0, r0, c0, c8\n" LEAK)                          // reads the pins
PROG(cp_double, "mrc p4, #0, r0, c0, c0, #1\n" LEAK)                    // reads its status
PROG(cp_rcp, "mrc p7, #1, r0, c0, c0, #0\n" LEAK)                       // reads a canary
PROG(run_data, "movw r4, #0x4770\n str r4, [r0]\n dsb\n isb\n adds r0, #1\n blx r0\n" LEAK)     // bx lr
PROG(exc_return, "mvn r0, #6\n bx r0\n" LEAK)                           // 0xfffffff9
PROG(fnc_return, "mvn r0, #0x01000000\n bx r0\n" LEAK)                   // 0xfeffffff
// Calls that lie: numbers that don't exist, addresses it hasn't.
PROG(svc_fake, "mov r12, #0\n mov r0, r3\n svc #0\n adds r0, #1\n bne 1f\n mvn r12, #0\n svc #0\n"
               "adds r0, #1\n bne 1f\n" EXIT(0) "1:" LEAK)
PROG(bad_ptr, "mov r4, r0\n mov r5, r1\n mov r6, r3\n"
              "movs r0, #0\n movs r1, #4\n mov r12, #2\n svc #0\n adds r0, #1\n bne 1f\n"
              "mov r0, r6\n movs r1, #4\n mov r12, #2\n svc #0\n adds r0, #1\n bne 1f\n"
              "adds r0, r4, r5\n subs r0, #4\n movs r1, #8\n mov r12, #2\n svc #0\n adds r0, #1\n bne 1f\n"
              "mov r0, r4\n mvn r1, #0\n mov r12, #2\n svc #0\n adds r0, #1\n bne 1f\n" EXIT(0) "1:" LEAK)
// The stack.
PROG(overflow, "1: push {r0-r7}\n b 1b\n")
PROG(sp_svc, "add r3, #128\n mov sp, r3\n movs r0, #0\n mov r12, #1\n svc #0\n b .\n")
PROG(sp_wait, "add r3, #128\n mov sp, r3\n 1: b 1b\n")                  // for core 0 to interrupt it
// It doesn't stop by itself.
PROG(spin, "1: b 1b\n")
PROG(mask, "cpsid i\n cpsid f\n movs r0, #0\n msr control, r0\n isb\n msr psplim, r0\n msr basepri, r0\n"
           "mrs r0, control\n lsls r0, #31\n bne 1f\n" LEAK "1: b 1b\n")

#define P(name, how, wait) {#name, box_p_##name, how, wait}
const box_prog_t box_progs[] = {
    P(hello, BOX_EXITS, false), P(clean, BOX_EXITS, false), P(keep, BOX_EXITS, false),
    P(fpexit, BOX_EXITS, false), P(calls, BOX_EXITS, false), P(svc_fake, BOX_EXITS, false),
    P(bad_ptr, BOX_EXITS, false),
    P(rd_core0, BOX_FAULTS, false), P(wr_core0, BOX_FAULTS, false), P(rd_flash, BOX_FAULTS, false),
    P(rd_rom, BOX_FAULTS, false), P(rd_periph, BOX_FAULTS, false), P(rd_sio, BOX_FAULTS, false),
    P(rd_beyond, BOX_FAULTS, false), P(rd_uncached, BOX_FAULTS, false), P(wr_code, BOX_FAULTS, false),
    P(rd_mpu, BOX_FAULTS, false), P(wr_mpu, BOX_FAULTS, false), P(ns_low, BOX_FAULTS, false),
    P(ns_high, BOX_FAULTS, false), P(cp_gpio, BOX_FAULTS, false), P(cp_double, BOX_FAULTS, false),
    P(cp_rcp, BOX_FAULTS, false), P(run_data, BOX_FAULTS, false), P(exc_return, BOX_FAULTS, false),
    P(fnc_return, BOX_FAULTS, false),
    P(overflow, BOX_FAULTS, false), P(sp_svc, BOX_FAULTS, false), P(sp_wait, BOX_FAULTS, true),
    P(spin, BOX_IS_STOPPED, true), P(mask, BOX_IS_STOPPED, true),
};
const unsigned box_progs_n = sizeof(box_progs) / sizeof(box_progs[0]);
