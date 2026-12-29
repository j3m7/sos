// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Core 1's own timer alarm (docs/design/lua-arena.md §5.4): a tick every CORE1_TICK_US for a task
// kind that asks for one (core1_kind_t.tick), and its sleep. Core 0 claims the alarm and installs
// the handler once, at boot. After that core 1 writes only the timer's and its interrupt
// controller's registers and the two times below: no alarm pool, no spin lock, none of core 0's
// memory.

#ifndef SOS_CORE1_TICK_H
#define SOS_CORE1_TICK_H

#include <stdbool.h>
#include <stdint.h>

#define CORE1_TICK_US 50000

typedef struct {
    uint32_t tick_at;                   // the next tick, on the timer's low word
    uint32_t sleep_at;                  // the sleep's end, while `sleeping`
    bool sleeping;
} core1_tick_t;

// The handler's decision at `now` (the timer's low word, which wraps every 71 minutes): true when
// a tick is due, which sets the next one; *alarm_at is when the alarm should fire next, the
// tick or an earlier end of a sleep still ahead. Every time here is less than half the wrap away.
static inline bool core1_tick_due(core1_tick_t *t, uint32_t now, uint32_t *alarm_at) {
    bool due = (int32_t)(t->tick_at - now) <= 0;
    if (due)
        t->tick_at = now + CORE1_TICK_US;
    *alarm_at = t->tick_at;
    if (t->sleeping && (int32_t)(t->sleep_at - now) > 0 &&
        (int32_t)(t->sleep_at - t->tick_at) < 0)
        *alarm_at = t->sleep_at;
    return due;
}

// Core 0, at boot, before core 1 runs anything.
void core1_tick_init(void);

// The runner, on core 1, around a task's entry: `fn` is called from the alarm's interrupt now and
// then every CORE1_TICK_US.
void core1_tick_start(void (*fn)(void));
void core1_tick_stop(void);
// A tick for a kind that wants the alarm for its sleeps and has nothing to do in a tick.
void core1_tick_nothing(void);
// `fn` once at `at` (time_us_64()'s clock), instead of what the alarm was for; at once if that is past. It may come too
// early for a time more than 15 minutes ahead, and comes again every CORE1_TICK_US until something else is asked for.
void core1_tick_at(uint64_t at, void (*fn)(void));
// Core 0, with core 1 held in reset: the alarm is off.
void core1_tick_off(void);

// A ticking task, on core 1: wait until `until_us` (time_us_64()'s clock), or less: any interrupt
// or wake ends it, a tick at the latest. So the caller loops, and looks for a stop each time.
void core1_sleep(uint64_t until_us);

#endif
