// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See script_run.h.

#include "script/script_run.h"

#include <stdio.h>

#include "hardware/sync.h"

#if SCRIPT_IN_PIECE

#include "core/core1_box_chip.h"
#include "core/runid.h"
#include "script/script_mem.h"

// The places know a script by its script_run_t; the language's kind has one script at a time.
static bool at_prompt(void *of) {
    const script_run_t *r = of;
    return r->kind->at_prompt && r->kind->at_prompt();
}

// Its own count: anything at all may be in it, and only a change says something (core/core1_stoprule.h).
static uint32_t beats(void *of) {
    const script_run_t *r = of;
    const script_told_t *told = script_mem_told(core1_place_memory(r->place));
    return told->own->beats;
}

static void row(void *of, core1_row_t *line) {
    const script_run_t *r = of;
    if (line->state == CORE1_ROW_WAITS && r->place->waiting == CORE1_WAIT_LINE)
        line->state = CORE1_ROW_ASKS;
    line->slow_stack = script_mem_slow_stack(core1_place_memory(r->place));
    r->kind->row(0, line);
}

static void killed(void *of) {
    const script_run_t *r = of;
    r->kind->kill(0);
}

static void was_cut(void *of, const char *why) {
    script_run_t *r = of;
    r->end_noted = true;
    r->kind->cut(why);
}

const char *script_run_refusal(const core1_kind_t *k) {
    (void)k;
    // Code without privilege can go Non-secure: what keeps that from the flash and OTP is read before each start.
    if (!box_chip_ok(NULL))
        return "the chip's settings would let Non-secure code reach flash or OTP";
    return core1_places_refusal(true);
}

bool script_run_stack(void) {
    return core1_places_stack_take();
}

const core1_mem_t *script_run_take(script_run_t *r, const core1_mem_want_t *want) {
    r->place = core1_place_take(want);
    return r->place ? core1_place_memory(r->place) : NULL;
}

void script_run_give(script_run_t *r) {
    core1_place_t *p = r->place;
    *r = (script_run_t){0};
    if (p)
        core1_place_give(p);
    else
        core1_memory_give();            // core 1's stack, if it was taken for this script alone
}

const char *script_run_start(script_run_t *r, const core1_kind_t *k, const char *name, script_told_t *told) {
    core1_place_t *p = r->place;
    const core1_mem_t *mem = core1_place_memory(p);
    core1_user_t *u = (core1_user_t *)(void *)mem->priv;
    if (!core1_user_table(&p->table, mem, (int)k->vars))
        return "its memory can't be protected (a bug)";
    *u = (core1_user_t){
        .entry = k->entry, .tick = k->tick, .mem = mem, .line = k->line, .answered = k->answered, .taken = k->taken,
    };
    core1_user_vars(p, mem, (int)k->vars);
    *(script_told_t **)core1_user_var(p, script_core1_me()) = told;
    r->kind = k;
    r->end_noted = false;
    r->as = (core1_place_kind_t){
        .name = k->name, .entry = core1_user_entry, .patience_s = k->patience_s, .stays = true, .doubles = true,
        .cut = was_cut, .row = row, .kill = killed, .at_prompt = at_prompt, .beats = beats, .beat = k->beat,
    };
    p->arg = u;
    p->frames = (core1_span_t){(uint32_t)(uintptr_t)mem->stack, (uint32_t)(uintptr_t)(mem->stack + mem->stack_len)};
    told->stop = false;
    p->stop_word = &told->stop;
    const char *why = core1_place_start(p, &(core1_place_job_t){.kind = &r->as, .name = name, .id = runid_next(), .of = r});
    if (why)
        r->kind = NULL;
    return why;
}

// How the runner says it ended, unless by its own code, once.
static void note_end(script_run_t *r) {
    r->end_noted = true;                // first: what is logged below may write flash, and come back here
    const core1_user_t *u = r->place->arg;
    core1_user_end_t end = (core1_user_end_t)u->end;
    char why[160];
    if (end == CORE1_USER_FINE)
        return;
    if (end == CORE1_USER_FAULTED)
        core1_place_fault_text(r->place, &u->fault, why, sizeof why);
    else if (end == CORE1_USER_CUT)
        core1_place_cut_text(r->place, why, sizeof why);
    else
        core1_place_bad_text(r->place, core1_user_end_text(end), why, sizeof why);
    r->kind->cut(why);
}

int script_run_state(script_run_t *r) {
    if (!r->kind)
        return CORE1_IDLE;
    int state = r->place->state;
    if (state == CORE1_DONE && core1_place_running(r->place))
        state = CORE1_RUNNING;          // core 1's loop still has the place
    __dmb();                            // over: then the rest it wrote
    if (state == CORE1_DONE && !r->end_noted)
        note_end(r);
    return state;
}

void script_run_stop(script_run_t *r) {
    core1_place_stop(r->place);
}

bool script_run_stopping(const script_run_t *r) {
    return r->kind && r->place->stop;
}

void script_run_stop_clear(script_run_t *r) {
    core1_place_stop_clear(r->place);
}

bool script_run_not_in_line(const script_run_t *r) {
    return r->kind && core1_place_running(r->place) && r->place->waiting != CORE1_WAIT_LINE;
}

bool script_run_owns(const script_run_t *r, const void *p, size_t len) {
    return r->place && core1_mem_owns(core1_place_memory(r->place), p, len);
}

void script_run_news(script_run_t *r) {
    if (r->kind)
        core1_place_news(r->place);
}

size_t script_run_stack_peak(const script_run_t *r, size_t *size) {
    *size = 0;
    if (!r->kind || !((const core1_user_t *)r->place->arg)->painted)
        return 0;                       // it hasn't begun
    const core1_mem_t *mem = core1_place_memory(r->place);
    *size = mem->stack_len;
    return core1_user_stack_peak(mem);
}

#else                                   // the Pico 2 W: core 1's one task

const char *script_run_refusal(const core1_kind_t *k) {
    return core1_kind() ? core1_start(k, NULL) : NULL;      // says whose it is
}

bool script_run_stack(void) {
    return core1_stack_take();
}

const core1_mem_t *script_run_take(script_run_t *r, const core1_mem_want_t *want) {
    (void)r;
    return core1_memory_take(want);
}

void script_run_give(script_run_t *r) {
    r->kind = NULL;
    if (core1_kind())
        core1_end();                    // core 1 is free; the runner parks it later
    else
        core1_memory_give();
}

const char *script_run_start(script_run_t *r, const core1_kind_t *k, const char *name, script_told_t *told) {
    (void)name, (void)told;
    const char *why = core1_start(k, NULL);
    r->kind = why ? NULL : k;
    return why;
}

int script_run_state(script_run_t *r) {
    return r->kind && core1_kind() == r->kind ? core1_task.state : CORE1_IDLE;
}

void script_run_stop(script_run_t *r) {
    (void)r;
    core1_stop();
}

bool script_run_stopping(const script_run_t *r) {
    (void)r;
    return core1_stop_asked();
}

void script_run_stop_clear(script_run_t *r) {
    (void)r;
    core1_stop_clear();
}

bool script_run_not_in_line(const script_run_t *r) {
    (void)r;
    return false;
}

bool script_run_owns(const script_run_t *r, const void *p, size_t len) {
    (void)r;
    return core1_owns(p, len);
}

void script_run_news(script_run_t *r) {
    (void)r;
    __sev();
}

size_t script_run_stack_peak(const script_run_t *r, size_t *size) {
    (void)r;
    *size = 0;
    return 0;
}

#endif
