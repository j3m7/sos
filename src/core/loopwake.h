// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The main loop's sleep (docs/design/wake-on-event.md §3.2). A pass ends in loop_sleep(), which
// waits until the next pass is due, at most LOOP_SLEEP_MAX_US, and returns at once when work has
// arrived: a wake (loop_wake(), from any context on either core) or work found ready during the
// pass (loop_due_now(), shell_hurry()). Pure C but for the barriers and the event signal; the
// clock and the wait are the caller's (main.c gives the SDK's), so the logic is host tested
// (tests/test_loopwake.c).
//
// Phase 1 has one wake source, core 1 (WAKE_CORE1): a Lua request, its output, a prompt line or a
// script ending (lua_core1.c). The others come with phases 1b and 3 (the note's §8, the remark on
// decisions 6 and 8).
#ifndef SOS_LOOPWAKE_H
#define SOS_LOOPWAKE_H
#include <stdbool.h>
#include <stdint.h>

// The longest sleep: today's 5 ms, so no pass starts later than before (decision 1).
#define LOOP_SLEEP_MAX_US 5000u

// Wake classes (§3.3, decision 2): one bit each.
#define WAKE_CORE1 (1u << 0)            // core 1 handed core 0 something (lua_core1.c)
#define WAKE_CLASSES 1                  // bits in use (the counters' wakes by class)

// Any context, either core: work of these classes has arrived for the loop. Sets the bits with
// an atomic OR, then __dsb(), then __sev(), so a sleep that has checked the bits and is about to
// wait returns at once. The bits live in main SRAM: exclusives work across both cores only there
// (RP2350 datasheet §2.1.6.2; outside it, an exclusive loop runs forever).
void loop_wake(uint32_t classes);

// During a pass: the next pass should start no later than `at_us`.
void loop_due(uint64_t at_us);
// During a pass: the next pass should start at once (work is ready). shell_hurry() calls it.
void loop_due_now(void);
// When the next pass is due, as asked in this pass: 0 for at once, UINT64_MAX for no time asked.
uint64_t loop_due_at(void);

// The main loop's side. loop_pass_begin(), at the top of a pass, takes the wake bits (for this
// pass's polls; acquire order, so what the waker wrote before its wake is seen) and clears the
// due time. loop_sleep(), at the end, waits: `clock` reads the time, `wait` waits for an event or
// until the time given (it may return early; the SDK's best_effort_wfe_or_timeout()).
uint32_t loop_pass_begin(void);
void loop_sleep(uint64_t (*clock)(void), void (*wait)(uint64_t until_us));

// What started each pass, and the wait's work (`load polls`, test builds). Since the last reset.
typedef struct {
    uint32_t passes;                    // loop_sleep() calls
    uint32_t by_due_now;                // no sleep: work was ready (loop_due_now())
    uint32_t by_wake;                   // a wake ended the sleep, or came before it
    uint32_t by_due;                    // a due time ended it
    uint32_t by_cap;                    // LOOP_SLEEP_MAX_US ended it
    uint32_t waits;                     // wait() calls (more than sleeps: early returns)
    uint32_t wakes[WAKE_CLASSES];       // passes that took each class's bit
    uint32_t awake_run;                 // passes in a row without a sleep, now
    uint32_t awake_run_max;             // ... the longest run
} loopwake_stats_t;

const loopwake_stats_t *loop_stats(void);
void loop_stats_reset(void);

#endif
