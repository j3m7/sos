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
// A kind says that its entry runs so (core1_kind_t.user): Lua's and Python's. Every build for the
// Plus 2 W runs them so and in no other way. The Pico 2 W has no arena and no box: there a script's
// interpreter runs with privilege, as it always did.
//
// The interpreters' code is the same on both boards, so what differs asks core1_is_user() first:
// core1_now_us() and core1_wait_until() (core/core1_wait.h) are the two it needs.

#ifndef SOS_CORE1_USER_H
#define SOS_CORE1_USER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/core1.h"
#include "core/core1_box.h"
#include "core/core1_mem.h"
#include "core/core1_mpu.h"
#include "core/core1_regions.h"

#ifdef CORE1_MPU
#define CORE1_USER 1
#endif

// --- the table (core1_user_plan.c: pure, tested on the host) --------------------------------------

typedef struct {
    core1_span_t image;                 // the firmware in flash: read, execute
    core1_span_t code;                  // the code that runs from RAM: read, execute. May be empty
    core1_span_t reads;                 // the statics a task reads, which core 0 writes: read only
    core1_span_t told;                  // its own memory that core 0 writes: read only. May be empty
    core1_span_t statics;               // the statics core 1 writes: read, write
    core1_span_t stack;                 // the task's part of core 1's stack: read, write
    core1_span_t block;                 // its SRAM block: read, write
    core1_span_t arena;                 // its arena: read, write. Empty: none of its own (it is in the block's piece)
    // What privileged code on core 1 keeps to itself: the table is refused if a region reaches into
    // any. Its statics (.core1_priv), its part of the stack, and of the task's memory.
    core1_span_t priv, stack_priv, mem_priv;
} core1_user_mem_t;

// False when the table can't be made, which is a bug: the task must not start.
bool core1_user_plan(core1_regions_t *t, const core1_user_mem_t *m);

// Where the frame of a tick's function goes (docs/design/script-box.md §3.1, rule 2): just below
// the frame the tick's interrupt left at `psp`, if that one lies in the task's part of the stack
// and there is room above the part's start, which is the stack's limit. 0: nowhere, the tick is
// skipped. Pure, as the table.
uint32_t core1_user_tick_at(core1_span_t stack, uint32_t psp, uint32_t exc_return);

// What the alarm's handler does with a tick that is due (§3.1, rules 1 and 5), from its own
// EXC_RETURN, which the hardware made. ENTER: it interrupted the task itself, thread mode on the
// process stack, so the task runs the function next. NOTE: it interrupted the runner or the switch;
// the runner enters it before the task goes on. DROP: the kind has nothing to run in a tick, or the
// last tick's function still runs (one at a time).
typedef enum { CORE1_USER_TICK_DROP, CORE1_USER_TICK_NOTE, CORE1_USER_TICK_ENTER } core1_user_tick_way_t;
core1_user_tick_way_t core1_user_tick_way(bool has_fn, bool busy, uint32_t exc_return);

#ifdef CORE1_USER

#define CORE1_STACK_PRIV 4096u

// The task's calls: the number in r12, as a native program's (native/abi.h), then `svc #0`. The
// interpreter and the runner are one image, so the numbers are nobody's to keep. END: the entry's
// return. NOW: the clock, in r0 and r1. SLEEP: until the time in r0 and r1, or less (core1_sleep()).
// TICK_DONE: where a tick's function returns to, back into what the tick interrupted. LINE: wait
// until core 0 has a new line for the task, or wants it to leave its prompt (the kind's `line`).
// WAKE: core 0 has something to look at. ASK: the same, then wait until it has answered the request with the
// number in r0. ROOM: wait until it has taken more of the output than the count in r0, or a stop is asked. A task that gives a wrong number waits for nothing or until it is stopped.
enum {
    CORE1_USER_CALL_END = 1,
    CORE1_USER_CALL_NOW,
    CORE1_USER_CALL_SLEEP,
    CORE1_USER_CALL_TICK_DONE,
    CORE1_USER_CALL_LINE,
    CORE1_USER_CALL_WAKE,
    CORE1_USER_CALL_ASK,
    CORE1_USER_CALL_ROOM,
};

// How a task's run without privilege ended, when it wasn't by its entry's return.
typedef enum {
    CORE1_USER_FINE,
    CORE1_USER_BAD_STACK,               // a call with its stack pointer outside its part of the stack
    CORE1_USER_BAD_CALL,                // a call the runner doesn't know
    CORE1_USER_BAD_CHIP,                // core 1's security attribution isn't the expected one
    CORE1_USER_FAULTED,                 // fault_taken() (core/fault.h) says at what
    CORE1_USER_CUT,                     // core 0 had it taken off core 1 (core1_user_leave())
} core1_user_end_t;

typedef struct {
    uint32_t calls;                     // the task's supervisor calls
    uint32_t clear_us;                  // clearing its arena before the start
    uint32_t stack_priv;                // the deepest use of the privileged part of the stack
    uint32_t status;                    // r0 at its end: a test program's (native/box_user.c)
    uint32_t ticks;                     // ticks whose function it was made to run
    uint32_t ticks_skipped;             // ... and those it wasn't: no frame of its in its stack part, or no room
} core1_user_stats_t;

// The last task's that ran so.
const core1_user_stats_t *core1_user_stats(void);
// Where core 1's stack starts, for a test that aims at it (core/core1.c); 0: none is taken.
uint32_t core1_user_stack_low(void);
// The task ended in one of these ways and waits to be collected; which. Core 1 is back in core1.c's loop then.
core1_user_end_t core1_user_ended(void);
void core1_user_say(core1_user_end_t e);     // core 1's loop: the last thing it does for such a task
// Core 0: the task is to be left, wherever it stands, or not entered any more. It stays so until core1_user_forget().
void core1_user_leave(void);
const char *core1_user_end_text(core1_user_end_t e);
void core1_user_forget(void);
// Core 0, when it had to reset core 1 under such a task: the privileged stack's depth, for the statistics.
void core1_user_cut(void);

// Core 0: the task is inside its wait for a line. The runner's word, from memory the task can't
// write: the heartbeat's CORE1_WAIT_LINE is the task's own and counts for nothing here.
bool core1_user_in_line(void);

// Core 1, the runner, with the table on: the kind's entry(arg) without privilege on `stack`, after
// `mem`'s arena is cleared. Returns when the task is over, and how it ended. `stack_priv` is the part above, for the
// figures. The kind's tick is the runner's to start here, not its caller's.
core1_user_end_t core1_user_run(const core1_kind_t *k, void *arg, core1_span_t stack,
                                core1_span_t stack_priv, const core1_mem_t *mem);

// The alarm's handler (core1_tick.c). Is the task that ticks one without privilege? Then a tick that
// is due is given to core1_user_tick() with the handler's own EXC_RETURN, and the handler leaves with
// what that returns: the same, or the one that enters the tick's function in the task (§3.1).
bool core1_user_ticks(void);
uint32_t core1_user_tick(uint32_t exc_return);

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
void core1_user_line(void);
void core1_user_wake(void);
void core1_user_ask(uint32_t number);
void core1_user_room(uint32_t taken);

#else

#define CORE1_STACK_PRIV 0u

static inline bool core1_is_user(void) {
    return false;
}

static inline bool core1_user_in_line(void) {
    return false;
}

static inline void core1_user_line(void) {}

#endif

#endif
