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

static core1_held_t shared[CORE1_PLACES];
static core1_place_t *brought;          // the list of those that services brought along

// At the start of such a one's memory. Core 1 writes the record and the stack, with privilege.
typedef struct {
    _Alignas(CORE1_MEM_ALIGN) core1_place_t place;
    core1_held_t held;
    _Alignas(CORE1_MEM_ALIGN) uint8_t stack[CORE1_PLACE_STACK];
} bring_t;

static bool leaving;                    // the task is to end: nothing starts in it any more

// All of them, the shared ones first: from NULL to NULL. (`held` of a shared one that never had anything isn't set yet.)
static core1_place_t *after(core1_place_t *p) {
    if (!p || (p >= core1_place && p < core1_place + CORE1_PLACES)) {
        p = p ? p + 1 : core1_place;
        if (p == core1_place + CORE1_PLACES)
            return brought;
        p->held = &shared[p - core1_place];
        return p;
    }
    return p->held->next;
}
#define EACH_P core1_place_t *p = after(NULL); p; p = after(p)

// Until its slot is empty core 1's loop still has the place, though it says DONE already. Only then is there anything to look
// for: core 0's loop asks for each place, many times a round.
bool core1_place_running(const core1_place_t *p) {
    int st = p->state;
    return st == CORE1_START || st == CORE1_RUNNING || (st == CORE1_DONE && !core1_place_out(p));
}

static unsigned running(void) {
    unsigned n = 0;
    for (EACH_P)
        n += core1_place_running(p);
    return n;
}

bool core1_places_running(void) {
    return running() != 0;
}

bool core1_places_stopping(void) {
    for (EACH_P)
        if (core1_place_running(p) && !p->stop)
            return false;
    return running() != 0;
}

// --- the kind -------------------------------------------------------------------------------------------

// The i-th that was started and isn't given back.
static core1_place_t *held(unsigned i) {
    for (EACH_P)
        if (p->state != CORE1_IDLE && !i--)
            return p;
    return NULL;
}

const char *core1_places_name(void) {
    const core1_place_t *p = held(0);
    return p ? p->held->job.kind->name : "a program";
}

static const char *places_detail(void) {
    const core1_place_t *p = held(0);
    return !p ? "a program" : held(1) ? "several programs" : p->held->job.name;
}

static bool places_row(unsigned i, core1_row_t *r) {
    const core1_place_t *p = held(i);
    if (!p)
        return false;
    const core1_place_job_t *job = &p->held->job;
    r->id = job->id;
    r->state = !core1_place_running(p) ? CORE1_ROW_ENDS
               : p->stop               ? CORE1_ROW_STOPPING
               : p->waiting != CORE1_WAIT_NONE ? CORE1_ROW_WAITS : CORE1_ROW_RUNS;
    r->age_s = core1_place_seconds(p);
    r->cpu_us = core1_place_used(p);
    r->looks = job->kind->look != NULL;
    job->kind->row(job->of, r);
    return true;
}

static void places_look(unsigned i) {
    const core1_place_t *p = held(i);
    if (p && p->held->job.kind->look)
        p->held->job.kind->look(p->held->job.of);
}

