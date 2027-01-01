// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The core 1 runner (core/core1.h; docs/design/card-jobs.md §3), and the `core1` health check's
// reads of it (docs/design/health.md §9.5), which core/bgcheck.c judges.

#include "core/core1.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "hardware/regs/addressmap.h"
#include "hardware/sync.h"
#include "pico/flash.h"
#include "pico/multicore.h"
#include "pico/stdlib.h"

#include "core/bgcheck.h"
#include "core/core1_check.h"
#include "core/core1_mpu.h"
#include "core/memguard.h"
#include "core/core1_places.h"
#include "core/core1_statics.h"
#include "core/core1_stoprule.h"
#include "core/core1_tick.h"
#include "core/core1_box_chip.h"
#include "core/core1_user.h"
#include "core/fault.h"
#include "core/heap.h"
#include "core/heaptag.h"
#ifdef SOS_SAMPLER
#include "core/pcsample.h"
#endif
#include "core/log.h"
#include "core/meter.h"
#include "core/psheap.h"
#include "core/runid.h"

_Static_assert((int)BGCHECK_WAIT_CORE0 == (int)CORE1_WAIT_CORE0 &&
               (int)BGCHECK_WAIT_OUTPUT == (int)CORE1_WAIT_OUTPUT &&
               (int)BGCHECK_WAIT_LINE == (int)CORE1_WAIT_LINE &&
               (int)BGCHECK_WAIT_SLEEP == (int)CORE1_WAIT_SLEEP, "the heartbeat's waits");

#define LAUNCH_WAIT_US 100000           // for core 1 to accept flash lockouts after its launch

CORE1_READS core1_task_t core1_task;
#ifdef CORE1_HAS_PRIV
CORE1_PRIV core1_pulse_t core1_pulse;   // a script counts in its own memory (script/script_bridge.h)
#else
CORE1_STATIC core1_pulse_t core1_pulse;
#endif

// The task's (core 0's view: START until core1_end()). Core 1 reads it too, in core1_kind().
CORE1_READS static const core1_kind_t *kind;
static uint32_t task_id;               // `ps`'s
static volatile uint32_t sampled_ms;    // its time on core 1, by the timer's looks
static void *task_arg;
static uint64_t started_us;             // when the task started
static uint64_t idle_since_us;          // when the last task ended, or core 1 was launched
CORE1_READS static core1_mem_t memory;  // the task's, from core1_memory_take() to core1_end()

// --- core 1's stack ---------------------------------------------------------------------------

#define STACK_PATTERN 0x5a5aa5a5u
// With the part above the task's that stays privileged when a task runs without privilege
// (core/core1_user.h): a script has CORE1_STACK of it on either board. A task whose entry is a
// runner of its own (a native program's) has all of it.
#define STACK_ALL CORE1_STACK

static uint32_t *stack;                 // `stack_all` bytes from the heap; grows down to here,
                                        // a boundary an MPU region can have
static void *stack_raw;                 // as the heap gave it
static size_t stack_all;                // STACK_ALL, or CORE1_PLACES_STACK
static core1_stack_use_t last_use;      // the last task's, kept while the stack is given back
static const char *peak_kind;           // whose it is
static bool peak_places;                // it has small stacks at the bottom (core/core1_places.h)
static bool launched;                   // core 1 runs on it (not when only taken)
static bool painted;                    // a task was handed to core 1 on this stack (painted)

// Fill the unused part of the stack with a pattern, so core1_stack_use() can see how deep the
// task goes. Leaves a margin below the current frame for this function and interrupts.
static void __attribute__((noinline)) stack_paint(void) {
    uint32_t here;
    uint32_t *limit = (uint32_t *)(((uintptr_t)&here - 256) & ~3u);
    for (uint32_t *p = stack; p < limit; p++)
        *p = STACK_PATTERN;
}

