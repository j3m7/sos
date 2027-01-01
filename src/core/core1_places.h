// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What takes turns on core 1 (docs/design/two-programs.md §2, §3): up to four programs or scripts, and services of the
// firmware's own, each in a place that it brings along (docs/design/service-places.md §3). To core/core1.c they are one task;
// each has a place here, with a small stack for the privileged code that serves its calls (native/run_core1.c). Where
// that code waits, it hands core 1 to another place, and core 1 sleeps only when all wait. Plus 2 W only.
//
// core1_turns.c is core 1's side, core1_places.c core 0's.

#ifndef SOS_CORE1_PLACES_H
#define SOS_CORE1_PLACES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/core1.h"
#include "core/core1_box.h"
#include "core/core1_mem.h"
#include "core/core1_mpu.h"
#include "core/core1_regions.h"
#include "core/core1_stoprule.h"
#include "core/meter.h"

#define CORE1_PLACES       4u           // each costs 1 KB of RAM, and about 10 KB more while its program runs
#define CORE1_PLACE_STACK  2048u        // each place's: the shared ones' at the bottom of core 1's stack
#define CORE1_SLOTS        (CORE1_PLACES + 4u)      // what can take turns at once: the shared places, and those that services bring along
// Core 1's whole stack while the places have it: theirs, and above them the loop's that gives the turns, with its interrupts.
#define CORE1_PLACES_STACK (CORE1_PLACES * CORE1_PLACE_STACK + 4096u)
#ifndef CORE1_TURN_US                   // (a test in tests/qemu has its own)
#define CORE1_TURN_US      10000u       // a program gives way after so long, if another has something to do
#endif

#define CORE1_LEAST_US     100u         // ... and has at least so long before one whose wait is over has it back

typedef struct {                        // code that stands still: its other registers are on its stack
    uint32_t limit, sp;
} core1_stand_t;

typedef struct core1_place core1_place_t;
struct core1_held;
struct core1_place {
    struct core1_held *held;            // core 0's alone: what it knows of it (below)
    // Core 0 writes these before CORE1_START, and nothing of it but `stop`, `news` and `mark` until CORE1_DONE.
    // (Its own code may change `table`: core1_place_table().)
    void (*entry)(core1_place_t *p);    // on core 1, on the place's own stack; returns when its program is over
    void *arg;
    core1_regions_t table;              // the MPU's, while it is its turn
    core1_span_t frames;                // where its program's stack may be, for the fault handler
    uint32_t stack;                     // the lowest address of its own code's, CORE1_PLACE_STACK long
    meter_id_t line;                    // whose time it is (core/meter.h)
    bool stays;                         // a stop is news for it and no reason to leave: a script ends by its own code
    bool doubles;                       // the double coprocessor is open to it, in its turns
    uint32_t *doubles_kept;             // ... and what was in it is here while another one's is, CORE1_DOUBLES_WORDS, zeros at first. NULL: not open
    // Variables at fixed addresses that others of its sort use too, whole regions' lines, and where its values of them are while another
    // one's are in place. They are swapped in before its code goes on, and only
    // if another one's are there. NULL: it has none.
    core1_span_t vars;
    uint32_t *kept;
    // Core 0: IDLE -> START, DONE -> IDLE. Core 1: the rest. It is over once no slot has it (core1_place_out()), and not at DONE.
    volatile int state;
    volatile bool stop;                 // core 0 asks it to stop
    volatile bool *stop_word;           // core 0: ... and says so here too, where what runs in it can read it; NULL: nowhere
    volatile bool news;                 // core 0 has done something it may be waiting for
    volatile bool mark;                 // core 0: its program is to be left, wherever it stands (then box_ring())
    // Core 1's. What it waits for and how often it has, for the stop rule (core/core1_stoprule.h).
    volatile uint8_t waiting;           // CORE1_WAIT_*
    volatile uint32_t waits, beats;
    bool idle;                          // the turn it has just given up is one of a wait
    bool over;                          // its own code has returned: the loop does the rest
    bool stop_seen;                     // its own code knows of the stop (`stays`)
    uint64_t look_at;                   // its own code is to have core 1 back then, from what it runs; UINT64_MAX: never
    uint64_t until;                     // ... for that time, or something core 0 does
    uint64_t left_at;                   // when its last turn was over
    uint64_t had;                       // microseconds of core 1, to compare with the other's
    uint64_t used;                      // ... and all it has had, for `ps`: core1_place_used()
    core1_stand_t stand;
};

extern core1_place_t core1_place[CORE1_PLACES];