static const char *places_kill(uint32_t id) {
    core1_place_t *p;
    for (unsigned i = 0; (p = held(i)) != NULL; i++) {
        const core1_place_job_t *job = &p->held->job;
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
    if (!p || held(1) || !p->held->job.kind->beats || !core1_place_running(p))
        return false;
    const core1_place_job_t *job = &p->held->job;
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
    const core1_mem_t *m = &shared[i].mem;
    const bool script = shared[i].job.kind->stays;
    part->id = shared[i].job.id;
    if (!script && n < 4) {             // a program: its code is at the start of the arena, and its block and what lies aside are the runner's
        static const char *const names[] = {"code", "data", "private", "aside"};
        core1_span_t data = core1_place[i].frames;
        part->name = names[n];
        part->at = n == 0 ? (core1_span_t){(uint32_t)(uintptr_t)m->arena, data.start} : n == 1 ? data
                 : n == 2 ? span(m->block, m->block_len) : span(m->aside, m->aside_len);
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
    .detail = places_detail, .tick = core1_tick_nothing, .row = places_row, .look = places_look, .kill = places_kill,
    .at_prompt = places_at_prompt,
};

bool core1_places_on(void) {
    return core1_kind() == &places_kind;
}

// --- a program's memory and its start -------------------------------------------------------------------

bool core1_places_ending(void) {
    for (unsigned i = 0; i < CORE1_PLACES; i++)
        if (shared[i].mem.block && core1_place[i].stop)
            return true;
    return false;
}

static const char *task_refuses(void) {
    if (!core1_kind())
        return NULL;
    if (!core1_places_on())
        return core1_ready(&places_kind);       // says whose it is
    if (leaving || core1_stop_asked())
        return "core 1 is still stopping what ran there: try again";
    return NULL;
}

const char *core1_places_refusal(bool script) {
    const char *no = task_refuses();
    if (no)
        return no;
    for (unsigned i = 0; i < CORE1_PLACES; i++)
        if (!shared[i].mem.block)
            return NULL;
    return core1_places_ending() ? "core 1 is still stopping a program: try again in a second"
         : script              ? "core 1 has no place for another script ('ps')"
                               : "core 1 has no place for another program ('ps')";
}

// What the heap's last user left. (A stack and an arena are core 1's to clear.)
static bool take_clear(const core1_mem_want_t *want, core1_mem_t *m) {
    if (!core1_mem_take(want, m))
        return false;
    memset(m->block, 0, m->block_len);
    if (m->told)
        memset(m->told, 0, m->told_len);
    if (m->priv)
        memset(m->priv, 0, m->priv_len);
    if (m->aside)
        memset(m->aside, 0, m->aside_len);
    return true;
}

static bool can_take(void) {
    if (core1_kind() && (!core1_places_on() || leaving || core1_stop_asked()))
        return false;
    return core1_places_stack_take();   // first: what is asked of the heap then is what is left beside it
}

core1_place_t *core1_place_take(const core1_mem_want_t *want) {
    if (!can_take())
        return NULL;
    for (unsigned i = 0; i < CORE1_PLACES; i++) {
        if (shared[i].mem.block)
            continue;
        if (!take_clear(want, &shared[i].mem))
            break;
        core1_place[i].held = &shared[i];
        core1_place[i].kept = core1_place[i].doubles_kept = NULL;   // the last one's
        return &core1_place[i];
    }
    core1_memory_give();                // the stack, if it was taken for this one
    return NULL;
}

const core1_mem_t *core1_place_memory(const core1_place_t *p) {
    return &p->held->mem;
}

void core1_place_beside(core1_place_t *p, void (*give)(void *of), void *of) {
    p->held->beside = give;
    p->held->beside_of = of;
}

// --- a place that is brought along ------------------------------------------------------------------------

static unsigned brought_n(void) {
    unsigned n = 0;
    for (const core1_place_t *p = brought; p; p = p->held->next)
        n++;
    return n;
}

const char *core1_place_bring_refusal(void) {
    const char *no = task_refuses();
    return no ? no : brought_n() < CORE1_BROUGHT ? NULL : "core 1 has no turn for another service ('ps')";
}

static core1_mem_want_t with_place(const core1_mem_want_t *want) {
    core1_mem_want_t w = *want;
    w.priv += sizeof(bring_t);
    return w;
}

size_t core1_place_bring_sram(const core1_mem_want_t *want) {
    core1_mem_want_t w = with_place(want);
    return core1_mem_heap(&w) + (core1_places_has_stack() ? 0 : core1_mem_piece(CORE1_PLACES_STACK));
}

core1_place_t *core1_place_bring(const core1_mem_want_t *want) {
    if (brought_n() >= CORE1_BROUGHT || !can_take())
        return NULL;
    core1_mem_want_t w = with_place(want);
    core1_mem_t m;
    if (!take_clear(&w, &m)) {
        core1_memory_give();
        return NULL;
    }
    bring_t *b = (bring_t *)(void *)m.priv;        // take_clear() left zeros: no state of the double coprocessor, which it may only name for a kind that has it
    b->held = (core1_held_t){.mem = m, .brought = true, .next = brought};
    b->place.held = &b->held;
    b->place.stack = (uint32_t)(uintptr_t)b->stack;
    b->place.state = CORE1_IDLE;
    brought = &b->place;
    return brought;
}

void *core1_place_priv(const core1_place_t *p) {
    return p->held->mem.priv + sizeof(bring_t);
}

// Only while core 1's loop doesn't run.
static void slots_empty(void) {
    for (unsigned i = 0; i < CORE1_SLOTS; i++)
        core1_slot[i] = NULL;
}

const char *core1_place_start(core1_place_t *p, const core1_place_job_t *job) {
    core1_held_t *h = p->held;
    if (core1_kind() && (!core1_places_on() || leaving || core1_stop_asked()))
        return "core 1 is still stopping what ran there: try again";    // asked since it was taken
    if (job->kind->doubles != (p->doubles_kept != NULL))    // open without it, it would read another one's numbers
        return "it has no room for the double coprocessor's state (a bug)";
    p->entry = job->kind->entry;
    p->stays = job->kind->stays;
    p->doubles = job->kind->doubles;
    p->stop = p->mark = p->news = false;    // the bell itself is never taken back: a ring too many does no harm
    h->job = *job;
    h->stopping = (core1_stop_t){0};
    h->ring = (core1_ring_t){0};
    h->started_us = time_us_64();
    p->line = meter_core1_line();
    if (!h->brought)
        p->stack = core1_user_stack_low() + (uint32_t)(p - core1_place) * CORE1_PLACE_STACK;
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
        if (shared[i].mem.block)
            return false;
    return !brought;
}

static void free_brought(core1_place_t *p) {
    core1_place_t **at = &brought;
    while (*at != p)
        at = &(*at)->held->next;
    *at = p->held->next;
    core1_held_t held = *p->held;       // the record is in that memory
    core1_mem_give(&held.mem);
    if (held.beside)
        held.beside(held.beside_of);
}

void core1_place_give(core1_place_t *p) {
    if (core1_place_running(p)) {       // its memory would stay taken until a restart
        log_msg(SOS_LOG_KERN | SOS_LOG_ERR, "core 1: %.32s was given back while it runs (a bug)", p->held->job.name);
        return;
    }
    p->stop_word = NULL;                // it is in that memory
    if (p->held->brought) {
        free_brought(p);
    } else {
        core1_mem_give(&p->held->mem);
        p->state = CORE1_IDLE;
        void (*beside)(void *of) = p->held->beside;
        p->held->beside = NULL;         // for the next one
        if (beside)
            beside(p->held->beside_of);
    }
    if (!all_given())
        return;
    if (core1_kind())
        end_task();
    else
        core1_memory_give();            // it never started: core 1's stack may go back too
}

uint32_t core1_place_seconds(const core1_place_t *p) {
    return p->state != CORE1_IDLE ? (uint32_t)((time_us_64() - p->held->started_us) / 1000000) : 0;
}

// --- a program's stop ------------------------------------------------------------------------------------

// Whether one that is asked to stop needs the ring: one that waits looks at `stop` in its next turn, which another may not
// give for long; one that stays has to be told, also when it computes alone.
static bool stop_rings(const core1_place_t *p) {
    return running() > 1 || p->mark || (p->stays && core1_place_running(p));
}

static void set_stop(core1_place_t *p, bool stop) {
    if (p->stop_word)
        *p->stop_word = stop;
    __dmb();                            // told of the stop, it looks there
    p->stop = stop;
    if (stop && p->state != CORE1_IDLE && p->held->job.kind->leaves)
        p->mark = true;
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

// The stop comes with it, so that the stop rule sees to one that core 1 doesn't let go of.
void core1_place_end(core1_place_t *p) {
    p->held->ending = true;
    if (core1_place_running(p)) {
        p->mark = true;
        core1_place_stop(p);
        uint64_t until = time_us_64() + LEAVE_US;
        while (core1_place_running(p) && time_us_64() < until)
            __dmb();
    }
    if (!core1_place_running(p))
        core1_place_give(p);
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
    for (EACH_P) {
        set_stop(p, true);
        __dmb();
        p->news = true;
        rings |= stop_rings(p);
    }
    __dmb();
    if (rings)
        box_ring();
}

// The stop rule for one. True: core 1 doesn't do as it was rung for, and only a reset helps.
static bool stop_poll(core1_place_t *p) {
    core1_held_t *h = p->held;
    if (h->ring.last_us) {          // core 1 is about to leave its program
        if (!core1_ring_late(&h->ring, time_us_64())) {
            loop_due(time_us_64() + CORE1_RING_LOOK_US);
            return false;
        }
        __dmb();
        return core1_place_running(p);
    }
    const core1_place_kind_t *kind = h->job.kind;
    core1_stop_look_t look = {
        .asked = p->stop, .waiting = p->waiting, .waits = p->waits, .now_us = time_us_64(),
        .prompt = kind->at_prompt && kind->at_prompt(p->held->job.of),
        .beats = p->beats + (kind->beats ? kind->beats(p->held->job.of) : 0),
    };
    core1_stop_verdict_t v = core1_stop_judge(&h->stopping, &look, p->stop ? kind->patience_s : 0);
    if (v == CORE1_STOP_GOES_ON)
        return false;
    h->rung_for = v;
    core1_ring_late(&h->ring, time_us_64());
    p->mark = true;
    box_ring();
    loop_due(time_us_64() + CORE1_RING_LOOK_US);
    return false;
}

const char *core1_places_poll(void) {
    for (core1_place_t *p = after(NULL), *next; p; p = next) {
        next = after(p);
        if (core1_place_running(p) && !p->held->ending && p->held->job.kind->watch)
            p->held->job.kind->watch(p->held->job.of);
        if (p->held->ending && !core1_place_running(p))
            core1_place_give(p);        // with the last one the task ends too
        else if (core1_place_running(p) && stop_poll(p))
            return p->held->job.name;
    }
    if (!core1_kind())
        return NULL;
    if (core1_stop_asked() && !leaving && !core1_places_running()) {
        leaving = true;
        core1_places_leave(true);
    }
    if (core1_task.state == CORE1_DONE && all_given())
        core1_end();
    return NULL;
}

void core1_places_cut(const char *why) {
    for (EACH_P) {
        if (!core1_place_running(p) || p->state == CORE1_DONE)      // done: only its slot wasn't empty yet
            continue;
        if (p->held->job.kind->cut)
            p->held->job.kind->cut(p->held->job.of, why);
        p->waiting = CORE1_WAIT_NONE;
        __dmb();
        p->state = CORE1_DONE;
    }
    slots_empty();
    leaving = true;
}

void core1_place_fault_text(const core1_place_t *p, const fault_info_t *f, char *why, size_t cap) {
    const core1_place_job_t *job = &p->held->job;
    core1_say_fault(job->name, job->kind->program, f, why, cap);
}

void core1_place_bad_text(const core1_place_t *p, const char *what, char *why, size_t cap) {
    core1_say_bad(p->held->job.name, what, why, cap);
}

void core1_place_cut_text(const core1_place_t *p, char *why, size_t cap) {
    const core1_place_job_t *job = &p->held->job;
    core1_say_cut(job->name, job->kind->stops_by_cut, p->held->rung_for == CORE1_STOP_TOO_LONG, job->kind->patience_s, why, cap);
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
