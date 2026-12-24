// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What stopped the firmware, kept across the reset it causes. A hard fault (bad memory access,
// undefined instruction, stack overflow, on either core), an SDK panic or a failed stack canary
// check (__stack_chk_fail(), core/stackguard.h) stores a short record in the watchdog's scratch
// registers, which survive a watchdog reset, and resets the chip at once. The next boot reads the record, logs it and clears it.
//
// Without this both ended in a breakpoint loop until the watchdog timeout (or for good, for a
// fault on core 1, which core 0 doesn't notice), and the next boot only knew "watchdog timeout".

#ifndef SOS_FAULT_H
#define SOS_FAULT_H

#include <stdbool.h>
#include <stdint.h>

// Read and clear the record left by the previous run. Call once, early in main().
void fault_boot(void);

// What the record said, e.g. "hard fault on core 1 at 0x1000a3c4 (stack overflow)"; NULL if the
// last reset wasn't one of these.
const char *fault_last(void);

// True if that record was a stack canary's ("stack smashing detected on core 0, at 0x..."):
// a protected function found its copy of the guard overwritten (core/stackguard.h).
bool fault_last_stack_smash(void);

// For testing: stop in the named way ("fault", "stack", "panic", "hang"). Returns only if `how`
// isn't one of them.
void fault_test(const char *how);

// The SDK's panic() (PICO_PANIC_FUNCTION in CMakeLists.txt): records the panic and resets.
void sos_panic(const char *fmt, ...) __attribute__((noreturn));

#ifdef SOS_TEST_COMMANDS
// Test builds only: reset now, leaving a record that says `sd fault reboot` fired before card
// write `write_no` (files/sdfault.h). The next boot reports it like a fault: "last reset: ...".
void fault_test_reset(uint32_t write_no) __attribute__((noreturn));
// The same for `sd fault cut-reboot`: inside block `block_no` sent to the card.
void fault_test_reset_block(uint32_t block_no) __attribute__((noreturn));

// Test builds only (`crash canary`): overrun a local buffer in a protected function, so the stack
// canary's check fails and the board resets with "stack smashing detected". Doesn't return.
void fault_test_canary(void);
#endif

#endif
