// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What stopped the firmware, kept across the reset it causes. A hard fault (bad memory access,
// undefined instruction, stack overflow, on either core), an SDK panic, a failed stack canary check
// (__stack_chk_fail(), core/stackguard.h) or a failed check of the redundancy coprocessor (an NMI)
// stores a short record in the watchdog's scratch registers, which survive a watchdog reset, and
// resets the chip at once. The next boot reads the record, logs it and clears it.
//
// Without this both ended in a breakpoint loop until the watchdog timeout (or for good, for a
// fault on core 1, which core 0 doesn't notice), and the next boot only knew "watchdog timeout".

#ifndef SOS_FAULT_H
#define SOS_FAULT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/fault_rule.h"

// Read and clear the record left by the previous run. Call once, early in main().
void fault_boot(void);

// What the record said, e.g. "hard fault on core 1 at 0x1000a3c4 (stack overflow)"; NULL if the
// last reset wasn't one of these.
const char *fault_last(void);

// True if that record was a stack canary's ("stack smashing detected on core 0, at 0x..."):
// a protected function found its copy of the guard overwritten (core/stackguard.h).
bool fault_last_stack_smash(void);

// --- a fault that ends only core 1's task (docs/design/lua-arena.md §5.6) ---------------------------
//
// While core 1's MPU has a box's table (core1_mpu_boxed(), core/core1_mpu.h) a hard fault, a panic, a
// failed assertion or a failed canary in the task's own code doesn't reset the chip: the task could
// only write its own memory.
// Of a task that runs an unprivileged program (docs/design/native.md §4) only the program's faults are
// contained: the runner beside it may write everything, and its own reset the chip.
// The handler keeps the record below and stays in a loop, until core 0 finds it and resets core 1
// (core1_poll()). Of a program in a place (core/core1_places.h) and a script it goes back to the runner instead, whose
// box_go() returns BOX_FAULT (core/core1_box.h).

// Core 0, before a task that may be contained starts: the stack it will run on (for a program: the
// memory its stack is in), whether it runs a program, and whether that is left after a fault. `says`: the program is
// the firmware's own code, a script's interpreter, and what it leaves of a panic of its is believed.
void fault_contain(const void *stack, size_t len, bool program, bool leaves, bool says);
// Core 1, before such code starts: nothing of an earlier one's.
void fault_says_nothing(void);
// Core 1's runner, after BOX_FAULT: what is known of it.
fault_info_t fault_taken(void);
// Core 0: core 1 has faulted and waits in the handler. `f` is what is known of it.
bool fault_contained(fault_info_t *f);
// The panic's message in `f`, if it is a string in this image, else NULL.
const char *fault_panic_text(const fault_info_t *f);
// Core 0, once it has reset core 1.
void fault_contained_clear(void);
#ifdef SOS_BOX_TEST
// Core 0, core 1 held or in its loop: the last fault of either way, cleared or not, and forgets it (all zero: none).
fault_info_t fault_test_take(void);
#endif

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
// Test builds only (`crash rcp`): a check of the redundancy coprocessor that fails, on the core that calls
// this. Privileged code only. Returns only if nothing came of it.
void fault_test_rcp(void);
// Test builds only (`crash flash-off`): the flash can't be read, as while it is erased, and then a fault:
// a read of it, or with `nmi` that check. Nothing is erased or written. Core 0, in flashop_run().
void fault_test_flash_off(bool nmi) __attribute__((noreturn));
#endif

#endif
