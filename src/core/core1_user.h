// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A task whose own entry runs without privilege on core 1 (docs/design/script-box.md §3): a script's
// interpreter, which is the firmware's own code. It has a place (core/core1_places.h), and beside programs it takes its
// turns. The runner is privileged, on the place's small stack. The entry runs on the task's own stack, under an MPU table
// that lists all it may touch (core1_user_plan()), entered
// and left through the switch native programs use (core/core1_box.h). What needs privilege it asks of
// the runner with a supervisor call: its end, the clock, a sleep.
//
// A kind says that its entry runs so (core1_kind_t.user): Lua's and Python's. Every build for the
// Plus 2 W runs them so and in no other way. The Pico 2 W has no arena and no box: there a script's
// interpreter runs with privilege, as it always did.
//
// The interpreters' code is the same on both boards, so what differs asks core1_is_user() first:
// what core/core1_wait.h has.

#ifndef SOS_CORE1_USER_H
#define SOS_CORE1_USER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/core1.h"
#include "core/core1_box.h"
#include "core/core1_mem.h"
#include "core/core1_mpu.h"
#include "core/core1_places.h"
#include "core/core1_regions.h"
#include "core/fault.h"

#ifdef CORE1_MPU
#define CORE1_USER 1
#endif

// --- the table (core1_user_plan.c: pure, tested on the host) --------------------------------------

typedef struct {
    core1_span_t image;                 // the firmware in flash: read, execute
    core1_span_t code;                  // the code that runs from RAM: read, execute. May be empty
    core1_span_t reads;                 // the statics a task reads, which core 0 writes: read only
    core1_span_t told;                  // its own memory that core 0 writes: read only. May be empty
    core1_span_t statics;               // the statics core 1 writes: read, write.
    bool no_statics;                    // it has none, and `statics` is empty: a service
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
    CORE1_USER_LEFT,                    // a service ended by itself: it works until core 0 ends it
    CORE1_USER_BAD_CHIP,                // core 1's security attribution isn't the expected one
    CORE1_USER_FAULTED,                 // fault_taken() (core/fault.h) says at what
    CORE1_USER_CUT,                     // core 0 had it taken off core 1 (core1_place_t.mark)
} core1_user_end_t;

typedef struct {
    uint32_t calls;                     // the task's supervisor calls
    volatile uint32_t wakes;            // of them, how often it said that there is something for core 0
    uint32_t clear_us;                  // clearing its arena before the start, the others' turns meanwhile too
    uint32_t status;                    // r0 at its end: a test program's (native/box_user.c)
    uint32_t ticks;                     // ticks whose function it was made to run
    uint32_t ticks_skipped;             // ... and those it wasn't: no frame of its in its stack, or no room
} core1_user_stats_t;

#ifndef CORE1_USER_TICK_US              // (tests/qemu has its own)
#define CORE1_USER_TICK_US 1000000u     // a tick so often while its code computes
#define CORE1_USER_STOP_US 50000u       // ... and so often from a stop on, the first at once
#endif

// What the runner knows of such a task, in the part of the task's memory that is closed to it (core1_mem_t's `priv`).
// Core 0 fills in the first part before the start, and reads the rest.
typedef struct {
    void (*entry)(void *arg);           // without privilege, on the memory's `stack`
    void *arg;
    void (*tick)(void);                 // the task runs it itself, now and then; NULL: none
    const core1_mem_t *mem;
    // Privileged looks at what core 0 has told the task, of whose memory they may read only `told`. NULL: it has none.
    // The number of the last line sent to its prompt, and *leave when the prompt is to be left; the number of the last request that is answered;
    // how much of the output has been taken.
    uint32_t (*line)(const core1_mem_t *mem, bool *leave);
    const volatile uint32_t *(*answered)(const core1_mem_t *mem);
    const volatile uint32_t *(*taken)(const core1_mem_t *mem);

    // Core 1's.
    volatile uint32_t room_after;       // ROOM: what it was given, before the place's `waiting` says so
    volatile uint32_t end;              // core1_user_end_t, once the place is over
    fault_info_t fault;                 // CORE1_USER_FAULTED: at what
    core1_user_stats_t stats;
    box_regs_t regs;                    // while it stands still
    bool serves;                        // a service: WAKE and ROOM are all it may call
    uint32_t line_told;                 // the last line it was told of
    volatile bool painted;              // its stack is filled with a pattern: how deep it goes can be seen
    bool busy;                          // its tick's function runs: one at a time
    uint32_t psp, exc_return;           // what the tick interrupted: where, and the frame's kind
    uint32_t was[BOX_FRAME_BASIC / 4];  // ... and that frame's own words, as the hardware wrote them
} core1_user_t;

// Core 0: what such a task may touch, by its memory and the statics of its kind (core1_kind_t.vars). False: a bug.
bool core1_user_table(core1_regions_t *t, const core1_mem_t *mem, int vars);
// What `priv` of such a task's memory needs: its core1_user_t, and behind it its values of those statics.
size_t core1_user_priv(void);
// Core 0, before the start: they are its own from now on, and all zero. The second says where its value of the static `var` is.
void core1_user_vars(core1_place_t *p, const core1_mem_t *mem, int vars);
void *core1_user_var(const core1_place_t *p, const void *var);
// A place's entry (core/core1_places.h) for such a task: `arg` is its core1_user_t, and the place's table and `frames`
// are the task's.
void core1_user_entry(core1_place_t *p);
#ifdef SOS_BOX_TEST
extern core1_user_stats_t core1_user_last;       // the last task's that is over
#endif
const char *core1_user_end_text(core1_user_end_t e);
// Core 0: the most the task has used of its stack.
size_t core1_user_stack_peak(const core1_mem_t *mem);

#ifdef CORE1_USER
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

static inline bool core1_is_user(void) {
    return false;
}

static inline void core1_user_line(void) {}

#endif

#endif