// Which places take turns. Core 0 fills an empty slot, once all else of the place is written, CORE1_START too. Core 1's
// loop empties it, and that is the last it has to do with the place: its record and its stack may be freed then.
extern core1_place_t *volatile core1_slot[CORE1_SLOTS];
// Core 0's alone: none from this one on is filled. Core 1 looks through them at each call of a program, so it stops there.
extern volatile uint32_t core1_slots_to;

#define CORE1_DOUBLES_WORDS 6u

// Core 0. False: they are all taken.
static inline bool core1_place_put(core1_place_t *p) {
    for (unsigned i = 0; i < CORE1_SLOTS; i++)
        if (!core1_slot[i]) {
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            core1_slot[i] = p;
            uint32_t to = CORE1_SLOTS;
            while (!core1_slot[to - 1] && to > i + 1)   // one that core 1 empties meanwhile only makes it too high
                to--;
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            core1_slots_to = to;
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            return true;
        }
    return false;
}
static inline bool core1_place_out(const core1_place_t *p) {
    for (unsigned i = 0; i < CORE1_SLOTS; i++)
        if (core1_slot[i] == p)
            return false;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return true;
}

// --- core 1 (core1_turns.c) ---------------------------------------------------------------------------

// The task's entry: gives turns until core 0 has said core1_places_leave() and no place has a program.
void core1_places_run(void *stack);     // where core 1's stack starts
// A place's own code. The others have their turns, and core 1 sleeps if they all wait too: call it in a loop that looks for what
// it waits for, for `stop` and for `mark`.
void core1_place_wait(core1_place_t *p, uint64_t until);
// Into its program, and out of it at its call or fault. BOX_LOOK: it is marked, and is not to run any more; or, with
// `mark` not set, `look_at` has come or there is a stop its own code hasn't seen. Gives the
// other place its turn first when that is due. Nothing else may call box_go() for a place.
box_back_t core1_place_go(core1_place_t *p, box_regs_t *regs);

// Its own code has changed its `table`: the MPU has the new one before anything of its program runs again. Nothing comes between
// the change and this call: turns change only in the calls that a place makes itself (core1_place_go(), its waits and pauses).
void core1_place_table(core1_place_t *p);

// It has long work of its own to do: another place has its turn first if that is due.
void core1_place_pause(core1_place_t *p);

static inline bool core1_place_leaves(const core1_place_t *p) {
    return p->mark || (p->stop && !p->stays);
}

// Core 0: the microseconds it has had, with those of the turn it is having.
uint64_t core1_place_used(const core1_place_t *p);

#ifdef SOS_BOX_TEST
extern volatile uint32_t core1_turns;   // how often one place has followed the other
#endif

// --- core 0 (core1_places.c) --------------------------------------------------------------------------

// What a place can run: one for each sort of thing. All of it is core 0's but `entry`.
typedef struct {
    const char *name;                   // of the sort, for messages: "native"
    void (*entry)(core1_place_t *p);    // see core1_place_t
    uint8_t patience_s;                 // a stop may be ignored for so long
    bool program;                       // a fault is its own mistake; else the firmware's, which `health` counts
    bool stays, doubles;                // see core1_place_t
    bool stops_by_cut;                  // it may never look at a stop: being cut off is how it ends then, nothing it did wrong
    void (*cut)(void *of, const char *why);     // it was ended by a reset of core 1; its memory is still there
    // `ps`: whose it is, its memory and what it is. The number, times and state are filled in; of the state it may
    // make CORE1_ROW_ASKS out of RUNS or WAITS.
    void (*row)(void *of, core1_row_t *r);
    // The stop rule's, for one that stays (core/core1_stoprule.h). NULL, both: never, and none but the place's own.
    bool (*at_prompt)(void *of);        // core 0's own word: it is at a prompt where a line is waited for
    uint32_t (*beats)(void *of);        // the progress what runs in it has counted itself
    const char *beat;                   // what those are, as core1_kind_t's
    void (*kill)(void *of);             // `kill` was asked, and the stop comes next; NULL: nothing to note
    void (*watch)(void *of);            // at each look of core 0's loop while it runs; NULL: nothing to see to
    bool leaves;                        // it never looks at a stop: it is taken off core 1 at once
    void (*look)(void *of);             // for `ps`, before row(): what takes too long for a row; NULL: nothing does
} core1_place_kind_t;

typedef struct {
    const core1_place_kind_t *kind;
    const char *name;                   // its own, for messages; stays until core1_place_give()
    uint32_t id;                        // core/runid.h
    void *of;
} core1_place_job_t;

