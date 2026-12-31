// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The switch between the runner and a program: see core1_box.h.

#include "core/core1_box.h"

#include <stddef.h>

#include "hardware/exception.h"
#include "hardware/irq.h"
#include "hardware/structs/m33.h"
#include "hardware/structs/mpu.h"
#include "hardware/sync.h"
#include "pico/multicore.h"
#include "pico/platform.h"

#include "core/core1_statics.h"
#include "core/fault_rule.h"

_Static_assert(offsetof(box_regs_t, psp) == 32 && offsetof(box_regs_t, exc_return) == 36 &&
               offsetof(box_regs_t, psplim) == 40 && offsetof(box_regs_t, runner_exc) == 44 &&
               offsetof(box_regs_t, s16_s31) == 48, "the assembly's offsets");

// Privileged memory: in no region of the program's.
CORE1_PRIV static box_regs_t *volatile current __attribute__((used));   // the program that runs
CORE1_PRIV static box_regs_t *volatile going __attribute__((used));     // box_go() is about to go into it
CORE1_PRIV static volatile uint32_t rings __attribute__((used));        // so many came
CORE1_PRIV static volatile uint32_t seen __attribute__((used));         // ... when the runner looked last

_Static_assert(BOX_CALL == 0 && BOX_FAULT == 1 && BOX_LOOK == 2, "the assembly's answers");

// Whose call it is follows from EXC_RETURN alone, which the hardware makes: bit 2, the process stack,
// which only a program uses. Never from the call's number or a register, which a program chooses.
//
// A call from the runner counts only when box_go() has announced it (`going`): one the program made and
// couldn't push the frame for stays pending behind the fault, and would come here as the runner's.
//
// box_go()'s answer is r0, and so goes into the frame on the main stack.
static void __attribute__((naked, no_instrument_function)) CORE1_FAST(svc_entry)(void) {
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
        "ldr r3, =%c[going]\n"
        "ldr r0, [r3]\n"
        "cmp r0, #0\n"
        "beq 8f\n"
        "movs r1, #0\n"
        "str r1, [r3]\n"
        "ldr r3, =%c[rings]\n"         // rung for since the runner last looked: not into it. A ring
        "ldr r3, [r3]\n"               // after this look finds the program
        "ldr r1, =%c[seen]\n"
        "ldr r1, [r1]\n"
        "cmp r3, r1\n"
        "bne 7f\n"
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
        "cmp r0, #0\n"
        "beq 9f\n"
        "movs r1, #0\n"
        "str r1, [r2]\n"
        "mrs r2, msp\n"
        "str r1, [r2]\n"               // BOX_CALL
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

        "7:\n"
        "mrs r1, msp\n"
        "movs r0, #2\n"                // BOX_LOOK
        "str r0, [r1]\n"
        "8:\n"
        "bx lr\n"

        "9:\n"
        "udf #0\n"                      // from a handler: never contained, the chip is reset
        ".ltorg\n"
        : : [cur] "i"(&current), [going] "i"(&going), [rings] "i"(&rings), [seen] "i"(&seen));
}

// The end of a handler that found the program where it can't or mustn't go on: to the runner, which waits
// in box_go(), with r0 as its answer. The main stack is as the way in left it. Nothing of the program's is
// kept. The runner's floating point registers are in its frame, since box_go() has used the unit before.
void __attribute__((naked, no_instrument_function)) box_leave(uint32_t back) {
    (void)back;
    __asm volatile(
        "ldr r1, =%c[cur]\n"
        "ldr r2, [r1]\n"
        "movs r3, #0\n"
        "str r3, [r1]\n"
        "mrs r1, msp\n"
        "str r0, [r1]\n"
        "msr psplim, r3\n"
        "mrs r1, control\n"
        "bic r1, r1, #1\n"
        "msr control, r1\n"
        "isb\n"
        "ldr lr, [r2, #44]\n"
        "bx lr\n"
        ".ltorg\n"
        : : [cur] "i"(&current));
}

