// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The core 1 runner (core/core1.h; docs/design/card-jobs.md §3), and the `core1` health check's
// reads of it (docs/design/health.md §9.5), which core/bgcheck.c judges.

#include "core/core1.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "hardware/sync.h"
#include "pico/flash.h"
#include "pico/multicore.h"
#include "pico/stdlib.h"

#include "core/bgcheck.h"
#include "core/core1_check.h"
#include "core/core1_mpu.h"
#include "core/core1_statics.h"
#include "core/core1_tick.h"
#include "core/heap.h"
#include "core/heaptag.h"

_Static_assert((int)BGCHECK_WAIT_CORE0 == (int)CORE1_WAIT_CORE0 &&
               (int)BGCHECK_WAIT_OUTPUT == (int)CORE1_WAIT_OUTPUT &&
               (int)BGCHECK_WAIT_LINE == (int)CORE1_WAIT_LINE &&
               (int)BGCHECK_WAIT_SLEEP == (int)CORE1_WAIT_SLEEP, "the heartbeat's waits");

#define LAUNCH_WAIT_US 100000           // for core 1 to accept flash lockouts after its launch

core1_task_t core1_task;
CORE1_STATIC core1_pulse_t core1_pulse;

static const core1_kind_t *kind;        // the task's (core 0's view: START until core1_end())
static void *task_arg;
static uint64_t started_us;             // when the task started
static uint64_t idle_since_us;          // when the last task ended, or core 1 was launched
static core1_mem_t memory;              // the task's, from core1_memory_take() to core1_end()

// --- core 1's stack ---------------------------------------------------------------------------

#define STACK_PATTERN 0x5a5aa5a5u

static uint32_t *stack;                 // CORE1_STACK bytes from the heap; grows down to here,
                                        // a boundary an MPU region can have
static void *stack_raw;                 // as the heap gave it
static size_t last_peak;                // the last task's, kept while the stack is given back
static const char *peak_kind;           // whose it is
static bool launched;                   // core 1 runs on it (not when only taken)
static bool painted;                    // a task was handed to core 1 on this stack (painted)

// Fill the unused part of the stack with a pattern, so core1_stack_peak() can see how deep the
// task goes. Leaves a margin below the current frame for this function and interrupts.
static void __attribute__((noinline)) stack_paint(void) {
    uint32_t here;
    uint32_t *limit = (uint32_t *)(((uintptr_t)&here - 256) & ~3u);
    for (uint32_t *p = stack; p < limit; p++)
        *p = STACK_PATTERN;
}

size_t core1_stack_peak(void) {
    if (!stack || !painted)
        return last_peak;
    const uint32_t *p = stack, *top = stack + CORE1_STACK / 4;
    while (p < top && *p == STACK_PATTERN)
        p++;
    size_t used = (size_t)((uintptr_t)top - (uintptr_t)p);
    // Before the first task, only the runner's loop has run: nothing to report yet.
    return peak_kind ? used : 0;
}

const char *core1_stack_peak_kind(void) {
    return peak_kind;
}

// --- core 1: the runner's loop -------------------------------------------------------------------

#ifdef CORE1_MPU
static core1_regions_t regions;         // a boxed task's, made by core 0 before its start
#endif

static void core1_main(void) {
    flash_safe_execute_core_init();     // let core 0 pause this core while it writes flash
    for (;;) {
        while (core1_task.state != CORE1_START)
            __wfe();
        __dmb();
        stack_paint();
        core1_task.state = CORE1_RUNNING;
        if (kind->tick)
            core1_tick_start(kind->tick);
#ifdef CORE1_MPU
        if (kind->boxed)
            core1_mpu_on(&regions);
#endif
        kind->entry(task_arg);
#ifdef CORE1_MPU
        core1_mpu_off();
#endif
        if (kind->tick)
            core1_tick_stop();
        core1_pulse.waiting = CORE1_WAIT_NONE;
        __dmb();
        core1_task.state = CORE1_DONE;
        core1_wake();                   // core 0 collects the task
    }
}

// --- core 0 --------------------------------------------------------------------------------------

// Hold core 1 in reset and give its stack back. Only where it holds nothing: idle in its loop, or
// in a resettable task.
static void park(void) {
    multicore_reset_core1();            // nothing runs on the stack now
    core1_tick_off();
    if (painted)                        // not a launch that failed: its stack holds old heap
        last_peak = core1_stack_peak();
    painted = false;
    launched = false;
    heap_release(HEAP_CORE1, stack_raw);
    stack = NULL;
}

bool core1_stack_take(void) {
    if (!stack) {
        // Leaves HEAP_RESERVE (#710).
        stack_raw = heap_alloc_reserved(HEAP_CORE1, core1_mem_piece(CORE1_STACK));
        stack = (uint32_t *)(((uintptr_t)stack_raw + CORE1_MEM_ALIGN - 1) &
                             ~(uintptr_t)(CORE1_MEM_ALIGN - 1));
    }
    return stack != NULL;
}

const core1_mem_t *core1_memory_take(const core1_mem_want_t *want) {
    if (core1_task.state != CORE1_IDLE || memory.block)
        return NULL;
    return core1_mem_take(want, &memory) ? &memory : NULL;
}

void core1_memory_give(void) {
    if (core1_task.state != CORE1_IDLE)
        return;
    core1_mem_give(&memory);
    if (stack && !launched) {               // taken for this start: core 1 never saw it
        heap_release(HEAP_CORE1, stack_raw);
        stack = NULL;
    }
}

