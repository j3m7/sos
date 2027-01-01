// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The core 1 runner (docs/design/card-jobs.md §3): the one owner of core 1, whatever it runs. It
// starts a task, watches it, asks it to stop, and parks core 1 when nothing has run for a while.
// It knows nothing about Lua, the card or any runtime: a task kind describes itself with a
// core1_kind_t, and keeps its own shared state with core 0 (Lua's mailbox and output ring in
// script/script_bridge.h).
//
// One task at a time. Its life: core 0 starts it (CORE1_START); core 1 runs the kind's entry
// (CORE1_RUNNING); the entry returns and the runner marks it over (CORE1_DONE) and wakes core 0's
// loop; core 0 collects what the task left (its output, its verdict) and ends it (core1_end():
// CORE1_IDLE). Only then may another task start.
//
// Core 1 stays warm between tasks, in the runner's loop on its one CORE1_STACK stack from the
// heap, and is parked (held in reset, its stack given back) CORE1_PARK_S after the last task
// ended. Core 1 is never reset while a task runs (§3.1): it may hold a mutex (malloc's, the SD
// driver's), which would then stay held, and core 0 would wait on it forever. A kind that holds no
// lock and allocates nothing may say so (resettable), and only it can be reset by its client.

#ifndef SOS_CORE1_H
#define SOS_CORE1_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/core1_box.h"
#include "core/core1_mem.h"
#include "core/core1_regions.h"
#include "core/fault_rule.h"
#include "core/loopwake.h"

struct shell;

#define CORE1_STACK (32 * 1024)         // core 1's one stack, from the heap (HEAP_CORE1)
#define CORE1_PARK_S 30                 // idle seconds after a task before core 1 is parked

// One thing that runs, for `ps` (shell/ps_cmd.c), which decides what of it whom is shown.
enum { CORE1_ROW_RUNS, CORE1_ROW_WAITS, CORE1_ROW_ASKS, CORE1_ROW_STOPPING, CORE1_ROW_ENDS };   // ENDS: over, but not collected
typedef struct core1_row {
    uint32_t id;                        // core/runid.h
    uint16_t uid;                       // who started it, and the name; NULL or "": by the uid alone
    const char *user;
    const struct shell *shell;          // whose job it is; NULL: none, or that has gone
    const void *line;                   // ... and which (shell_job_owner())
    bool cron;                          // cron started it, without a shell
    uint8_t state;                      // CORE1_ROW_*
    uint32_t age_s;
    uint64_t cpu_us;                    // of core 1
    uint32_t mem_bytes;                 // 0: not known
    uint32_t used_bytes;                // ... and what of it is in use; 0: not known
    bool looks;                         // core1_row_look() has something to do for it
    bool slow_stack;                    // its stack is in PSRAM for want of SRAM (a script's)
    char what[176];                     // its path and arguments: for its user and root
    uint8_t name_at, name_len;          // everybody's part of `what`: its name. Length 0: there is none to show
} core1_row_t;

