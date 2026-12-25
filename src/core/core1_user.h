// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A task whose own entry runs without privilege on core 1 (docs/design/script-box.md §3): a script's
// interpreter, which is the firmware's own code. The runner (core/core1.c) stays privileged on the top
// CORE1_STACK_PRIV bytes of core 1's stack, where its interrupts run too. The entry runs below that,
// on the process stack, under an MPU table that lists all it may touch (core1_user_plan()), entered
// and left through the switch native programs use (core/core1_box.h). What needs privilege it asks of
// the runner with a supervisor call: its end, the clock, a sleep.
//
// A kind says that its entry can run so (core1_kind_t.user). Test builds of the Plus 2 W run it so,
// with a switch back (`core1 user`), to time both ways; no other build has any of this yet.
//
// The code a task runs is the same either way, so what differs asks core1_is_user() first:
// core1_now_us() and core1_wait_until() (core/core1_wait.h) are the two it needs.

#ifndef SOS_CORE1_USER_H
#define SOS_CORE1_USER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/core1_mem.h"
#include "core/core1_mpu.h"
#include "core/core1_regions.h"

#if defined(CORE1_MPU) && defined(SOS_BOX_TEST)
#define CORE1_USER 1
#endif

// --- the table (core1_user_plan.c: pure, tested on the host) --------------------------------------

typedef struct {
    core1_span_t image;                 // the firmware in flash: read, execute
    core1_span_t code;                  // the code that runs from RAM: read, execute. May be empty
    core1_span_t reads;                 // the statics a task reads, which core 0 writes: read only
    core1_span_t statics;               // the statics core 1 writes: read, write
    core1_span_t stack;                 // the task's part of core 1's stack: read, write
    core1_span_t block;                 // its SRAM block: read, write
    core1_span_t arena;                 // its arena: read, write. Empty: none of its own (it is in the block's piece)
    // What privileged code on core 1 keeps to itself: the table is refused if a region reaches into
    // either. Its statics (.core1_priv), and its part of the stack.
    core1_span_t priv, stack_priv;
} core1_user_mem_t;

// False when the table can't be made, which is a bug: the task must not start.
bool core1_user_plan(core1_regions_t *t, const core1_user_mem_t *m);

#ifdef CORE1_USER

#define CORE1_STACK_PRIV 4096u

// The task's calls: the number in r12, as a native program's (native/abi.h), then `svc #0`. The
// interpreter and the runner are one image, so the numbers are nobody's to keep. END: the entry's
// return. NOW: the clock, in r0 and r1. SLEEP: until the time in r0 and r1, or less (core1_sleep()).
enum { CORE1_USER_CALL_END = 1, CORE1_USER_CALL_NOW, CORE1_USER_CALL_SLEEP };

// How a task's run without privilege ended, when it wasn't by its entry's return or a fault.
typedef enum {
    CORE1_USER_FINE,
    CORE1_USER_BAD_STACK,               // a call with its stack pointer outside its part of the stack
    CORE1_USER_BAD_CALL,                // a call the runner doesn't know
    CORE1_USER_BAD_CHIP,                // core 1's security attribution isn't the expected one
} core1_user_end_t;

typedef struct {
    uint32_t calls;                     // the task's supervisor calls
    uint32_t clear_us;                  // clearing its arena before the start
    uint32_t stack_priv;                // the deepest use of the privileged part of the stack
    uint32_t status;                    // r0 at its end: a test program's (native/box_user.c)
} core1_user_stats_t;

// Core 0. The switch, on at boot; a task takes it as it is at its start.
void core1_user_set(bool on);
bool core1_user_on(void);
// The last task's that ran so.
const core1_user_stats_t *core1_user_stats(void);
// Where core 1's stack starts, for a test that aims at it (core/core1.c); 0: none is taken.
uint32_t core1_user_stack_low(void);
// The task has stopped at something it may not do and waits to be collected; which.
core1_user_end_t core1_user_ended(void);
const char *core1_user_end_text(core1_user_end_t e);
void core1_user_forget(void);

// Core 1, the runner, with the table on: entry(arg) without privilege on `stack`, after `mem`'s
// arena is cleared. Returns when the entry has. `stack_priv` is the part above, for the figures.
void core1_user_run(void (*entry)(void *), void *arg, core1_span_t stack, core1_span_t stack_priv,
                    const core1_mem_t *mem);

// Thread mode without privilege: the task's own code. A handler is privileged whatever CONTROL says,
// and reads its number in IPSR, where the task's code reads 0. Neither read needs privilege.
static inline __attribute__((always_inline)) bool core1_is_user(void) {
    uint32_t control, ipsr;
    __asm volatile("mrs %0, control" : "=r"(control));
    __asm volatile("mrs %0, ipsr" : "=r"(ipsr));
    return (control & 1u) && !ipsr;
}

// The task's side, each a supervisor call: only where core1_is_user().
uint64_t core1_user_now(void);
void core1_user_sleep(uint64_t until_us);

#else

#define CORE1_STACK_PRIV 0u

static inline bool core1_is_user(void) {
    return false;
}

#endif

#endif
