// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Core 0's side of core/core1_places.h: the memory, the stop and the end of what is in each place. What the commands
// that need core 1 for themselves call while they wait is core1_poll() alone, so all of it goes on from there.

#include "core/core1_places.h"

#ifdef CORE1_MPU

#include <stdio.h>
#include <string.h>

#include "hardware/sync.h"
#include "pico/time.h"

#include "core/core1_stoprule.h"
#include "core/core1_tick.h"
#include "core/core1_user.h"
#include "core/log.h"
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

// Until its slot is empty core 1's loop still has the place, though it says DONE already. Only then is there anything to look
// for: core 0's loop asks for each place, many times a round.
bool core1_place_running(const core1_place_t *p) {
    int st = p->state;
    return st == CORE1_START || st == CORE1_RUNNING || (st == CORE1_DONE && !core1_place_out(p));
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

// --- the kind -------------------------------------------------------------------------------------------

// The i-th that was started and isn't given back.
static core1_place_t *held(unsigned i) {
    for (core1_place_t *p = core1_place; p < core1_place + CORE1_PLACES; p++)
        if (p->state != CORE1_IDLE && !i--)
            return p;
    return NULL;
}

const char *core1_places_name(void) {
    const core1_place_t *p = held(0);
    return p ? own[no(p)].job.kind->name : "a program";
}

static const char *places_detail(void) {
    const core1_place_t *p = held(0);
    return !p ? "a program" : held(1) ? "several programs" : own[no(p)].job.name;
}

static bool places_row(unsigned i, core1_row_t *r) {
    const core1_place_t *p = held(i);
    if (!p)
        return false;
    const core1_place_job_t *job = &own[no(p)].job;
    r->id = job->id;
    r->state = !core1_place_running(p) ? CORE1_ROW_ENDS
               : p->stop               ? CORE1_ROW_STOPPING
               : p->waiting != CORE1_WAIT_NONE ? CORE1_ROW_WAITS : CORE1_ROW_RUNS;
    r->age_s = core1_place_seconds(p);
    r->cpu_us = core1_place_used(p);
    job->kind->row(job->of, r);
    return true;
}

static const char *places_kill(uint32_t id) {
    core1_place_t *p;
    for (unsigned i = 0; (p = held(i)) != NULL; i++) {
        const core1_place_job_t *job = &own[no(p)].job;
        if (job->id != id)
            continue;
        if (job->kind->kill)
            job->kind->kill(job->of);
        core1_place_stop(p);
        return NULL;
    }
    return "it has just ended";
}

// One alone at its prompt: the runner's own word, so core 0 can go by it (core/core1.h).
static bool places_at_prompt(void) {
    const core1_place_t *p = held(0);
    return p && !held(1) && p->waiting == CORE1_WAIT_LINE;
}

bool core1_places_one(uint32_t *beats, const char **beat, uint32_t *run_s) {
    const core1_place_t *p = held(0);
    if (!p || held(1) || !own[no(p)].job.kind->beats || !core1_place_running(p))
        return false;
    const core1_place_job_t *job = &own[no(p)].job;
    *beats = p->beats + job->kind->beats(job->of);
    *beat = job->kind->beat;
    *run_s = core1_place_seconds(p);
    return true;
}

#ifdef SOS_TEST_COMMANDS
static core1_span_t span(const void *at, size_t len) {
    uint32_t from = (uint32_t)(uintptr_t)at;
    return (core1_span_t){from, from + (uint32_t)len};
}

bool core1_place_part(unsigned i, unsigned n, core1_part_t *part) {
    if (i >= CORE1_PLACES || !core1_place_running(&core1_place[i]))
        return false;
    const core1_mem_t *m = &own[i].mem;
    const bool script = own[i].job.kind->stays;
    part->id = own[i].job.id;
    if (!script && n < 3) {             // a program: its code is at the start of the arena, and its block is the runner's
        static const char *const names[] = {"code", "data", "private"};
        core1_span_t data = core1_place[i].frames;
        part->name = names[n];
        part->at = n == 0 ? (core1_span_t){(uint32_t)(uintptr_t)m->arena, data.start} : n == 1 ? data : span(m->block, m->block_len);
    } else if (script) {
        static const char *const names[] = {"stack", "arena", "block", "answers", "private"};
        const core1_span_t at[] = {span(m->stack, m->stack_len), span(m->arena, m->arena_len), span(m->block, m->block_len),
                                   span(m->told, m->told_len), span(m->priv, m->priv_len)};
        part->name = n < CORE1_PARTS ? names[n] : "";
        part->at = n < CORE1_PARTS ? at[n] : (core1_span_t){0};
    } else {
        return false;
    }
    return part->at.end > part->at.start;
}
#endif

static const core1_kind_t places_kind = {
    .name = "programs", .entry = core1_places_run, .stack = CORE1_PLACES_STACK, .places = true,
    .detail = places_detail, .tick = core1_tick_nothing, .row = places_row, .kill = places_kill,
    .at_prompt = places_at_prompt,
};

bool core1_places_on(void) {
    return core1_kind() == &places_kind;
}

// --- a program's memory and its start -------------------------------------------------------------------

bool core1_places_ending(void) {
    for (unsigned i = 0; i < CORE1_PLACES; i++)
        if (own[i].mem.block && core1_place[i].stop)
            return true;
    return false;
}

const char *core1_places_refusal(bool script) {
    if (!core1_kind())
        return NULL;
    if (!core1_places_on())
        return core1_ready(&places_kind);       // says whose it is
    if (leaving || core1_stop_asked())
        return "core 1 is still stopping what ran there: try again";
    for (unsigned i = 0; i < CORE1_PLACES; i++)
        if (!own[i].mem.block)
            return NULL;
    return core1_places_ending() ? "core 1 is still stopping a program: try again in a second"
         : script              ? "core 1 has no place for another script ('ps')"
                               : "core 1 has no place for another program ('ps')";
}

core1_place_t *core1_place_take(const core1_mem_want_t *want) {
    if (core1_kind() && (!core1_places_on() || leaving || core1_stop_asked()))
        return NULL;
    if (!core1_places_stack_take())     // first: what is asked of the heap then is what is left beside it
        return NULL;
    for (unsigned i = 0; i < CORE1_PLACES; i++) {
        if (own[i].mem.block)
            continue;
        if (!core1_mem_take(want, &own[i].mem))
            break;
        // What the heap's last user left. (A stack and an arena are core 1's to clear.)
        core1_mem_t *m = &own[i].mem;
        memset(m->block, 0, m->block_len);
        if (m->told)
            memset(m->told, 0, m->told_len);
        if (m->priv)
            memset(m->priv, 0, m->priv_len);
        core1_place[i].kept = NULL;     // the last one's
        return &core1_place[i];
    }
    core1_memory_give();                // the stack, if it was taken for this one
    return NULL;
}

const core1_mem_t *core1_place_memory(const core1_place_t *p) {
    return &own[no(p)].mem;
}

// Only while core 1's loop doesn't run.
static void slots_empty(void) {
    for (unsigned i = 0; i < CORE1_SLOTS; i++)
        core1_slot[i] = NULL;
}

const char *core1_place_start(core1_place_t *p, const core1_place_job_t *job) {
    unsigned i = no(p);
    if (core1_kind() && (!core1_places_on() || leaving || core1_stop_asked()))
        return "core 1 is still stopping what ran there: try again";    // asked since it was taken
    p->entry = job->kind->entry;
    p->stays = job->kind->stays;
    p->doubles = job->kind->doubles;
    p->stop = p->mark = p->news = false;    // the bell itself is never taken back: a ring too many does no harm
    own[i].job = *job;
    own[i].stopping = (core1_stop_t){0};
    own[i].ring = (core1_ring_t){0};
    own[i].started_us = time_us_64();
    p->line = meter_core1_line();
    p->stack = core1_user_stack_low() + i * CORE1_PLACE_STACK;
    p->state = CORE1_START;
    if (core1_kind()) {
        if (!core1_place_put(p)) {
            p->state = CORE1_IDLE;
            return "core 1 has no turn for it ('ps')";
        }
        box_ring();                     // the other one may compute
        __sev();
        return NULL;
    }
    leaving = false;
    core1_places_leave(false);
    core1_place_put(p);                 // nothing else has a slot: core 1 is idle
    const char *why = core1_start(&places_kind, (void *)(uintptr_t)core1_user_stack_low());
    if (why) {
        slots_empty();
        p->state = CORE1_IDLE;
    }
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
    if (core1_place_running(p)) {       // its memory would stay taken until a restart
        log_msg(SOS_LOG_KERN | SOS_LOG_ERR, "core 1: %.32s was given back while it runs (a bug)", own[no(p)].job.name);
        return;
    }
    p->stop_word = NULL;                // it is in that memory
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

// Whether one that is asked to stop needs the ring: one that waits looks at `stop` in its next turn, which another may not
// give for long; one that stays has to be told, also when it computes alone.
static bool stop_rings(const core1_place_t *p) {
    return running() > 1 || (p->stays && core1_place_running(p));
}

static void set_stop(core1_place_t *p, bool stop) {
    if (p->stop_word)
        *p->stop_word = stop;
    __dmb();                            // told of the stop, it looks there
    p->stop = stop;
}

void core1_place_stop(core1_place_t *p) {
    set_stop(p, true);
    __dmb();                            // it clears `news` and then looks at `stop`
    p->news = true;
    __dmb();
    __sev();
    if (stop_rings(p))
        box_ring();
}

// It has its next line, at a prompt: the stop was for the one before.
void core1_place_stop_clear(core1_place_t *p) {
    set_stop(p, false);
    __dmb();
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
    bool rings = false;
    for (unsigned i = 0; i < CORE1_PLACES; i++) {
        set_stop(&core1_place[i], true);
        __dmb();
        core1_place[i].news = true;
        rings |= stop_rings(&core1_place[i]);
    }
    __dmb();
    if (rings)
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
    const core1_place_kind_t *kind = own[i].job.kind;
    core1_stop_look_t look = {
        .asked = p->stop, .waiting = p->waiting, .waits = p->waits, .now_us = time_us_64(),
        .prompt = kind->at_prompt && kind->at_prompt(own[i].job.of),
        .beats = p->beats + (kind->beats ? kind->beats(own[i].job.of) : 0),
    };
    core1_stop_verdict_t v = core1_stop_judge(&own[i].stopping, &look, p->stop ? kind->patience_s : 0);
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
        if (!core1_place_running(p) || p->state == CORE1_DONE)      // done: only its slot wasn't empty yet
            continue;
        if (own[i].job.kind->cut)
            own[i].job.kind->cut(own[i].job.of, why);
        p->waiting = CORE1_WAIT_NONE;
        __dmb();
        p->state = CORE1_DONE;
    }
    slots_empty();
    leaving = true;
}

void core1_place_fault_text(const core1_place_t *p, const fault_info_t *f, char *why, size_t cap) {
    const core1_place_job_t *job = &own[no(p)].job;
    core1_say_fault(job->name, job->kind->program, f, why, cap);
}

void core1_place_bad_text(const core1_place_t *p, const char *what, char *why, size_t cap) {
    core1_say_bad(own[no(p)].job.name, what, why, cap);
}

void core1_place_cut_text(const core1_place_t *p, char *why, size_t cap) {
    const core1_place_job_t *job = &own[no(p)].job;
    core1_say_cut(job->name, job->kind->stops_by_cut, own[no(p)].rung_for == CORE1_STOP_TOO_LONG, job->kind->patience_s, why, cap);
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
