// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The NMI, which the RP2350's redundancy coprocessor raises when a check fails, with the fault handler
// (src/core/fault.c) as the board has it: the record says where the core was, and the chip is reset.
// Here software raises it. It never goes back, so each case is an image of its own (run.sh, -DCASE):
//   0  in ordinary code      1  in an interrupt's handler
//   2  in a contained hard fault's, which waits      3  with no room on the stack: no frame, so no address
//   4  while the code's memory can't be read, as the flash while it is written: all it needs is in RAM
//   5  the same, but an ordinary fault: that read

#include "machine.h"

#include <string.h>

#include "core/core1_mpu.h"
#include "core/fault.h"
#include "hardware/structs/watchdog.h"

#define ICSR (*(volatile uint32_t *)0xe000ed04u)

bool __not_in_flash_func(core1_mpu_boxed)(void) { return CASE != 5; }     // a hard fault in ordinary code is contained, an NMI never

static uint32_t stack[64] __attribute__((aligned(8)));
extern char raise_here[];

static void __attribute__((noinline, naked)) __not_in_flash_func(raise_nmi)(void) {
    __asm volatile("ldr r0, =0xe000ed04\n mov.w r1, #0x80000000\n"
                   ".global raise_here\nraise_here: str r1, [r0]\n dsb\n isb\n b .\n .ltorg");
}

void agent(void) { raise_nmi(); }       // SysTick's
#if CASE == 2
void __wfe(void) { raise_nmi(); }       // on the fault handler's own stack
#endif

static void __attribute__((noinline)) __not_in_flash_func(with_code_shut)(void) {
    code_shut(true);
    if (CASE == 4)
        raise_nmi();
    (void)REG(0x10000000);
    tight_loop_contents();
}

static bool a_bus_fault(void) {
    extern char _sdata[], _edata[];
    uint32_t pc = fake_watchdog.scratch[1];
    bool ok = fake_watchdog.scratch[0] == 0x50f70101u && fake_watchdog.scratch[3] == 0x8200u &&
              pc >= (uint32_t)(uintptr_t)_sdata && pc < (uint32_t)(uintptr_t)_edata;
    fault_boot();
    const char *last = fault_last();
    return ok && last && strstr(last, "hard fault on core 1 at 0x3") && strstr(last, "bad memory access");
}

void was_reset(void) {
    if (CASE == 5) {
        bool good = a_bus_fault();
        say("%s: fault %d: %s\n", good ? "ok" : "FAILED", CASE, fault_last() ? fault_last() : "no record");
        leave(!good);
    }
    uint32_t pc = fake_watchdog.scratch[2], at = (uint32_t)(uintptr_t)raise_here & ~1u;     // core 1's word
    bool ok = fake_watchdog.scratch[0] == 0x50f70500u && fake_watchdog.scratch[1] == 0;
    ok = ok && (CASE == 3 ? pc == 0 : pc >= at && pc <= at + 16);
    fault_boot();
    const char *last = fault_last();
    ok = ok && last && strstr(last, "RCP/NMI") && strstr(last, CASE == 3 ? "core 1 at ?" : "core 1 at 0x");
    ok = ok && !fake_watchdog.scratch[0] && !fake_watchdog.scratch[2];
    say("%s: NMI %d: %s\n", ok ? "ok" : "FAILED", CASE, last ? last : "no record");
    leave(!ok);
}

int tests(void) {
    fake_watchdog.scratch[1] = fake_watchdog.scratch[2] = 0x55555555;   // an older record's
    fault_boot();
    if (CASE == 1) {
        ICSR = 1u << 26;                // SysTick's exception, pending
        __asm volatile("dsb\n isb");
    } else if (CASE == 2) {
        fault_contain(stack, sizeof stack, false, false, false);
        __asm volatile("udf #0");
    } else if (CASE == 3) {
        memset(stack, 0x11, sizeof stack);      // what would be read for a frame
        __asm volatile("msr msplim, %0\n msr msp, %0\n b raise_nmi" : : "r"(stack));
    }
    if (CASE >= 4)
        with_code_shut();
    raise_nmi();
    return 1;
}