static bool within(uintptr_t p, size_t len, uintptr_t start, size_t size) {
    return p >= start && p - start <= size && len <= size - (p - start);
}

bool core1_owns(const void *ptr, size_t len) {
    extern char __end__, __HeapLimit;
    uintptr_t p = (uintptr_t)ptr;
    if (!len)
        return true;
    if (within(p, len, (uintptr_t)stack, stack ? CORE1_STACK : 0) ||
        within(p, len, (uintptr_t)memory.block, memory.block ? memory.block_len : 0))
        return true;
    if (memory.arena)
        return within(p, len, (uintptr_t)memory.arena, memory.arena_len);
    return within(p, len, (uintptr_t)&__end__, (uintptr_t)&__HeapLimit - (uintptr_t)&__end__);
}

const char *core1_start(const core1_kind_t *k, void *arg) {
    static char busy[48];
    if (core1_task.state != CORE1_IDLE) {
        snprintf(busy, sizeof(busy), "core 1 is running %s", kind ? kind->name : "a task");
        return busy;
    }
    if (k->stack > CORE1_STACK)
        return "core 1's stack is too small for it";
    if (!core1_stack_take())
        return "no memory for core 1's stack";
    if (!launched) {
        launched = true;
        multicore_launch_core1_with_stack(core1_main, stack, CORE1_STACK);
        // A flash op before core 1 has run flash_safe_execute_core_init() is refused
        // (PICO_ERROR_NOT_PERMITTED): wait for it.
        uint64_t until = time_us_64() + LAUNCH_WAIT_US;
        while (!multicore_lockout_ready() && time_us_64() < until)
            tight_loop_contents();
        if (!multicore_lockout_ready()) {
            park();
            return "core 1 didn't start";
        }
        idle_since_us = time_us_64();
    }
#ifdef CORE1_MPU
    if (k->boxed && !core1_mpu_plan(&regions, stack, CORE1_STACK, &memory))
        return "its memory can't be protected (a bug)";
#endif
    kind = k;
    task_arg = arg;
    peak_kind = k->name;
    core1_task.stop = false;            // (beats run on across tasks: the check takes differences)
    painted = true;                     // core 1 paints the stack before the entry
    core1_pulse.waiting = CORE1_WAIT_NONE;
    started_us = time_us_64();
    __dmb();
    core1_task.state = CORE1_START;
    __sev();
    return NULL;
}

void core1_end(void) {
    if (core1_task.state != CORE1_DONE)
        return;
    kind = NULL;
    task_arg = NULL;
    core1_mem_give(&memory);
    __dmb();
    core1_task.state = CORE1_IDLE;
    idle_since_us = time_us_64();
}

const core1_kind_t *core1_kind(void) {
    return core1_task.state == CORE1_IDLE ? NULL : kind;
}

bool core1_running(void) {
    int st = core1_task.state;
    return st == CORE1_START || st == CORE1_RUNNING;
}

const char *core1_task_name(void) {
    return core1_kind() ? kind->name : NULL;
}

uint32_t core1_task_seconds(void) {
    return core1_task.state == CORE1_IDLE ? 0 : (uint32_t)((time_us_64() - started_us) / 1000000);
}

void core1_stop(void) {
    if (core1_task.state == CORE1_IDLE)
        return;
    core1_task.stop = true;
    __sev();
}

void core1_stop_clear(void) {
    core1_task.stop = false;
}

bool core1_reset(void) {
    if (!core1_kind() || !kind->resettable)
        return false;
    if (stack)
        park();
    core1_pulse.waiting = CORE1_WAIT_NONE;
    __dmb();
    core1_task.state = CORE1_DONE;
    return true;
}

void core1_poll(void) {
    if (core1_task.state != CORE1_IDLE || !stack)
        return;
    uint64_t due = idle_since_us + (uint64_t)CORE1_PARK_S * 1000000u;
    if (time_us_64() >= due) {
        __dmb();
        if (core1_task.state == CORE1_IDLE)     // checked again right here
            park();
    } else {
        loop_due(due);
    }
}

bool core1_up(void) {
    return launched;
}

// --- the `core1` health check --------------------------------------------------------------------

static bgcheck_core1_state_t check_state;

static void gather(bgcheck_core1_in_t *in) {
    bool running = core1_running();
    const core1_kind_t *k = running ? kind : NULL;
    *in = (bgcheck_core1_in_t){
        .running = running,
        .cancel = core1_task.stop,
        .waiting = running ? (bgcheck_wait_t)core1_pulse.waiting : BGCHECK_WAIT_NONE,
        .beats = core1_pulse.beats,
        .now_us = time_us_64(),
        .run_s = core1_task_seconds(),
        .name = !k ? NULL : k->detail ? k->detail() : k->name,
        .beat = k ? k->beat : NULL,
    };
}

health_step_t core1_check_step(void **state, bool cancel, health_result_t *out) {
    (void)state;
    if (!cancel) {
        bgcheck_core1_in_t in;
        gather(&in);
        bgcheck_judge_core1(&check_state, &in, out);
    }
    return HEALTH_DONE;
}

#ifdef SOS_TEST_COMMANDS
void core1_check_dump(health_print_fn print, void *arg) {
    bgcheck_core1_in_t c;
    gather(&c);
    char line[256];
    snprintf(line, sizeof(line),
             "core1: running %d, cancel %d, waiting %d, beats %lu, for %lu s, %s", c.running,
             c.cancel, c.waiting, (unsigned long)c.beats, (unsigned long)c.run_s,
             c.name ? c.name : "-");
    print(arg, line);
}
#endif
