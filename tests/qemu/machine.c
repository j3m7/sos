// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// QEMU's mps3-an524, a Cortex-M33 with TrustZone, as far as tests/qemu needs it: start, output by
// semihosting, and what the SDK would give.

#include "machine.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "hardware/exception.h"
#include "hardware/irq.h"
#include "hardware/structs/psm.h"
#include "hardware/structs/watchdog.h"
#include "hardware/sync.h"
#include "pico/multicore.h"

#define TIMER      0x50000000u          // CMSDK timer 0: its interrupt is up until it is cleared
#define TIMER_IRQ  3u

extern uint32_t _sdata[], _edata[], _sidata[], _sbss[], _ebss[], _stack_top[];
fake_watchdog_t fake_watchdog;
fake_psm_t fake_psm;

static uint32_t semi(uint32_t op, const void *arg) {
    register uint32_t r0 __asm("r0") = op;
    register const void *r1 __asm("r1") = arg;
    __asm volatile("bkpt 0xab" : "+r"(r0) : "r"(r1) : "memory");
    return r0;
}
void say(const char *fmt, ...) {
    static char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    semi(4, line);
}
void leave(int code) {
    uint32_t block[2] = {0x20026, (uint32_t)code};
    semi(0x20, block);
    for (;;)
        ;
}
void panic(const char *fmt, ...) { say("FAILED: panic: %s\n", fmt); leave(5); }
void *_sbrk(int n) { (void)n; return (void *)-1; }

// The first 512 KB's protection controller. Secure code is refused what is marked Non-secure.
void __attribute__((noinline, section(".ramfunc.code_shut"))) code_shut(bool yes) {
    const uint32_t mpc = 0x58007000u;
    REG(mpc) = (REG(mpc) & ~0x100u) | 0x10u;    // the index stays, and a refusal is a bus error
    for (uint32_t i = 0; i <= REG(mpc + 0x10); i++) {
        REG(mpc + 0x18) = i;
        REG(mpc + 0x1c) = yes ? 0xffffffffu : 0;
    }
    __dsb();
    __isb();
}

void __attribute__((weak)) was_reset(void) {}   // the test's, if it wants one

void __attribute__((section(".ramfunc.tight_loop_contents"))) tight_loop_contents(void) {
    code_shut(false);
    if (fake_watchdog.ctrl != WATCHDOG_CTRL_TRIGGER_BITS ||
        fake_watchdog.scratch[4] || fake_psm.wdsel != 0x01fffff3u) {
        say("FAILED: it waits for a reset that doesn't come\n");
        leave(4);
    }
    was_reset();
    say("FAILED: the chip was reset: kind %08lx at %08lx from %08lx, %08lx\n", (unsigned long)fake_watchdog.scratch[0],
        (unsigned long)fake_watchdog.scratch[1], (unsigned long)fake_watchdog.scratch[2],
        (unsigned long)fake_watchdog.scratch[3]);
    leave(4);
}

static uint32_t __attribute__((aligned(512))) vectors[128];
void exception_set_exclusive_handler(int num, exception_handler_t h) { vectors[16 + num] = (uint32_t)(uintptr_t)h; }
exception_handler_t exception_get_vtable_handler(int num) { return (exception_handler_t)(uintptr_t)vectors[16 + num]; }
void irq_set_exclusive_handler(uint num, void (*h)(void)) { vectors[16 + num] = (uint32_t)(uintptr_t)h; }
void irq_set_enabled(uint num, bool on) {
    ((volatile uint8_t *)0xe000e400)[num] = 0x80;       // the SDK's priority for all of them
    REG(on ? 0xe000e100 : 0xe000e180) = 1u << num;
}

int multicore_doorbell_claim_unused(uint core_mask, bool required) { (void)core_mask, (void)required; return 0; }
uint multicore_doorbell_irq_num(uint bell) { (void)bell; return TIMER_IRQ; }
void multicore_doorbell_set_other_core(uint bell) {
    (void)bell;
    REG(TIMER + 8) = 0;                 // once
    REG(TIMER + 4) = 1;
    REG(TIMER) = 9;
}
void multicore_doorbell_set_current_core(uint bell) {
    (void)bell;
    REG(TIMER + 8) = 0;                 // once
    REG(TIMER + 4) = 1;
    REG(TIMER) = 9;
}
void multicore_doorbell_clear_current_core(uint bell) {
    (void)bell;
    REG(TIMER) = 0;
    REG(TIMER + 12) = 1;
    __dsb();
    REG(0xe000e280) = 1u << TIMER_IRQ;
}
void multicore_doorbell_clear_other_core(uint bell) { multicore_doorbell_clear_current_core(bell); }

static void hang(void) {
    uint32_t n;
    __asm volatile("mrs %0, ipsr" : "=r"(n));
    say("FAILED: exception %lu, which nobody expected; cfsr %08lx hfsr %08lx\n", (unsigned long)n,
        (unsigned long)REG(0xe000ed28), (unsigned long)REG(0xe000ed2c));
    leave(3);
}

// CPU 0 starts CPU 1 and waits, in RAM: QEMU now and then lets it go on after its wfi, and a test may have shut the code's memory
// by then (code_shut()).
static void __attribute__((noinline, noreturn, section(".ramfunc.start_and_wait"))) start_and_wait(void) {
    REG(0x50021118) = 0;                // CPUWAIT: CPU 1 starts, from the same vectors
    for (;;)
        __asm volatile("wfi");
}

static void __attribute__((used)) start_c(void) {
    if (REG(0x5001f000) == 0) {         // CPU 0 has no floating point unit here: CPU 1 does it all
        memcpy(_sdata, _sidata, (size_t)((char *)_edata - (char *)_sdata));     // for both
        start_and_wait();
    }
    memset(_sbss, 0, (size_t)((char *)_ebss - (char *)_sbss));
    for (unsigned i = 0; i < 128; i++)
        vectors[i] = (uint32_t)(uintptr_t)hang;
    fake_watchdog.ctrl = 0x47000000;    // as SOS has it: running, and it stops for a debugger
    fake_watchdog.scratch[4] = 0x6ab73121;  // the SDK's mark
    vectors[15] = (uint32_t)(uintptr_t)agent;
    REG(0xe000ed08) = (uint32_t)(uintptr_t)vectors;
    REG(0xe000ed88) |= 0xfu << 20;      // floating point
    __dsb();
    __isb();
    REG(0xd0000000) = 1;                // memory here, the core's number on the RP2350
    leave(tests() ? 1 : 0);
}
void __attribute__((naked)) reset(void) {
    __asm volatile("ldr r0, =_stack_top\n msr msp, r0\n b start_c\n .ltorg");
}
__attribute__((section(".vectors"), used)) static void *const first[] = {_stack_top, reset, hang, hang};
