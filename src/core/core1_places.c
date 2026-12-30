// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Core 0's side of core/core1_places.h: the memory, the stop and the end of each program on core 1. What the commands
// that need core 1 for themselves call while they wait is core1_poll() alone, so all of it goes on from there.

#include "core/core1_places.h"

#ifdef CORE1_MPU

#include <string.h>

#include "hardware/sync.h"
#include "pico/time.h"

#include "core/core1_stoprule.h"
#include "core/core1_user.h"
#include "core/meter.h"

#define LEAVE_US 1000u                  // the loop on core 1 is asleep and has nothing left to do: microseconds

static struct {
    core1_mem_t mem;                    // block NULL: the place is free
    core1_place_job_t job;
    uint64_t started_us;
    core1_stop_t stopping;              // what it has shown since it was asked to stop
    core1_ring_t ring;                  // core 1 was rung for, to leave its program
    core1_stop_verdict_t rung_for;      // ... and why
} own[CORE1_PLACES];
static bool leaving;                    // the task is to end: nothing starts in it any more

static unsigned no(const core1_place_t *p) {
    return (unsigned)(p - core1_place);
}

bool core1_place_running(const core1_place_t *p) {
    int st = p->state;
    return st == CORE1_START || st == CORE1_RUNNING;
}

static unsigned running(void) {
    unsigned n = 0;
    for (unsigned i = 0; i < CORE1_PLACES; i++)
        n += core1_place_running(&core1_place[i]);
    return n;
}

bool core1_places_running(void) {
    return running() != 0;
}

bool core1_places_stopping(void) {
    for (unsigned i = 0; i < CORE1_PLACES; i++)
        if (core1_place_running(&core1_place[i]) && !core1_place[i].stop)
            return false;
    return running() != 0;
}

// --- a program's memory and its start -------------------------------------------------------------------

bool core1_places_ending(void) {
    for (unsigned i = 0; i < CORE1_PLACES; i++)
        if (own[i].mem.block && core1_place[i].stop)
            return true;
    return false;
}

const char *core1_places_refusal(const core1_kind_t *kind) {
    const core1_kind_t *k = core1_kind();
    if (!k)
        return NULL;
    if (!k->places)
        return core1_ready(kind);       // says whose it is
    if (leaving || core1_stop_asked())
        return "core 1 is still stopping what ran there: try again";
    for (unsigned i = 0; i < CORE1_PLACES; i++)
        if (!own[i].mem.block)
            return NULL;
    return core1_places_ending() ? "core 1 is still stopping a program: try again in a second"
                                 : "core 1 has no place for another program ('ps')";
}

core1_place_t *core1_place_take(const core1_mem_want_t *want) {
    const core1_kind_t *k = core1_kind();
    if (k && (!k->places || leaving || core1_stop_asked()))
        return NULL;
    for (unsigned i = 0; i < CORE1_PLACES; i++) {
        if (own[i].mem.block)
            continue;
        if (!core1_mem_take(want, &own[i].mem))
            return NULL;
        memset(own[i].mem.block, 0, own[i].mem.block_len);
        return &core1_place[i];
    }
    return NULL;
}

const core1_mem_t *core1_place_memory(const core1_place_t *p) {
    return &own[no(p)].mem;
}

const char *core1_place_start(const core1_kind_t *kind, core1_place_t *p, const core1_place_job_t *job) {
    unsigned i = no(p);
    p->stop = p->mark = p->news = false;    // the bell itself is never taken back: a ring too many does no harm
    own[i].job = *job;
    own[i].stopping = (core1_stop_t){0};
    own[i].ring = (core1_ring_t){0};
    own[i].started_us = time_us_64();
    p->line = meter_core1_line();
    if (core1_kind()) {
        __dmb();
        p->state = CORE1_START;
        box_ring();                     // the other one may compute
        __sev();
        return NULL;
    }
    leaving = false;
    core1_places_leave(false);
    p->state = CORE1_START;
    const char *why = core1_start(kind, (void *)(uintptr_t)core1_user_stack_low());
    if (why)
        p->state = CORE1_IDLE;
    return why;
}

// The last program is over: core 1's loop returns, and core 1 is free. It sleeps, so this is quick; were it not, the
// poll below sees to it.
static void end_task(void) {
    leaving = true;
    core1_places_leave(true);
    uint64_t until = time_us_64() + LEAVE_US;
    while (core1_task.state != CORE1_DONE && time_us_64() < until)
        __dmb();
    core1_end();                        // nothing before CORE1_DONE
}