typedef struct {
    const char *name;                   // for messages: "lua", "psram test", ...
    void (*entry)(void *arg);           // runs on core 1; returns when the task is over
    size_t stack;                       // the most stack the kind needs (at most CORE1_STACK)
    bool resettable;                    // may be reset while it runs (§3.1); false for most kinds
    // What runs, more closely than `name` (the script's name), for the `core1` health check;
    // NULL: the name. Called on core 0.
    const char *(*detail)(void);
    // What a beat is, for the `core1` health check's "<n> hooks/s": "hooks" (Lua's count
    // hook, about 20/s), "blocks" (a card job), "chunks"; NULL: "beats".
    const char *beat;
    // Called from an interrupt on core 1 every CORE1_TICK_US while the task runs (core1_tick.h),
    // which its core1_sleep() needs; NULL: no tick.
    void (*tick)(void);
    // The task has a box: it touches nothing but core 1's stack, its own memory (which has an arena)
    // and core 1's statics, takes no lock and allocates nothing outside its arena, and the runner
    // has the MPU hold it to that while the entry runs, by the table of its plan. A boxed kind without one isn't started
    // where there is an MPU table to make (CORE1_MPU).
    // Then the task can be cut off: by a fault of its own, or once it has ignored a stop for
    // `patience_s` (0: never) by core/core1_stoprule.h's rule. Core 1 is reset, and the
    // task is over (CORE1_DONE) without its entry having returned.
    bool boxed;
    uint8_t patience_s;
    // The next four are for a kind that runs in a place on the Plus 2 W, without privilege (script/script_run.c,
    // core/core1_user.h), and there alone. Such an entry reads the clock and sleeps only through core/core1_wait.h, and
    // reads nothing in RAM but what core/core1_statics.h lets it.
    // Which of core 1's statics such a task may write (core/core1_statics.h): what every task has, and one
    // language's.
    enum { CORE1_VARS_ALL, CORE1_VARS_LUA, CORE1_VARS_PYTHON, CORE1_VARS_NONE } vars;
    // For such a task at a prompt, the runner's own look (privileged, on core 1) at whether core 0
    // has a new line for it: the number of the last line sent, and *leave when the prompt is to be
    // left. `mem` is the task's memory, the runner's record of it: of that it may read only `told`. NULL: the
    // kind has no prompt.
    uint32_t (*line)(const core1_mem_t *mem, bool *leave);
    // Also for such a task, and read the same way: the number of the last request core 0 has answered, and how
    // much of the output it has taken. What core1_ask() and core1_room() (core/core1_wait.h) wait for. NULL:
    // the kind has none.
    const volatile uint32_t *(*answered)(const core1_mem_t *mem);
    const volatile uint32_t *(*taken)(const core1_mem_t *mem);
    // Core 0's own answer to "is this task at a prompt of mine, waiting for a line?", for the
    // heartbeat's CORE1_WAIT_LINE, which the task writes and core 0 doesn't believe by itself
    // (core/core1_stoprule.h). NULL: it never is.
    bool (*at_prompt)(void);
    // The task may be a program that never asks SOS for anything and so can't see a stop: being cut off
    // after its patience is then how it stops, nothing it did wrong.
    bool stops_by_cut;
    // A boxed kind that runs an unprivileged program (docs/design/native.md §4): it makes the MPU table
    // itself, on core 0, of the task's memory; false when it can't. Core 1 is reset after each of its
    // tasks, however it ended, before the memory is freed. NULL: the runner makes the table.
    bool (*plan)(core1_regions_t *t, const core1_mem_t *mem);
    // Its task is the places' (core/core1_places.h), where unprivileged programs take turns: each has its own memory,
    // stop and end there, and what is said here of a task's isn't meant. None needs a reset of core 1.
    bool places;
    // Core 0, when the task was cut off, before it is over; its memory is still there. `why` is one
    // line for whoever started it: the client answers no more of its requests.
    void (*cut)(const char *why);
    // For core1_row(): what it says of the task `i`, from 0; false past the last. A task that is alone finds its number,
    // state and times filled in. NULL: `ps` shows the name.
    bool (*row)(unsigned i, core1_row_t *r);
    void (*look)(unsigned i);           // core1_row_look(); NULL: no row has anything for it
    // `kill` (shell/ps_cmd.c), which has looked the number up in the rows and checked the rights: ask that one to end.
    // NULL, or why it goes on. Without it the task can't be stopped (a test's).
    const char *(*kill)(uint32_t id);
} core1_kind_t;

enum { CORE1_IDLE, CORE1_START, CORE1_RUNNING, CORE1_DONE };

// What the task is waiting for, if anything (the heartbeat, below). The `core1` health check says
// it, and `load` doesn't count a waiting core 1 as busy.
enum { CORE1_WAIT_NONE, CORE1_WAIT_CORE0, CORE1_WAIT_OUTPUT, CORE1_WAIT_LINE, CORE1_WAIT_SLEEP };

// What core 0 takes a task's word `waiting` for (the heartbeat is memory the task writes): a line
// only at a prompt core 0 has open itself, and nothing for a value that is none of the waits.
static inline uint8_t core1_wait_seen(uint8_t waiting, bool prompt) {
    if (waiting > CORE1_WAIT_SLEEP || (waiting == CORE1_WAIT_LINE && !prompt))
        return CORE1_WAIT_NONE;
    return waiting;
}

// Shared between the cores. Single words: no tearing. Core 1 changes the state only in the runner,
// outside the task's entry, so this isn't among the statics a task writes (core/core1_statics.h):
// a task's bug can't be made to say it is over.
typedef struct {
    volatile int state;                 // core 0: IDLE -> START, DONE -> IDLE; core 1: the rest
    volatile bool stop;                 // core 0 asks the task to stop; every kind polls it
} core1_task_t;

extern core1_task_t core1_task;

typedef struct {
    // The heartbeat, for the `core1` health check (docs/design/health.md §9.5): the task adds one
    // to `beats` as it makes progress (Lua's count hook, a card job's block), and sets
    // `waiting` while it waits for something. A task inside one long call does neither.
    volatile uint32_t beats;
    volatile uint8_t waiting;
    // One more for each wait begun, by a task that can wait many times without a beat (Lua's requests to
    // core 0): the stop rule tells one long wait from many short ones (core/core1_stoprule.h).
    volatile uint32_t waits;
} core1_pulse_t;

extern core1_pulse_t core1_pulse;