box_back_t __attribute__((naked, noinline, no_instrument_function)) CORE1_FAST(box_go)(box_regs_t *regs, uint32_t since) {
    (void)regs, (void)since;
    __asm volatile(
        "push {r3-r11, lr}\n"           // r3: keeps the stack on 8 bytes
        "vpush {s16-s31}\n"
        "ldr r2, =%c[seen]\n"
        "str r1, [r2]\n"
        "ldr r1, =%c[going]\n"
        "str r0, [r1]\n"
        "svc #0\n"
        "vpop {s16-s31}\n"
        "pop {r3-r11, pc}\n"
        ".ltorg\n"
        : : [going] "i"(&going), [seen] "i"(&seen));
}

// --- the ring ----------------------------------------------------------------------------------------
//
// A doorbell, the chip's interrupt from one core to the other. It has the priority of all others, so it never
// comes in the middle of one (but for a test build's sampler, which only reads), and what it finds is the
// program or the runner.

static int bell = -1;                   // box_ring_init()'s

// Whether a program is to be left: the one that runs, always. The bell rings until it is taken back. Counted before
// the look: a ring that finds the runner has to be seen on the way in.
static uint32_t __attribute__((used)) rung(uint32_t exc_return) {
    multicore_doorbell_clear_current_core((uint)bell);
    rings = rings + 1;
    __dsb();
    return (exc_return & EXC_RETURN_THREAD) && fault_of_program(exc_return) && current;
}

static void __attribute__((naked, no_instrument_function)) ring_entry(void) {
    __asm volatile(
        "push {r4, lr}\n"
        "mov r0, lr\n"
        "bl rung\n"
        "pop {r4, lr}\n"
        "cmp r0, #0\n"
        "beq 1f\n"
        "ldr r2, =%c[cur]\n"           // the program stands still, whole, as after a call of its own: the hardware
        "ldr r0, [r2]\n"               // has put the other half of its registers on its stack
        "movs r3, #0\n"
        "str r3, [r2]\n"
        "movs r1, #2\n"                // BOX_LOOK
        "mrs r2, msp\n"
        "str r1, [r2]\n"
        "stmia r0, {r4-r11}\n"
        "mrs r1, psp\n"
        "str r1, [r0, #32]\n"
        "str lr, [r0, #36]\n"
        "add r1, r0, #48\n"
        "vstmia r1, {s16-s31}\n"
        "msr psplim, r3\n"
        "mrs r1, control\n"
        "bic r1, r1, #1\n"
        "msr control, r1\n"
        "isb\n"
        "ldr lr, [r0, #44]\n"
        "1:\n"
        "bx lr\n"
        ".ltorg\n"
        : : [cur] "i"(&current));
}

void box_ring_init(void) {
    bell = multicore_doorbell_claim_unused(1u << 1, true);
    irq_set_exclusive_handler(multicore_doorbell_irq_num((uint)bell), ring_entry);
}

void box_ring_listen(void) {
    if (bell < 0)                       // the first ring would reset the chip, with nothing said
        panic("box_ring_init() wasn't called");
    multicore_doorbell_clear_current_core((uint)bell);
    irq_set_enabled(multicore_doorbell_irq_num((uint)bell), true);
}

void box_ring(void) {
    __dmb();                            // what it is about, before it
    multicore_doorbell_set_other_core((uint)bell);
}

void box_ring_own(void) {
    multicore_doorbell_set_current_core((uint)bell);
}

uint32_t CORE1_FAST(box_rings)(void) {
    uint32_t n = rings;
    __dmb();                            // before the look at what they are about
    return n;
}

void box_doubles(bool open) {
    uint32_t cp = m33_hw->cpacr & ~M33_CPACR_CP4_BITS;
    m33_hw->cpacr = cp | (open ? M33_CPACR_CP4_BITS : 1u << M33_CPACR_CP4_LSB);
    __dsb();
    __isb();
}

