// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// EXPERIMENT: see boxcall.h.
//
// The way in is a supervisor call from thread mode on the main stack; its exception frame stays on
// the main stack while the function runs. Every way out (the function's own supervisor call, a
// fault, the time limit) is a handler that finds the function on the process stack, and returns to
// that first frame instead: so a function can be left wherever it stands, whatever its stack is like.

#include "boxcall.h"

#include <stddef.h>

#include "hardware/structs/m33.h"
#include "hardware/structs/mpu.h"

#include "core/mpu.h"

#define EXC_THREAD  (1u << 3)
#define EXC_PSP     (1u << 2)
#define EXC_SECURE  (1u << 6)

#define ICSR        (*(volatile uint32_t *)0xe000ed04u)
#define ICSR_PENDSVSET (1u << 28)
#define ICSR_PENDSVCLR (1u << 27)
#define SHPR2       (*(volatile uint32_t *)0xe000ed1cu)
#define SHPR3       (*(volatile uint32_t *)0xe000ed20u)
#define SHCSR       (*(volatile uint32_t *)0xe000ed24u)
#define SHCSR_SVCALLPENDED (1u << 15)
#define CFSR        (*(volatile uint32_t *)0xe000ed28u)
#define HFSR        (*(volatile uint32_t *)0xe000ed2cu)
#define MMFAR       (*(volatile uint32_t *)0xe000ed34u)
#define BFAR        (*(volatile uint32_t *)0xe000ed38u)
#define VTOR        (*(volatile uint32_t *)0xe000ed08u)
#define SFSR        (*(volatile uint32_t *)0xe000ede4u)
#define FPCCR       (*(volatile uint32_t *)0xe000ef34u)
#define FPCCR_LSPACT 1u
#define FPCCR_CLRONRET (1u << 28)
#define FPCCR_LSPEN (1u << 30)
#define CPACR       (*(volatile uint32_t *)0xe000ed88u)

#define CFSR_STACKING ((1u << 20) | (1u << 12) | (1u << 4))     // STKOF, STKERR, MSTKERR
#define CFSR_MMARVALID (1u << 7)
#define CFSR_BFARVALID (1u << 15)

static struct {
    volatile uint32_t active;           // a function runs
    uint32_t runner_exc;                // EXC_RETURN of the way in
    volatile uint32_t armed;            // boxcall() is about to go in: no other call may
    volatile uint32_t until;
    core1_span_t stack;
    boxcall_result_t result;
} box;

volatile uint32_t boxcall_now;

static void __attribute__((naked, used)) box_leave(void) {
    // In a handler, the main stack as the way in left it. lr is of no use any more.
    __asm volatile(
        "mrs r0, control\n"
        "bic r0, r0, #1\n"
        "msr control, r0\n"
        "movs r0, #0\n"
        "msr psplim, r0\n"
        "isb\n"
        "ldr r0, =%c[box]\n"
        "ldr lr, [r0, %[exc]]\n"
        "bx lr\n"
        ".ltorg\n"
        : : [box] "i"(&box), [exc] "i"(4));
}
_Static_assert(offsetof(__typeof__(box), runner_exc) == 4 && offsetof(__typeof__(box), armed) == 8,
               "the assembly's offsets");