// The memory of the task about to start (core/core1_mem.h), for its client to lay out before
// core1_start(): NULL when it can't be had, or core 1 isn't free. The runner owns it: core1_end()
// frees it, or core1_memory_give() if the task didn't start after all. The client drops its
// pointers into it before either.
// core1_stack_take() comes first, before the client looks at what the heap has left
// (core1_mem_fits()): it takes core 1's stack if core 1 is parked, false when it can't be had.
// core1_memory_give() gives that back too when core 1 wasn't launched on it.
// The places take theirs with core1_places_stack_take(): it has another size (core/core1_places.h). Core 1 idle on the
// other's is parked first.
bool core1_stack_take(void);
bool core1_places_stack_take(void);
bool core1_places_has_stack(void);       // it is there already, and takes no more memory
const core1_mem_t *core1_memory_take(const core1_mem_want_t *want);
void core1_memory_give(void);
// Core 0, before it reads `len` bytes at an address the running task gave it: all of them are in
// core 1's stack or the task's memory, or, for a task with no arena, whose data is on the shared
// heap, in the heap. Nothing at all (len 0) is always fine.
bool core1_owns(const void *p, size_t len);
// Start a task of `kind` with `arg`: NULL, or why not ("core 1 is running lua"). If core 1 is
// parked, its stack is taken from the heap (leaving the reserve) and it is launched, and this
// waits up to 100 ms for it to accept flash lockouts.
const char *core1_start(const core1_kind_t *kind, void *arg);
// All of core1_start() that can be refused, but a box: NULL, and then core 1 waits, launched, for a
// core1_start() of this kind in the same pass, which starts it; or why not. For a caller that has
// something to do first that can't be taken back.
const char *core1_ready(const core1_kind_t *kind);
// The task has ended (CORE1_DONE) and its client has collected it: core 1 is free again.
void core1_end(void);
// Each task so far began with core 1's memory protection on (core/memguard.h), for the `mpu` health
// check: core 0 can't read core 1's MPU.
bool core1_guarded(void);
// The task's kind while one holds core 1 (from its start until core1_end()), else NULL.
const core1_kind_t *core1_kind(void);
// A task has started and not yet ended (CORE1_START or CORE1_RUNNING).
bool core1_running(void);
// The task's name for messages (its kind's), or NULL.
const char *core1_task_name(void);
// Seconds since the task started; 0 with none.
uint32_t core1_task_seconds(void);

// What runs, one after the other from i = 0; false past the last.
bool core1_row(unsigned i, core1_row_t *r);
// For `ps`, before it asks for row i: what takes too long to do for every row at once, up to 2.5 ms (a program's stack). The row
// has it then. Not for who only looks for a number.
void core1_row_look(unsigned i);
// Everybody may see `what` from `at` up to `end`.
static inline void core1_row_name(core1_row_t *r, size_t at, size_t end) {
    r->name_at = (uint8_t)at;
    r->name_len = (uint8_t)(end > at ? end - at : 0);
}
// Asks the one with this number to end: NULL, or why it goes on.
const char *core1_kill(uint32_t id);
// From a timer's interrupt on core 0: core 1 was seen at work, and counts as that for so long.
void core1_sampled(uint32_t us);

// Ask the task to stop (Ctrl-C, its shell gone, `kill`). It stops at its next check.
void core1_stop(void);
// The stop is over though the task goes on: Lua's prompt, where Ctrl-C stops a line, not the
// prompt.
void core1_stop_clear(void);
static inline bool core1_stop_asked(void) {
    return core1_task.stop;
}

// Core 1 wakes core 0's loop: a request, output, the task's end.
static inline void core1_wake(void) {
    loop_wake(WAKE_CORE1);
}

// A resettable kind's client: reset core 1 where it stands and give its stack back, whatever the
// task was doing (§3.1). The task is then over (CORE1_DONE). False, and nothing done, for a kind
// that isn't resettable.
bool core1_reset(void);

// The main loop: parks core 1 once it has been idle CORE1_PARK_S, and says when that's due.
void core1_poll(void);
// A fault that ends only the task (core/fault.h): if core 1 waits in the fault handler, reset it,
// tell the client and log it. True if it did. core1_poll() calls it; so does a flash write, which
// core 1 can't be paused for from there (core/flashop.c).
bool core1_collect_fault(void);
// What ended a task or a program, in a line for whoever started it. Logged here. `program`: its own mistake, not the
// firmware's. `by_cut`: that is how it stops, nothing it did wrong; `total`: after CORE1_STOP_TOTAL_S.
void core1_say_fault(const char *name, bool program, const fault_info_t *f, char *why, size_t cap);
void core1_say_cut(const char *name, bool by_cut, bool total, unsigned patience_s, char *why, size_t cap);
void core1_say_bad(const char *name, const char *what, char *why, size_t cap);     // a call the runner doesn't know

// Core 0, once at boot, before the first task.
void core1_boot(void);

#ifdef SOS_TEST_COMMANDS
// `core1 resets`: those of core 1 since boot, but for parking; and how many tasks began without its stack's limit.
unsigned core1_resets(unsigned *no_limit);
#endif

// Is core 1 up (launched on its stack), not parked?
bool core1_up(void);
// How deep the running or last task went into core 1's stack, in bytes. Kept while core 1 is parked. For the places in
// two parts, as each has its own limit: `peak` of the loop's, and `place_peak` of the place's that went deepest.
typedef struct {
    size_t peak, size;                  // peak 0: nothing has run yet
    size_t place_peak, place_size;      // place_size 0: the task had no places
    const char *kind;
} core1_stack_use_t;
core1_stack_use_t core1_stack_use(void);
// Of the two parts the one nearer to its limit.
static inline size_t core1_stack_peak(const core1_stack_use_t *u, size_t *size) {
    bool place = u->place_peak * u->size > u->peak * u->place_size;
    *size = place ? u->place_size : u->size;
    return place ? u->place_peak : u->peak;
}

#endif