// Three writes restore all of its state, the engaged flag too (datasheet 3.6.2): zeros.
void box_doubles_new(void) {
    __asm volatile("mcrr p4, #0, %0, %0, c0\n"
                   "mcrr p4, #0, %0, %0, c1\n"
                   "mcrr p4, #0, %0, %0, c2\n" : : "r"(0));
}

// As the SDK does it for an interrupt that computes doubles (pico_double's double_fma_dcp.S): two looks, and the last
// read takes the engaged flag along.
void CORE1_FAST(box_doubles_out)(uint32_t *to) {
    __asm volatile("mrrc2 p4, #0, r2, r3, c8\n"
                   "strd r2, r3, [%0]\n"
                   "mrrc2 p4, #0, r2, r3, c9\n"
                   "strd r2, r3, [%0, #8]\n"
                   "mrrc p4, #0, r2, r3, c10\n"
                   "strd r2, r3, [%0, #16]\n" : : "r"(to) : "r2", "r3", "memory");
}

void CORE1_FAST(box_doubles_in)(const uint32_t *from) {
    __asm volatile("ldrd r2, r3, [%0]\n"
                   "mcrr p4, #0, r2, r3, c0\n"
                   "ldrd r2, r3, [%0, #8]\n"
                   "mcrr p4, #0, r2, r3, c1\n"
                   "ldrd r2, r3, [%0, #16]\n"
                   "mcrr p4, #0, r2, r3, c2\n" : : "r"(from) : "r2", "r3");
}

bool box_faults_ok(void) {
    return !(m33_hw->aircr & M33_AIRCR_BFHFNMINS_BITS);
}

void box_switch_init(bool doubles) {
    current = going = NULL;
    // Both cores use one vector table; core 0 makes no supervisor call.
    exception_handler_t was = exception_get_vtable_handler(SVCALL_EXCEPTION);
    if (was != svc_entry)
        exception_set_exclusive_handler(SVCALL_EXCEPTION, svc_entry);

    // A call comes before every interrupt, as after a reset: none finds a program half way out. And faults are
    // the Secure state's, as after a reset: with BFHFNMINS the handler would be another one. box_faults_ok() looks
    // whether that holds. The two bits that act when a 1 is written stay 0.
    m33_hw->shpr[1] &= ~0xff000000u;      // SHPR2: the whole byte, the SDK's name for it has three of the four bits
    m33_hw->aircr = (m33_hw->aircr & ~(M33_AIRCR_VECTKEY_BITS | M33_AIRCR_BFHFNMINS_BITS | M33_AIRCR_SYSRESETREQ_BITS |
                                       M33_AIRCR_VECTCLRACTIVE_BITS)) | 0x05fau << M33_AIRCR_VECTKEY_LSB;

    // 01: privileged code only. GPIO (0), the double coprocessor (4), redundancy (7).
    uint32_t cp = m33_hw->cpacr;
    cp &= ~(M33_CPACR_CP0_BITS | M33_CPACR_CP4_BITS | M33_CPACR_CP7_BITS);
    cp |= 1u << M33_CPACR_CP0_LSB | 1u << M33_CPACR_CP4_LSB | 1u << M33_CPACR_CP7_LSB;
    cp &= ~(M33_CPACR_CP1_BITS | M33_CPACR_CP2_BITS | M33_CPACR_CP3_BITS | M33_CPACR_CP5_BITS |
            M33_CPACR_CP6_BITS);
    cp |= M33_CPACR_CP10_BITS | M33_CPACR_CP11_BITS;
    m33_hw->cpacr = cp;
    box_doubles(doubles);
    if (doubles)
        box_doubles_new();

    // The floating point registers go into the frame at once: a late write could land in memory that
    // is no longer the program's. And cleared on the way back from an interrupt that used them, which the
    // program could read its values in. TS off: the frame has room for s0 to s15 alone, as box_frame() counts it.
    m33_hw->fpccr = (m33_hw->fpccr | M33_FPCCR_ASPEN_BITS | M33_FPCCR_CLRONRET_BITS) & ~(M33_FPCCR_LSPEN_BITS | M33_FPCCR_TS_BITS);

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