core1_stack_use_t core1_stack_use(void) {
    if (!stack || !painted)
        return last_use;
    core1_stack_use_t u = {.size = CORE1_STACK, .kind = peak_kind};
    const uint32_t *p = stack, *top = stack + stack_all / 4;
#ifdef CORE1_MPU
    if (peak_places) {
        u.place_peak = core1_places_deepest(stack, STACK_PATTERN);
        u.place_size = CORE1_PLACE_STACK;
        u.size = stack_all - CORE1_PLACES * CORE1_PLACE_STACK;
        p += CORE1_PLACES * CORE1_PLACE_STACK / 4;
    }
#endif
    while (p < top && *p == STACK_PATTERN)
        p++;
    u.peak = (size_t)((uintptr_t)top - (uintptr_t)p);
    return u;
}

// --- core 1: the runner's loop -------------------------------------------------------------------

#ifdef CORE1_MPU
static core1_regions_t regions;         // a boxed task's, made by core 0 before its start
static core1_stop_t stopping;           // what a task asked to stop has shown since
#endif

static volatile bool unguarded;         // a task began without the table for SOS's own code

bool core1_guarded(void) {
    return !unguarded;
}

#ifdef SOS_TEST_COMMANDS
static volatile unsigned unlimited;     // tasks that began without the stack limit of core 1's launch
#endif

