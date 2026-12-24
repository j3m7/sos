// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "core/fault.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "hardware/structs/m33.h"
#include "hardware/structs/watchdog.h"
#include "hardware/watchdog.h"
#include "pico/platform.h"

#include "core/stackguard.h"

// The record: watchdog scratch registers 0-3 (the SDK uses 4-7 for reboots).
//   [0] magic (high 16 bits), kind, core
//   [1] program counter (fault) or the caller of panic()
//   [2] link register (fault) or the panic format string's address
//   [3] CFSR (fault) or the build the string belongs to (panic)
// A stack canary (KIND_STACK): [1] where the check failed, [2] the stack pointer then.
#define MAGIC        0x50f70000u
#define KIND_FAULT   1u
#define KIND_PANIC   2u
#define KIND_STACK   4u
#ifdef SOS_TEST_COMMANDS
#define KIND_TEST    3u     // fault_test_reset(): [1] the card write it fired before, [2] 0;
                            // fault_test_reset_block(): [1] the block it fired in, [2] 1
#endif

#define CFSR_STKOF       (1u << 20)     // UsageFault: stack limit (MSPLIM) reached
#define CFSR_UNDEFINSTR  (1u << 16)
#define CFSR_DIVBYZERO   (1u << 25)
#define CFSR_BUS         (0xffu << 8)   // BusFault status
#define CFSR_MEM         0xffu          // MemManage status

static char last[128];
static bool have_last;
static bool last_stack;

// In RAM, with the two below: a fault while flash is being erased or written (flashop.c, XIP
// off) would otherwise fetch the handler from flash and hang, and the watchdog's reset would
// carry no record (#546, audit F212). The record is in the scratch registers before the reboot
// call; if that call can't run, the watchdog's reset keeps them.
static void __attribute__((noreturn)) __not_in_flash_func(record_and_reset)(uint32_t kind,
                                                       uint32_t a, uint32_t b, uint32_t c) {
    watchdog_hw->scratch[0] = MAGIC | kind << 8 | get_core_num();
    watchdog_hw->scratch[1] = a;
    watchdog_hw->scratch[2] = b;
    watchdog_hw->scratch[3] = c;
    watchdog_reboot(0, 0, 0);           // resets the whole chip at once
    for (;;)
        ;
}

// --- hard fault ----------------------------------------------------------------------------------

// The handler's own stack: after a stack overflow the faulting stack has no room left.
static uint32_t fault_stack[128];

static void __attribute__((noreturn, used)) __not_in_flash_func(hardfault_c)(const uint32_t *frame) {
    uint32_t cfsr = m33_hw->cfsr;
    uint32_t pc = 0, lr = 0;
    // The exception frame (r0-r3, r12, lr, pc, xpsr), if it's where a stack can be. After a
    // stack overflow it wasn't pushed, so what's there isn't this fault's.
    uintptr_t f = (uintptr_t)frame;
    if (!(cfsr & CFSR_STKOF) && !(f & 3) && f >= SRAM_BASE && f + 32 <= SRAM_END) {
        lr = frame[5];
        pc = frame[6];
    }
    record_and_reset(KIND_FAULT, pc, lr, cfsr);
}

// All code here runs on the main stack.
// no_instrument_function: GCC would put SOS_STACK_TRACE's entry hook even here, ahead of the
// assembly, on the stack that may have just overflowed (its limit not yet lifted).
static void __attribute__((naked, no_instrument_function)) __not_in_flash_func(hardfault_entry)(void) {
    __asm volatile(
        "mov r0, sp\n"                  // the exception frame
        "movs r1, #0\n"
        "msr msplim, r1\n"              // no stack limit for the handler
        "ldr r1, =fault_stack_end\n"
        "ldr r1, [r1]\n"
        "mov sp, r1\n"
        "b hardfault_c\n"
        ".ltorg\n");
}

// Not const: a const pointer would sit in flash, which the handler can't read mid-erase.
static uint32_t *fault_stack_end __attribute__((used)) =
    fault_stack + sizeof(fault_stack) / sizeof(fault_stack[0]);

// --- panic (PICO_PANIC_FUNCTION, see CMakeLists.txt) -----------------------------------------------

void __attribute__((noreturn)) sos_panic(const char *fmt, ...) {
    record_and_reset(KIND_PANIC, (uint32_t)(uintptr_t)__builtin_return_address(0),
                     (uint32_t)(uintptr_t)fmt, (uint32_t)SOS_BUILD_EPOCH);
}

#ifdef SOS_TEST_COMMANDS
void fault_test_reset(uint32_t write_no) {
    record_and_reset(KIND_TEST, write_no, 0, 0);
}

void fault_test_reset_block(uint32_t block_no) {
    record_and_reset(KIND_TEST, block_no, 1, 0);
}
#endif

// --- stack canary (core/stackguard.h) ------------------------------------------------------------