// 1: the function is over, leave it. 0: go back to where the exception came from.
static uint32_t __attribute__((used)) over(uint32_t exc, uint32_t psp, uint32_t why) {
    // The Non-secure state has stacks of its own: only the function gets there.
    bool boxed = box.active && (exc & EXC_THREAD) && ((exc & EXC_PSP) || !(exc & EXC_SECURE));
    if (!boxed) {
        if (why == BOXCALL_TIMEOUT)
            return 0;                   // it ended just before
        boxcall_fatal(why == BOXCALL_FAULT ? "fault" : "svc", exc, CFSR);
    }
    box.active = 0;
    box.result.end = (boxcall_end_t)why;
    uint32_t cfsr = CFSR;
    const uint32_t *frame = (const uint32_t *)psp;
    bool readable = (exc & EXC_SECURE) && !(cfsr & CFSR_STACKING) && !(psp & 3) &&
                    psp >= box.stack.start && psp < box.stack.end && box.stack.end - psp >= 32;
    if (why == BOXCALL_FAULT) {
        box.result.cfsr = cfsr;
        box.result.addr = cfsr & CFSR_MMARVALID ? MMFAR : cfsr & CFSR_BFARVALID ? BFAR : 0;
        box.result.pc = readable ? frame[6] : 0;
        CFSR = cfsr;                    // write 1 to clear
        HFSR = HFSR;
        SFSR = SFSR;
    } else if (why == BOXCALL_OK) {
        if (readable)
            box.result.value = frame[0];
        else
            box.result.end = BOXCALL_BAD;
    }
    // The function's own supervisor call, when its frame couldn't be pushed: the fault came first and the call
    // still waits. It would be taken for the way in, and the function would run again.
#ifndef WITHOUT_SVC_FIX                    // to see what each fix is for
    SHCSR &= ~SHCSR_SVCALLPENDED;
#endif
    // Its floating point registers may still wait to be saved, to an address on its stack.
    FPCCR &= ~FPCCR_LSPACT;
    return 1;
}

#define LEAVE_OR_RETURN(why)            \
    "mov r0, lr\n"                      \
    "mrs r1, psp\n"                     \
    "movs r2, #" #why "\n"              \
    "push {r3, lr}\n"                   \
    "bl over\n"                         \
    "pop {r3, lr}\n"                    \
    "cmp r0, #0\n"                      \
    "bne box_leave\n"                   \
    "bx lr\n"

static void __attribute__((naked, used)) svc_entry(void) {
    __asm volatile(
        "tst lr, #4\n"
        "bne 1f\n"
        "tst lr, #8\n"                  // from a handler: never
        "beq 1f\n"
        "tst lr, #64\n"
        "beq 1f\n"
        "ldr r2, =%c[box]\n"
#ifndef WITHOUT_SVC_FIX
        "ldr r3, [r2, #8]\n"
        "cbnz r3, 2f\n"
        "bx lr\n"                      // nobody goes in: nothing to do
        "2:\n"
#endif
        "str lr, [r2, #4]\n"
        "mrs r0, msp\n"
        "ldmia r0, {r0, r1}\n"          // the function's stack pointer and its limit
        "movs r3, #0\n"                 // nothing of core 0's in the registers. The first of these
        "vmov s0, s1, r3, r3\n"         // saves core 0's own, if that still waited
        "vmov s2, s3, r3, r3\n"
        "vmov s4, s5, r3, r3\n"
        "vmov s6, s7, r3, r3\n"
        "vmov s8, s9, r3, r3\n"
        "vmov s10, s11, r3, r3\n"
        "vmov s12, s13, r3, r3\n"
        "vmov s14, s15, r3, r3\n"
        "vmov s16, s17, r3, r3\n"
        "vmov s18, s19, r3, r3\n"
        "vmov s20, s21, r3, r3\n"
        "vmov s22, s23, r3, r3\n"
        "vmov s24, s25, r3, r3\n"
        "vmov s26, s27, r3, r3\n"
        "vmov s28, s29, r3, r3\n"
        "vmov s30, s31, r3, r3\n"
        "vmsr fpscr, r3\n"
        "msr psplim, r3\n"
        "msr psp, r0\n"
        "msr psplim, r1\n"
        "mov r4, r3\n"
        "mov r5, r3\n"
        "mov r6, r3\n"
        "mov r7, r3\n"
        "mov r8, r3\n"
        "mov r9, r3\n"
        "mov r10, r3\n"
        "mov r11, r3\n"
        "movs r0, #1\n"
        "str r0, [r2]\n"
        "str r3, [r2, #8]\n"           // armed no more
        "mrs r1, control\n"
        "orr r1, r1, #1\n"
        "msr control, r1\n"
        "mvn lr, #2\n"                  // 0xfffffffd: thread mode, process stack, no floating point
        "dsb\n"
        "isb\n"
        "bx lr\n"
        "1:\n"
        LEAVE_OR_RETURN(0)
        ".ltorg\n"
        : : [box] "i"(&box));
}

static void __attribute__((naked, used)) fault_entry(void) {
    __asm volatile(LEAVE_OR_RETURN(1));
}