static void core1_main(void) {
    core1_mpu_own();                    // before anything else: each reset turns the MPU off
    flash_safe_execute_core_init();     // let core 0 pause this core while it writes flash
#ifdef CORE1_USER
    box_ring_listen();
#endif
#ifdef SOS_SAMPLER
    pcsample_core1();
#endif
    for (;;) {
        while (core1_task.state != CORE1_START)
            __wfe();
        __dmb();
        stack_paint();
        core1_task.state = CORE1_RUNNING;
#ifdef SOS_TEST_COMMANDS
        uint32_t limit;
        __asm volatile("mrs %0, msplim" : "=r"(limit));
        if (limit < (uintptr_t)stack || limit > (uintptr_t)stack + 64)
            unlimited++;
#endif
        if (!memguard_holds())
            unguarded = true;
        if (kind->tick)
            core1_tick_start(kind->tick);
#ifdef CORE1_MPU
        if (kind->boxed)
            core1_mpu_box(&regions);
#endif
        kind->entry(task_arg);
#ifdef CORE1_MPU
        if (kind->boxed)
            core1_mpu_own();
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

static bool has_places(const core1_kind_t *k) {
#ifdef CORE1_MPU
    return k && k->places;
#else
    (void)k;
    return false;
#endif
}

static const char *name_of(const core1_kind_t *k) {
#ifdef CORE1_MPU
    if (has_places(k))
        return core1_places_name();
#endif
    return k->name;
}

static bool stop_is_on(void) {
#ifdef CORE1_MPU
    if (has_places(kind) && core1_places_stopping())
        return true;
#endif
    return core1_task.stop;
}

#ifdef SOS_TEST_COMMANDS
static unsigned resets;                 // of core 1 since boot, but for those that park it
#endif

// Hold core 1 in reset. Only where it holds nothing: idle in its loop, or in a resettable task or
// a boxed one.
static void hold(void) {
    multicore_reset_core1();            // nothing runs on the stack now
#ifdef SOS_TEST_COMMANDS
    resets++;
#endif
#ifdef CORE1_MPU
    fault_contained_clear();            // one that came just before belongs to no later task
#endif
    core1_tick_off();
    if (painted)                        // not a launch that failed: its stack holds old heap
        last_use = core1_stack_use();
    painted = false;
    launched = false;
}

static void stack_give(void) {
    heap_release(HEAP_CORE1, stack_raw);
    stack = NULL;
}

static void park(void) {
    hold();
#ifdef SOS_TEST_COMMANDS
    resets--;
#endif
    stack_give();
}

static bool stack_take(size_t all) {
    if (stack && stack_all != all && core1_task.state == CORE1_IDLE) {
        if (launched)
            park();                     // it waits in its loop
        else
            stack_give();
    }
    if (!stack) {
        // Leaves HEAP_RESERVE (#710).
        stack_all = all;
        stack_raw = heap_alloc_reserved(HEAP_CORE1, core1_mem_piece(all));
        stack = (uint32_t *)(((uintptr_t)stack_raw + CORE1_MEM_ALIGN - 1) &
                             ~(uintptr_t)(CORE1_MEM_ALIGN - 1));
    }
    return stack != NULL;
}

bool core1_stack_take(void) {
    return stack_take(STACK_ALL);
}

#ifdef CORE1_MPU
bool core1_places_stack_take(void) {
    return stack_take(CORE1_PLACES_STACK);
}

bool core1_places_has_stack(void) {
    return stack && stack_all == CORE1_PLACES_STACK;
}
#endif

static bool stack_take_for(const core1_kind_t *k) {
#ifdef CORE1_MPU
    if (has_places(k))
        return core1_places_stack_take();
#endif
    (void)k;
    return core1_stack_take();
}

const core1_mem_t *core1_memory_take(const core1_mem_want_t *want) {
    if (core1_task.state != CORE1_IDLE || memory.block)
        return NULL;
    if (!core1_mem_take(want, &memory))
        return NULL;
    return &memory;
}

void core1_memory_give(void) {
    if (core1_task.state != CORE1_IDLE)
        return;
    core1_mem_give(&memory);
    if (stack && !launched)                 // taken for this start: core 1 never saw it
        stack_give();
}

static bool within(uintptr_t p, size_t len, uintptr_t start, size_t size) {
    return p >= start && p - start <= size && len <= size - (p - start);
}

bool core1_owns(const void *ptr, size_t len) {
    extern char __end__, __HeapLimit;
    uintptr_t p = (uintptr_t)ptr;
    if (!len)
        return true;
    if (within(p, len, (uintptr_t)stack, stack ? stack_all : 0) ||
        within(p, len, (uintptr_t)memory.block, memory.block ? memory.block_len : 0))
        return true;
    if (memory.arena)
        return within(p, len, (uintptr_t)memory.arena, memory.arena_len);
    return within(p, len, (uintptr_t)&__end__, (uintptr_t)&__HeapLimit - (uintptr_t)&__end__);
}

// Core 0's own knowledge of the task's prompt, and the heartbeat's wait as far as core 0 believes it.
static bool at_prompt(void) {
    return kind && kind->at_prompt && kind->at_prompt();
}

static uint8_t waiting_seen(void) {
    return core1_wait_seen(core1_pulse.waiting, at_prompt());
}

const char *core1_ready(const core1_kind_t *k) {
    static char busy[80];
    if (core1_task.state != CORE1_IDLE) {
        // After Ctrl-C the prompt is back at once, and a task that never looks takes a second to end. A
        // task that waits for a line has ended the one it was stopped in, and one that is over is its
        // shell's to collect.
        bool ends = core1_running() && stop_is_on() && waiting_seen() != CORE1_WAIT_LINE;
        snprintf(busy, sizeof(busy),
                 ends ? "core 1 is still stopping %.24s: try again in a second"
                      : "core 1 is running %.24s",
                 kind ? core1_task_name() : "a task");
        return busy;
    }
    if (k->stack > CORE1_STACK)
        return "core 1's stack is too small for it";
    if (!stack_take_for(k))
        return "no memory for core 1's stack";
    if (!launched) {
        launched = true;
        multicore_launch_core1_with_stack(core1_main, stack, stack_all);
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
    return NULL;
}

#ifdef CORE1_MPU
uint32_t core1_user_stack_low(void) {
    return (uint32_t)(uintptr_t)stack;
}
#endif

void core1_boot(void) {
#ifdef CORE1_USER
    box_ring_init();
#endif
}

const char *core1_start(const core1_kind_t *k, void *arg) {
    const char *no = core1_ready(k);
    if (no)
        return no;
#ifdef CORE1_MPU
    // A box is a program's here, by its kind's table. A script's is its place's (core/core1_user.h).
    if (k->boxed && !(k->plan && k->plan(&regions, &memory)))
        return "its memory can't be protected (a bug)";
    if (k->plan)                        // a program's stack is in its memory
        fault_contain(memory.arena, memory.arena_len, true, false, false);
    stopping = (core1_stop_t){0};
#endif
    kind = k;
    task_arg = arg;
    peak_kind = name_of(k);
    peak_places = has_places(k);
    core1_task.stop = false;            // (beats run on across tasks: the check takes differences)
    painted = true;                     // core 1 paints the stack before the entry
    core1_pulse.waiting = CORE1_WAIT_NONE;
    started_us = time_us_64();
    if (!has_places(k))                 // else each program has its own
        task_id = runid_next();
    sampled_ms = 0;
    meter_core1_start();                // before the task runs: its time is the line's that started it
    __dmb();
    core1_task.state = CORE1_START;
    __sev();
    return NULL;
}

void core1_end(void) {
    if (core1_task.state != CORE1_DONE)
        return;
#ifdef CORE1_MPU
    if (kind->plan && launched)
        hold();                         // nothing the program left pending outlives it
#endif
    meter_core1_end();
    kind = NULL;
    task_arg = NULL;
    core1_mem_give(&memory);
    if (stack && !launched)                 // the task was cut off: core 1 is in reset
        stack_give();
    __dmb();
    core1_task.state = CORE1_IDLE;
    idle_since_us = time_us_64();
}

const core1_kind_t *core1_kind(void) {
    return core1_task.state == CORE1_IDLE ? NULL : kind;
}

bool core1_running(void) {
    int st = core1_task.state;
#ifdef CORE1_MPU
    if (has_places(kind) && st != CORE1_IDLE && !core1_places_running())
        return false;                   // its loop alone goes on, until its last program is collected
#endif
    return st == CORE1_START || st == CORE1_RUNNING;
}

const char *core1_task_name(void) {
    return core1_kind() ? name_of(kind) : NULL;
}

uint32_t core1_task_seconds(void) {
    return core1_task.state == CORE1_IDLE ? 0 : (uint32_t)((time_us_64() - started_us) / 1000000);
}

void core1_stop(void) {
    if (core1_task.state == CORE1_IDLE)
        return;
    core1_task.stop = true;
#ifdef CORE1_MPU
    if (has_places(kind))
        core1_places_stop();
#endif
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

// A task that ignores a stop is cut off (stop_poll()): its kind has a patience, and its box is on.
static bool will_cut(const core1_kind_t *k) {
#ifdef CORE1_MPU
    return k->places || (k->boxed && k->patience_s);
#else
    (void)k;
    return false;
#endif
}

// --- a boxed task cut off (docs/design/lua-arena.md §5.6, §5.7) --------------------------------------

static unsigned faults;                 // contained since boot, for the `core1` health check
static char last_fault[HEALTH_TEXT_MAX];

#ifdef CORE1_MPU
// Does anything say core 1 was reset inside a lock? A boxed task takes none: a held one would hang
// core 0 at its next use, and what it guards may be half changed.
static bool lock_left(void) {
    bool held = heap_lock_held() || psheap_lock_held();
    uint32_t irqs = save_and_disable_interrupts();      // core 0's own handlers take some
    for (unsigned i = 0; i < NUM_SPIN_LOCKS; i++)
        held |= is_spin_locked(spin_lock_instance(i));
    restore_interrupts(irqs);
    return held;
}

static const char *task_label(void) {
    return kind->detail ? kind->detail() : kind->name;
}

// Nothing of it runs on core 1. Its stack stays until core1_end(): core 0 may be in the middle of a request that reads it.
static void cut_off(const char *why) {
    if (lock_left())
        panic("core 1 was cut off inside a lock");
    core1_pulse.waiting = CORE1_WAIT_NONE;
    if (kind->cut)
        kind->cut(why);
    if (has_places(kind))
        core1_places_cut(why);          // its loop is gone too: nothing else ends what is in them
    __dmb();
    core1_task.state = CORE1_DONE;
    core1_wake();
}

void core1_say_fault(const char *name, bool program, const fault_info_t *at_fault, char *why, size_t cap) {
    fault_info_t f = *at_fault;
    char what[112];
    fault_describe(&f, fault_panic_text(&f), what, sizeof(what));
    log_msg(SOS_LOG_KERN | SOS_LOG_ERR, "core 1: %.32s: %s", name, what);
    log_msg(SOS_LOG_KERN | SOS_LOG_ERR,
            "core 1: pc 0x%08lx lr 0x%08lx CFSR 0x%08lx address 0x%08lx; only the task was ended",
            (unsigned long)f.pc, (unsigned long)f.lr, (unsigned long)f.cfsr, (unsigned long)f.addr);
    unsigned long at = f.trap ? f.trap_at : f.pc;
    if (f.program && program)
        ;                               // its own mistake, not the firmware's: no warning
    else if (at)
        snprintf(last_fault, sizeof(last_fault), "%.18s faulted at 0x%08lx", name, at);
    else
        snprintf(last_fault, sizeof(last_fault), "%.18s: %.20s", name, fault_what(f.cfsr));
    faults += !(f.program && program);
    snprintf(why, cap, "%.32s stopped: %s", name, what);
}

static void task_fault_text(const fault_info_t *f, char *why, size_t cap) {
    core1_say_fault(task_label(), kind->plan, f, why, cap);
}

bool core1_collect_fault(void) {
    fault_info_t f;
    if (!core1_running() || !fault_contained(&f))
        return false;
    // Before anything is logged: that can write flash, which comes back here (core/flashop.c).
    hold();
    char why[160];
    task_fault_text(&f, why, sizeof(why));
    cut_off(why);
    return true;
}

#ifdef CORE1_USER
void core1_say_cut(const char *name, bool by_cut, bool total, unsigned patience_s, char *why, size_t cap) {
    if (!by_cut) {
        log_msg(SOS_LOG_KERN | SOS_LOG_WARNING,
                total ? "core 1: %.32s hadn't ended %u s after a stop: it was cut off"
                      : "core 1: %.32s ignored a stop for %u s: it was cut off",
                name, total ? CORE1_STOP_TOTAL_S : patience_s);
        snprintf(why, cap, "stopped: it ignored the stop, so it was cut off");
        return;
    }
    if (total)
        log_msg(SOS_LOG_KERN | SOS_LOG_WARNING, "core 1: %.32s hadn't ended %u s after a stop: it was cut off", name,
                CORE1_STOP_TOTAL_S);
    else
        log_msg(SOS_LOG_KERN | SOS_LOG_INFO, "core 1: %.32s stopped: it made no call, so it was cut off", name);
    snprintf(why, cap, "%s: stopped", name);
}

void core1_say_bad(const char *name, const char *what, char *why, size_t cap) {
    log_msg(SOS_LOG_KERN | SOS_LOG_ERR, "core 1: %.32s: %s; only the task was ended", name, what);
    snprintf(last_fault, sizeof(last_fault), "%.18s: a bad call", name);
    faults++;
    snprintf(why, cap, "%.32s stopped: %s", name, what);
}
#endif

// A stop the task doesn't act on (core/core1_stoprule.h).
static void stop_poll(void) {
    if (has_places(kind)) {
        const char *name = core1_places_poll();
        if (!name)
            return;
        hold();                         // before anything is logged: that can write flash
        log_msg(SOS_LOG_KERN | SOS_LOG_WARNING, "core 1: %.32s couldn't be taken off it: core 1 was reset", name);
        if (lock_left())
            panic("core 1 was cut off inside a lock");
        core1_pulse.waiting = CORE1_WAIT_NONE;
        core1_places_cut("stopped: core 1 had to be reset");
        __dmb();
        core1_task.state = CORE1_DONE;
        core1_wake();
        return;
    }
    core1_stop_look_t look = {
        .asked = core1_running() && core1_task.stop && will_cut(kind),
        .waiting = core1_pulse.waiting,
        .prompt = at_prompt(),
        .waits = core1_pulse.waits,
        .beats = core1_pulse.beats,
        .now_us = time_us_64(),
    };
    core1_stop_verdict_t v = core1_stop_judge(&stopping, &look, look.asked ? kind->patience_s : 0);
    if (v == CORE1_STOP_GOES_ON)
        return;
    hold();
    if (v == CORE1_STOP_IGNORED && kind->stops_by_cut) {
        char why[128];
        log_msg(SOS_LOG_KERN | SOS_LOG_INFO, "core 1: %.32s stopped: it made no call, so core 1 was reset",
                task_label());
        snprintf(why, sizeof(why), "%s: stopped", task_label());
        cut_off(why);
        return;
    }
    log_msg(SOS_LOG_KERN | SOS_LOG_WARNING,
            v == CORE1_STOP_IGNORED ? "core 1: %.32s ignored a stop for %u s: core 1 was reset"
                                    : "core 1: %.32s hadn't ended %u s after a stop: core 1 was reset",
            task_label(), v == CORE1_STOP_IGNORED ? kind->patience_s : CORE1_STOP_TOTAL_S);
    cut_off("stopped: it ignored the stop, so core 1 was reset");
}
#else
bool core1_collect_fault(void) {
    return false;
}
#endif

void core1_poll(void) {
#ifdef CORE1_MPU
    if (!core1_collect_fault())
        stop_poll();
#endif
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

void core1_sampled(uint32_t us) {
    sampled_ms = sampled_ms + us / 1000;
}

static uint8_t row_state(void) {
    if (core1_task.state == CORE1_DONE)
        return CORE1_ROW_ENDS;
    if (core1_task.stop)
        return CORE1_ROW_STOPPING;
    uint8_t w = waiting_seen();
    return w == CORE1_WAIT_NONE ? CORE1_ROW_RUNS : w == CORE1_WAIT_LINE ? CORE1_ROW_ASKS : CORE1_ROW_WAITS;
}

bool core1_row(unsigned i, core1_row_t *r) {
    const core1_kind_t *k = core1_kind();
    memset(r, 0, sizeof *r);
    if (!k)
        return false;
    if (!has_places(k)) {
        if (i)
            return false;
        r->id = task_id;
        r->state = row_state();
        r->age_s = core1_task_seconds();
        r->cpu_us = (uint64_t)sampled_ms * 1000;
        snprintf(r->what, sizeof r->what, "%s", k->name);
        core1_row_name(r, 0, strlen(r->what));
    }
    return k->row ? k->row(i, r) : !has_places(k);
}

void core1_row_look(unsigned i) {
    const core1_kind_t *k = core1_kind();
    if (k && k->look)
        k->look(i);
}

const char *core1_kill(uint32_t id) {
    const core1_kind_t *k = core1_kind();
    return k && k->kill ? k->kill(id) : "it can't be stopped";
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
        // Not for one that is cut off just when the check would fail with "no new task until it
        // returns", which it won't, and needn't.
        .cancel = core1_task.stop && !(k && will_cut(k)),
        .waiting = running ? (bgcheck_wait_t)waiting_seen() : BGCHECK_WAIT_NONE,
        .beats = core1_pulse.beats,
        .now_us = time_us_64(),
        .run_s = core1_task_seconds(),
        .name = !k ? NULL : k->detail ? k->detail() : k->name,
        .beat = k ? k->beat : NULL,
        .program = k && (k->plan || k->places),
    };
#ifdef CORE1_MPU
    // A script alone is judged by its own count, as on the Pico 2 W: a long call of its library is worth a word.
    if (has_places(k) && core1_places_one(&in->beats, &in->beat, &in->run_s))
        in->program = false;
#endif
}

health_step_t core1_check_step(void **state, bool cancel, health_result_t *out) {
    (void)state;
    if (!cancel) {
        bgcheck_core1_in_t in;
        gather(&in);
        bgcheck_judge_core1(&check_state, &in, out);
        // Until the next boot: these are bugs in the C code under a task (a program's own aren't
        // counted).
        if (faults && out->status != HEALTH_FAIL) {
            out->status = HEALTH_WARN;
            snprintf(out->text, sizeof(out->text), "%.40s; %u since boot", last_fault, faults);
        }
    }
    return HEALTH_DONE;
}

#ifdef SOS_TEST_COMMANDS
unsigned core1_resets(unsigned *no_limit) {
    *no_limit = unlimited;
    return resets;
}

void core1_check_dump(health_print_fn print, void *arg) {
    bgcheck_core1_in_t c;
    gather(&c);
    char line[256];
    snprintf(line, sizeof(line),
             "core1: running %d, cancel %d, waiting %d, beats %lu, for %lu s, %s", c.running,
             core1_task.stop, c.waiting, (unsigned long)c.beats, (unsigned long)c.run_s,
             c.name ? c.name : "-");
    print(arg, line);
}
#endif
