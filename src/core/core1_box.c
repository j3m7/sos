// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The switch between the runner and a program: see core1_box.h.

#include "core/core1_box.h"

#include <stddef.h>

#include "hardware/exception.h"
#include "hardware/structs/m33.h"
#include "hardware/structs/mpu.h"
#include "hardware/sync.h"
#include "pico/platform.h"

#include "core/core1_statics.h"

_Static_assert(offsetof(box_regs_t, psp) == 32 && offsetof(box_regs_t, exc_return) == 36 &&
               offsetof(box_regs_t, psplim) == 40 && offsetof(box_regs_t, runner_exc) == 44 &&
               offsetof(box_regs_t, s16_s31) == 48, "the assembly's offsets");

// The program that runs, or ran last. Privileged memory: in no region of the program's.
CORE1_PRIV static box_regs_t *volatile current __attribute__((used));

// Whose call it is follows from EXC_RETURN alone, which the hardware makes: bit 2, the process stack,
// which only a program uses. Never from the call's number or a register, which a program chooses.
// The runner's r0 is read from its frame: another exception taken first may have changed the register.
static void __attribute__((naked, no_instrument_function)) svc_entry(void) {
    __asm volatile(
        "mov.w r0, #0xd0000000\n"       // SIO: which core. Core 0 makes no such call
        "ldr r0, [r0]\n"
        "cmp r0, #1\n"
        "bne 9f\n"
        "ldr r2, =%c[cur]\n"
        "tst lr, #4\n"
        "bne 1f\n"

        // The runner: go (on) into the program.
        "tst lr, #8\n"                  // from thread mode only
        "beq 9f\n"
        "mrs r0, msp\n"
        "ldr r0, [r0]\n"
        "str r0, [r2]\n"
        "str lr, [r0, #44]\n"
        "add r1, r0, #48\n"
        "vldmia r1, {s16-s31}\n"
        "movs r1, #0\n"                 // s0-s15 and the flags: nothing of the runner's. A frame
        "vmov s0, s1, r1, r1\n"         // that holds the program's own puts them back
        "vmov s2, s3, r1, r1\n"
        "vmov s4, s5, r1, r1\n"
        "vmov s6, s7, r1, r1\n"
        "vmov s8, s9, r1, r1\n"
        "vmov s10, s11, r1, r1\n"
        "vmov s12, s13, r1, r1\n"
        "vmov s14, s15, r1, r1\n"
        "vmsr fpscr, r1\n"
        "msr psplim, r1\n"              // no limit while the pointer changes
        "ldr r1, [r0, #32]\n"
        "msr psp, r1\n"
        "ldr r1, [r0, #40]\n"
        "msr psplim, r1\n"
        "ldmia r0, {r4-r11}\n"
        "ldr lr, [r0, #36]\n"
        "mrs r1, control\n"
        "orr r1, r1, #1\n"              // thread mode unprivileged; this handler stays privileged
        "msr control, r1\n"
        "dsb\n"                        // the runner's own writes have ended, or faulted, by here
        "isb\n"
        "bx lr\n"

        // The program: back into the runner, after its own call.
        "1:\n"
        "ldr r0, [r2]\n"
        "cbz r0, 9f\n"
        "stmia r0, {r4-r11}\n"
        "mrs r1, psp\n"
        "str r1, [r0, #32]\n"
        "str lr, [r0, #36]\n"
        "add r1, r0, #48\n"
        "vstmia r1, {s16-s31}\n"
        "mrs r1, control\n"
        "bic r1, r1, #1\n"
        "msr control, r1\n"
        "isb\n"
        "ldr lr, [r0, #44]\n"
        "bx lr\n"

        "9:\n"
        "udf #0\n"                      // from a handler: never contained, the chip is reset
        ".ltorg\n"
        : : [cur] "i"(&current));
}

void __attribute__((naked, noinline, no_instrument_function)) box_go(box_regs_t *regs) {
    (void)regs;
    __asm volatile(
        "push {r3-r11, lr}\n"           // r3: keeps the stack on 8 bytes
        "vpush {s16-s31}\n"
        "svc #0\n"
        "vpop {s16-s31}\n"
        "pop {r3-r11, pc}\n");
}

void box_switch_init(bool doubles) {
    current = NULL;
    // Both cores use one vector table; core 0 makes no supervisor call.
    exception_handler_t was = exception_get_vtable_handler(SVCALL_EXCEPTION);
    if (was != svc_entry)
        exception_set_exclusive_handler(SVCALL_EXCEPTION, svc_entry);

    // 01: privileged code only. GPIO (0), the double coprocessor (4), redundancy (7).
    uint32_t cp = m33_hw->cpacr;
    cp &= ~(M33_CPACR_CP0_BITS | M33_CPACR_CP4_BITS | M33_CPACR_CP7_BITS);
    cp |= 1u << M33_CPACR_CP0_LSB | 1u << M33_CPACR_CP4_LSB | 1u << M33_CPACR_CP7_LSB;
    cp &= ~(M33_CPACR_CP1_BITS | M33_CPACR_CP2_BITS | M33_CPACR_CP3_BITS | M33_CPACR_CP5_BITS |
            M33_CPACR_CP6_BITS);
    cp |= M33_CPACR_CP10_BITS | M33_CPACR_CP11_BITS;
    if (doubles)
        cp |= M33_CPACR_CP4_BITS;
    m33_hw->cpacr = cp;
    if (doubles) {
        // Three writes restore all of its state, the engaged flag too (datasheet 3.6.2): zeros.
        __dsb();
        __isb();
        __asm volatile("mcrr p4, #0, %0, %0, c0\n"
                       "mcrr p4, #0, %0, %0, c1\n"
                       "mcrr p4, #0, %0, %0, c2\n" : : "r"(0));
    }

    // The floating point registers go into the frame at once: a late write could land in memory that
    // is no longer the program's.
    m33_hw->fpccr = (m33_hw->fpccr | M33_FPCCR_ASPEN_BITS) & ~M33_FPCCR_LSPEN_BITS;

    // Non-secure: an MPU with no region and no default map, and unprivileged. The first instruction
    // fetched in that state faults.
    for (unsigned i = 0; i < 8; i++) {
        mpu_ns_hw->rnr = i;
        mpu_ns_hw->rlar = 0;
    }
    mpu_ns_hw->ctrl = M33_MPU_CTRL_ENABLE_BITS;
    __asm volatile("msr control_ns, %0" : : "r"(1));
    __dsb();
    __isb();
}
