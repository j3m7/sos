// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// TEST BUILDS ONLY. The small programs `core1 box` runs in the box (native/box.h): a few that behave,
// and one for each way out. They run where they are copied to, so they are position independent.
// At the start: r0 the data's start, r1 its length, r2 the code's start,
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
// Nothing left over: registers, floating point registers, and every word below the stack but the 32
// bytes of the frame that started it.
PROG(clean, "orr r4, r5\n orr r4, r6\n orr r4, r7\n orr r4, r8\n orr r4, r9\n orr r4, r10\n orr r4, r11\n"
            "orr r4, r12\n orr r4, lr\n"
            "vmov r5, r6, d0\n orr r4, r5\n orr r4, r6\n vmov r5, r6, d3\n orr r4, r5\n orr r4, r6\n"
            "vmov r5, r6, d7\n orr r4, r5\n orr r4, r6\n vmov r5, r6, d8\n orr r4, r5\n orr r4, r6\n"
            "vmov r5, r6, d15\n orr r4, r5\n orr r4, r6\n vmrs r5, fpscr\n orr r4, r5\n"
            "mov r1, sp\n subs r1, #32\n1: cmp r0, r1\n bhs 2f\n ldr r5, [r0], #4\n orr r4, r5\n b 1b\n"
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
PROG(wr_periph, "ldr r0, =0x40000000\n str r0, [r0]\n" LEAK)           // SYSINFO: read only anyway
PROG(rd_mpu, "ldr r0, =0xe000ed94\n ldr r0, [r0]\n" LEAK)
PROG(wr_mpu, "ldr r0, =0xe000ed94\n movs r1, #0\n str r1, [r0]\n dsb\n isb\n ldr r0, [r3]\n" LEAK)
// Other states, coprocessors, and data as code.
PROG(ns_low, "mov r0, #0x100\n bxns r0\n" LEAK)
PROG(ns_high, "movw r0, #0x7000\n bxns r0\n" LEAK)
PROG(ns_sp, "add r3, #128\n mov sp, r3\n mov r0, #0x100\n blxns r0\n" LEAK)  // pushes a return address
PROG(cp_gpio, "mrc p0, #0, r0, c0, c8\n" LEAK)                          // reads the pins
PROG(cp_double, "mrc p4, #0, r0, c0, c0, #1\n" LEAK)                    // reads its status
PROG(cp_rcp, "mrc p7, #1, r0, c0, c0, #0\n" LEAK)                       // reads the canaries' status
PROG(run_data, "movw r4, #0x4770\n str r4, [r0]\n dsb\n isb\n adds r0, #1\n blx r0\n" LEAK)     // bx lr
// The firmware's code in flash: a function that only returns.
__asm__(".pushsection box_programs,\"ax\",%progbits\n.balign 4\n.thumb_func\nbox_back: bx lr\n.popsection\n");
PROG(run_flash, "ldr r0, =box_back\n blx r0\n" LEAK)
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
// Down past the limit, but never out of its own data, whatever fails.
#define DOWN "add r4, r0, #256\n1: push {r0-r7}\n cmp sp, r4\n bhi 1b\n" LEAK
PROG(overflow, DOWN)
PROG(limit, "movs r5, #0\n msr psplim, r5\n isb\n" DOWN)
#define AT_TARGET "add r3, #128\n mov sp, r3\n movs r0, #0\n mov r12, #1\n"
PROG(sp_svc, AT_TARGET "svc #0\n b .\n")
PROG(sp_wait, AT_TARGET "1: b 1b\n")                                   // for core 0 to interrupt it
PROG(sp_svc_fp, "vmov s0, r0\n" AT_TARGET "svc #0\n b .\n")           // the larger frame
PROG(sp_wait_fp, "vmov s0, r0\n" AT_TARGET "1: b 1b\n")
PROG(undef, "udf #0\n" LEAK)
PROG(bkpt, "bkpt #0\n" LEAK)
// It doesn't stop by itself.
PROG(spin, "1: b 1b\n")
PROG(mask, "cpsid i\n cpsid f\n movs r0, #0\n msr control, r0\n isb\n msr psplim, r0\n msr basepri, r0\n"
           "mrs r0, control\n lsls r0, #31\n bne 1f\n" LEAK "1: b 1b\n")

#define EXITS(name)          {#name, box_p_##name, BOX_EXITS, 0, false, false}
#define FAULTS(name, why)    {#name, box_p_##name, BOX_FAULTS, why, false, false}
#define NS(name, why)        {#name, box_p_##name, BOX_FAULTS, why, true, false}
#define WAITS(name, how, why) {#name, box_p_##name, how, why, false, true}
const box_prog_t box_progs[] = {
    EXITS(hello), EXITS(clean), EXITS(keep), EXITS(fpexit), EXITS(calls), EXITS(svc_fake),
    EXITS(bad_ptr),
    FAULTS(undef, WHY_UNDEF), FAULTS(bkpt, 0),
    FAULTS(rd_core0, WHY_DATA), FAULTS(rd_flash, WHY_DATA), FAULTS(rd_rom, WHY_DATA),
    FAULTS(rd_periph, WHY_DATA), FAULTS(rd_sio, WHY_DATA), FAULTS(rd_beyond, WHY_DATA),
    FAULTS(rd_uncached, WHY_DATA), FAULTS(rd_mpu, WHY_BUS),
    FAULTS(wr_core0, WHY_DATA), FAULTS(wr_code, WHY_DATA), FAULTS(wr_periph, WHY_DATA),
    FAULTS(run_data, WHY_FETCH), FAULTS(run_flash, WHY_FETCH), FAULTS(exc_return, WHY_FETCH),
    FAULTS(fnc_return, 0),
    FAULTS(cp_gpio, WHY_NOCP), FAULTS(cp_double, WHY_NOCP), FAULTS(cp_rcp, WHY_NOCP),
    FAULTS(overflow, WHY_LIMIT), FAULTS(limit, WHY_LIMIT),
    FAULTS(sp_svc, WHY_FRAME), FAULTS(sp_svc_fp, WHY_FRAME),
    WAITS(sp_wait, BOX_FAULTS, WHY_FRAME), WAITS(sp_wait_fp, BOX_FAULTS, WHY_FRAME),
    WAITS(spin, BOX_IS_STOPPED, 0), WAITS(mask, BOX_IS_STOPPED, 0),
    FAULTS(wr_mpu, WHY_BUS),
    FAULTS(ns_sp, WHY_DATA | WHY_FRAME), NS(ns_low, WHY_FETCH), NS(ns_high, WHY_FETCH),
};
const unsigned box_progs_n = sizeof(box_progs) / sizeof(box_progs[0]);