// The time limit. Lowest priority of all: it never interrupts another handler, so what it finds is the
// function itself.
static void __attribute__((naked, used)) pendsv_entry(void) {
    __asm volatile(LEAVE_OR_RETURN(2));
}

static void __attribute__((naked, noinline)) go_in(uint32_t psp, uint32_t limit) {
    (void)psp, (void)limit;
    __asm volatile(
        "push {r3-r11, lr}\n"
        "vpush {s16-s31}\n"
        "svc #0\n"
        "vpop {s16-s31}\n"
        "pop {r3-r11, pc}\n");
}

// Where the function returns to, still without privilege.
static void __attribute__((naked, used)) box_end(void) {
    __asm volatile("svc #1\n b .\n");
}

void boxcall_tick(uint32_t now) {
    boxcall_now = now;
    if (box.active && (int32_t)(now - box.until) >= 0)
        ICSR = ICSR_PENDSVSET;
}

void boxcall_init(void) {
    uint32_t *vectors = (uint32_t *)VTOR;
    vectors[3] = (uint32_t)(uintptr_t)fault_entry;
    vectors[11] = (uint32_t)(uintptr_t)svc_entry;
    vectors[14] = (uint32_t)(uintptr_t)pendsv_entry;
    SHPR2 = (SHPR2 & 0x00ffffffu) | 0x80u << 24;                        // SVCall
    SHPR3 = (SHPR3 & 0x0000ffffu) | 0x40u << 24 | 0xffu << 16;          // SysTick, PendSV
#ifndef WITHOUT_GPIO_FIX
    CPACR = (CPACR & ~0xc303u) | 0x4101u;       // coprocessors 0, 4 and 7: privileged code only
#endif
    // As core1_box.c: the Non-secure state has no memory at all.
    for (unsigned i = 0; i < 8; i++) {
        mpu_ns_hw->rnr = i;
        mpu_ns_hw->rlar = 0;
    }
    mpu_ns_hw->ctrl = M33_MPU_CTRL_ENABLE_BITS;
    __asm volatile("msr control_ns, %0\n dsb\n isb\n" : : "r"(1));
}

boxcall_result_t boxcall(const boxcall_t *c, uint32_t (*fn)(uint32_t, uint32_t, uint32_t),
                         uint32_t a, uint32_t b, uint32_t d) {
    boxcall_result_t none = {.end = BOXCALL_BAD};
    if (c->regions.failed || c->stack.end - c->stack.start < 128 || c->stack.end % 8)
        return none;
    uint32_t *frame = (uint32_t *)(c->stack.end - 32);
    frame[0] = a;
    frame[1] = b;
    frame[2] = d;
    frame[3] = frame[4] = 0;
    frame[5] = (uint32_t)(uintptr_t)box_end;
    frame[6] = (uint32_t)(uintptr_t)fn & ~1u;
    frame[7] = 1u << 24;
    box.result = none;
    box.stack = c->stack;
    uint32_t ctrl = mpu_hw->ctrl;       // here: off or on. SOS would put memguard's table back
    mpu_load(&c->regions);
    ICSR = ICSR_PENDSVCLR;
    box.until = boxcall_now + c->us;
    // An interrupt that uses floating point before the function does finds nothing to save, and would leave
    // its own values behind: the chip clears them on the way back.
    uint32_t fpccr = FPCCR;
#ifndef WITHOUT_FLOAT_FIX
    FPCCR = fpccr | FPCCR_CLRONRET;
#endif
    // Saved at once and not late: a late save to a bad address would be the interrupt's fault. Core 0's own
    // waiting registers are saved first.
#ifndef WITHOUT_LAZY_FIX
    __asm volatile("vmov s0, s0\n dsb\n isb" : : : "memory");
    FPCCR &= ~FPCCR_LSPEN;
#endif
    box.armed = 1;
    go_in((uint32_t)(uintptr_t)frame, c->stack.start);
    FPCCR = (FPCCR & ~(FPCCR_CLRONRET | FPCCR_LSPEN)) | (fpccr & (FPCCR_CLRONRET | FPCCR_LSPEN));
    mpu_hw->ctrl = ctrl;
    __asm volatile("dsb\n isb\n");
    return box.result;
}