// Called, instead of returning, by a protected function whose copy of the guard was overwritten:
// its locals, saved registers and return address can't be trusted, so nothing here goes back
// into them. It reads two registers, writes the record and resets (record_and_reset: stores to
// the watchdog's registers and watchdog_reboot(), the SDK's, unprotected), using a few words of
// the same stack: SP itself is still right, the overrun went upwards from a buffer. Both cores
// can get here; the reset is the whole chip's. No canary of its own (it would be checked against
// the guard it is reporting).
void __attribute__((noreturn, no_stack_protector)) __stack_chk_fail(void) {
    uint32_t sp;
    __asm volatile("mov %0, sp" : "=r"(sp));
    // The return address: just after the call, in the epilogue of the function that failed.
    uint32_t at = (uint32_t)(uintptr_t)__builtin_return_address(0) & ~1u;
    record_and_reset(KIND_STACK, at, sp, 0);
}

// --- next boot -----------------------------------------------------------------------------------

void fault_boot(void) {
    extern char __flash_binary_start, __flash_binary_end;
    // Take over the hard fault vector at run time: the vector table is in RAM and shared by
    // both cores. (It began this way because the SD card library's crash.c defined
    // isr_hardfault itself, so the handler couldn't be replaced at link time. SOS no longer
    // builds that file, but this still works for whatever is linked in.)
    ((uint32_t *)m33_hw->vtor)[3] = (uint32_t)(uintptr_t)hardfault_entry;

    uint32_t head = watchdog_hw->scratch[0];
    uint32_t a = watchdog_hw->scratch[1], b = watchdog_hw->scratch[2], c = watchdog_hw->scratch[3];
    have_last = false;
    last_stack = false;
    if ((head & 0xffff0000u) != MAGIC)
        return;
    watchdog_hw->scratch[0] = 0;        // reported once
    unsigned kind = (head >> 8) & 0xff, core = head & 0xff;

    if (kind == KIND_FAULT) {
        const char *what = c & CFSR_STKOF ? "stack overflow"
                         : c & CFSR_UNDEFINSTR ? "undefined instruction"
                         : c & CFSR_DIVBYZERO ? "division by zero"
                         : c & (CFSR_BUS | CFSR_MEM) ? "bad memory access" : "fault";
        if (a)
            snprintf(last, sizeof(last), "hard fault on core %u at 0x%08lx, called from 0x%08lx (%s, CFSR 0x%08lx)",
                     core, (unsigned long)a, (unsigned long)b, what, (unsigned long)c);
        else
            snprintf(last, sizeof(last), "hard fault on core %u (%s, CFSR 0x%08lx)", core, what,
                     (unsigned long)c);
    } else if (kind == KIND_STACK) {
        // The address is in the function whose check failed: look it up in build/sos.dis.
        snprintf(last, sizeof(last), "stack smashing detected on core %u, at 0x%08lx (sp 0x%08lx)",
                 core, (unsigned long)a, (unsigned long)b);
        last_stack = true;
    } else if (kind == KIND_PANIC) {
        // The message is a string in the firmware image: only readable if this is the same build.
        const char *msg = (const char *)(uintptr_t)b;
        bool same = c == (uint32_t)SOS_BUILD_EPOCH && msg >= &__flash_binary_start &&
                    msg < &__flash_binary_end;
        snprintf(last, sizeof(last), "panic on core %u, called from 0x%08lx: %.60s", core,
                 (unsigned long)a, same ? msg : "(message from another build)");
        for (char *p = last; *p; p++)
            if (*p == '\n')
                *p = ' ';
#ifdef SOS_TEST_COMMANDS
    } else if (kind == KIND_TEST) {
        snprintf(last, sizeof(last), b
                 ? "test reset: 'sd fault cut-reboot' fired inside block %lu sent to the card"
                 : "test reset: 'sd fault reboot' fired before card write %lu", (unsigned long)a);
#endif
    } else {
        return;
    }
    have_last = true;
}

const char *fault_last(void) {
    return have_last ? last : NULL;
}

bool fault_last_stack_smash(void) {
    return have_last && last_stack;
}

// --- testing -------------------------------------------------------------------------------------

static int recurse(int n);
static int (*volatile recurse_p)(int) = recurse;    // through a pointer: not optimized away

static int __attribute__((noinline)) recurse(int n) {
    volatile char pad[64];
    pad[0] = (char)n;
    return recurse_p(n + 1) + pad[0];
}

#ifdef SOS_TEST_COMMANDS
// The overrun: 64 bytes into a 16-byte buffer, through a pointer the compiler can't see the
// origin of (it is read back from a volatile), so it can neither prove the overrun nor drop the
// stores. The function has a local array, so -fstack-protector-strong gives it a canary, which
// sits above buf: the write reaches it on the way to the saved registers. The check at the end
// calls __stack_chk_fail() instead of returning to the corrupted return address. In an image
// built without canaries (SOS_STACK_PROTECTOR=OFF) it returns there instead: a hard fault.
static volatile unsigned smash_len = 64;

static void __attribute__((noinline)) smash(void) {
    char buf[16];
    char *volatile p = buf;
    for (unsigned i = 0; i < smash_len; i++)
        p[i] = (char)0xa5;              // never the guard's zero low byte
}

void fault_test_canary(void) {
    smash();
}
#endif

void fault_test(const char *how) {
    if (!strcmp(how, "fault"))
        __asm volatile("udf #0");
    else if (!strcmp(how, "stack"))
        recurse_p(0);
    else if (!strcmp(how, "panic"))
        panic("test panic from the 'crash' command");
    else if (!strcmp(how, "hang"))
        for (;;)
            ;
}