// What core 0 knows of a place, and core 1 never looks at.
typedef struct core1_held {
    core1_mem_t mem;                    // block NULL: the place is free
    core1_place_job_t job;
    uint64_t started_us;
    core1_stop_t stopping;              // what it has shown since it was asked to stop
    core1_ring_t ring;                  // core 1 was rung for, to leave its program
    core1_stop_verdict_t rung_for;      // ... and why
    void (*beside)(void *of);           // core1_place_beside()
    void *beside_of;
    // One that was brought along.
    core1_place_t *next;                // the list of those
    bool brought, ending;               // `ending`: nobody has it any more, and its memory goes once it is over
} core1_held_t;

// Core 1 is the places' now.
bool core1_places_on(void);
// Why core1_place_take() can't have one now, whatever the memory; NULL: it can.
const char *core1_places_refusal(bool script);
// Whether a program was told to stop and still has its place and memory.
bool core1_places_ending(void);
// A free place and its memory, and core 1's stack if this is the first, for its client to lay out before
// core1_place_start(): NULL when there is none, no memory, or the task is stopping. core1_place_give() gives it back,
// whether what it is for ran (DONE) or never started.
// Start it before anyone else can ask for one: an ask that fails gives core 1's stack back as long as core 1 has nothing
// to do, and a place in it that waits for its start would be left with the old address.
core1_place_t *core1_place_take(const core1_mem_want_t *want);
const core1_mem_t *core1_place_memory(const core1_place_t *p);
// What runs in it needs more than its memory, such as code that it shares: give(of) is called once, when its memory has been given
// back, by whichever way that goes, and so only when nothing of it runs any more. Not from inside that memory: `of` outlives it.
void core1_place_beside(core1_place_t *p, void (*give)(void *of), void *of);
const char *core1_place_start(core1_place_t *p, const core1_place_job_t *job);
void core1_place_give(core1_place_t *p);

// A place that a service brings along (service-places.md §3): its record and the runner's stack lie at the start of the
// memory's `priv`, which is closed to it, and core1_place_priv() is what `want->priv` asked for. It takes none of the
// shared places. NULL: as core1_place_take(), or CORE1_BROUGHT have one.
#define CORE1_BROUGHT      (CORE1_SLOTS - CORE1_PLACES)
core1_place_t *core1_place_bring(const core1_mem_want_t *want);
void *core1_place_priv(const core1_place_t *p);
const char *core1_place_bring_refusal(void);            // as core1_places_refusal()
size_t core1_place_bring_sram(const core1_mem_want_t *want);    // what it takes now, with core 1's stack if that isn't there
// At any moment, instead of core1_place_give(): it is taken off core 1, and nobody has it any more. Its memory goes at once,
// or from core 0's loop when core 1 needs longer than a moment.
void core1_place_end(core1_place_t *p);

bool core1_place_running(const core1_place_t *p);       // started, and not over
void core1_place_stop(core1_place_t *p);
void core1_place_stop_clear(core1_place_t *p);  // it was for something that is over
void core1_place_news(core1_place_t *p);        // what it may be waiting for is there: it has its turn at once
uint32_t core1_place_seconds(const core1_place_t *p);
// Once it is over: why, in a line for whoever started it. Logged here.
void core1_place_fault_text(const core1_place_t *p, const fault_info_t *f, char *why, size_t cap);
void core1_place_bad_text(const core1_place_t *p, const char *what, char *why, size_t cap);  // the firmware's own mistake
void core1_place_cut_text(const core1_place_t *p, char *why, size_t cap);

uint32_t core1_user_stack_low(void);    // core/core1.c: where core 1's stack starts, and with it the places'

#ifdef SOS_TEST_COMMANDS
// `core1 places`: part `n` of the memory of what runs in place `i`; false: it has none such.
typedef struct {
    uint32_t id;
    const char *name;
    core1_span_t at;
} core1_part_t;
#define CORE1_PARTS 5u
bool core1_place_part(unsigned i, unsigned n, core1_part_t *part);
#endif

// For core/core1.c.
// The `core1` health check's: only one runs, and it counts its own progress. Its count, what that is and how long it has
// run, or false.
bool core1_places_one(uint32_t *beats, const char **beat, uint32_t *run_s);
const char *core1_places_name(void);    // of the sort that runs
bool core1_places_running(void);        // any of them
bool core1_places_stopping(void);       // one runs, and all that do were asked to stop
void core1_places_stop(void);           // all: the task is to end
// The stop rule for each, and the end of the task. Not NULL: core 1 has to be reset, over the one with this name. Then
// core1_places_cut() for all.
const char *core1_places_poll(void);
void core1_places_cut(const char *why);
void core1_places_leave(bool leave);    // core 1: the task may end now, or (false) not any more
size_t core1_places_deepest(const uint32_t *stack, uint32_t pattern);   // the most a place has used of its stack

#endif