static bool all_given(void) {
    for (unsigned i = 0; i < CORE1_PLACES; i++)
        if (own[i].mem.block)
            return false;
    return true;
}

void core1_place_give(core1_place_t *p) {
    if (core1_place_running(p))
        return;
    core1_mem_give(&own[no(p)].mem);
    p->state = CORE1_IDLE;
    if (!all_given())
        return;
    if (core1_kind())
        end_task();
    else
        core1_memory_give();            // it never started: core 1's stack may go back too
}

uint32_t core1_place_seconds(const core1_place_t *p) {
    return p->state != CORE1_IDLE ? (uint32_t)((time_us_64() - own[no(p)].started_us) / 1000000) : 0;
}

// --- a program's stop ------------------------------------------------------------------------------------

// One that waits looks at `stop` in its next turn, which the other may not give for long: then the ring.
void core1_place_stop(core1_place_t *p) {
    p->stop = true;
    __sev();
    if (running() > 1)
        box_ring();
}

// Without the ring it would have to wait for the end of the other one's turn.
void core1_place_news(core1_place_t *p) {
    p->news = true;
    __dmb();
    if (p->waiting != CORE1_WAIT_NONE && running() > 1)
        box_ring();
    __sev();
}

void core1_places_stop(void) {
    for (unsigned i = 0; i < CORE1_PLACES; i++)
        core1_place[i].stop = true;
    __dmb();
    if (running() > 1)
        box_ring();
}

// The stop rule for one. True: core 1 doesn't do as it was rung for, and only a reset helps.
static bool stop_poll(unsigned i) {
    core1_place_t *p = &core1_place[i];
    if (own[i].ring.last_us) {          // core 1 is about to leave its program
        if (!core1_ring_late(&own[i].ring, time_us_64())) {
            loop_due(time_us_64() + CORE1_RING_LOOK_US);
            return false;
        }
        __dmb();
        return core1_place_running(p);
    }
    core1_stop_look_t look = {
        .asked = p->stop, .waiting = p->waiting, .waits = p->waits, .beats = p->beats, .now_us = time_us_64(),
    };
    core1_stop_verdict_t v = core1_stop_judge(&own[i].stopping, &look, p->stop ? own[i].job.patience_s : 0);
    if (v == CORE1_STOP_GOES_ON)
        return false;
    own[i].rung_for = v;
    core1_ring_late(&own[i].ring, time_us_64());
    p->mark = true;
    box_ring();
    loop_due(time_us_64() + CORE1_RING_LOOK_US);
    return false;
}

const char *core1_places_poll(void) {
    for (unsigned i = 0; i < CORE1_PLACES; i++)
        if (core1_place_running(&core1_place[i]) && stop_poll(i))
            return own[i].job.name;
    if (core1_stop_asked() && !leaving && !core1_places_running()) {
        leaving = true;
        core1_places_leave(true);
    }
    if (core1_task.state == CORE1_DONE && all_given())
        core1_end();
    return NULL;
}

void core1_places_cut(const char *why) {
    for (unsigned i = 0; i < CORE1_PLACES; i++) {
        core1_place_t *p = &core1_place[i];
        if (!core1_place_running(p))
            continue;
        if (own[i].job.cut)
            own[i].job.cut(own[i].job.of, why);
        p->waiting = CORE1_WAIT_NONE;
        __dmb();
        p->state = CORE1_DONE;
    }
    leaving = true;
}

void core1_place_fault_text(const core1_place_t *p, const fault_info_t *f, char *why, size_t cap) {
    core1_say_fault(own[no(p)].job.name, true, f, why, cap);
}

void core1_place_cut_text(const core1_place_t *p, char *why, size_t cap) {
    core1_say_cut(own[no(p)].job.name, true, own[no(p)].rung_for == CORE1_STOP_TOO_LONG, own[no(p)].job.patience_s, why, cap);
}

size_t core1_places_deepest(const uint32_t *stack, uint32_t pattern) {
    size_t most = 0;
    for (unsigned i = 0; i < CORE1_PLACES; i++) {
        const uint32_t *low = stack + i * CORE1_PLACE_STACK / 4;
        size_t n = 0;
        while (n < CORE1_PLACE_STACK / 4 && low[n] == pattern)
            n++;
        size_t used = CORE1_PLACE_STACK - 4 * n;
        if (used > most)
            most = used;
    }
    return most;
}

#endif
