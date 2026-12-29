// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Main-loop time per section (core/polltime.h). Pure C.
#include "core/polltime.h"

#include <string.h>

polltime_t sos_polltime;

void polltime_reset(polltime_t *p, uint64_t now_us) {
    for (unsigned i = 0; i < p->count; i++) {
        const char *name = p->sec[i].name;
        memset(&p->sec[i], 0, sizeof(p->sec[i]));
        p->sec[i].name = name;
    }
    for (unsigned i = 0; i < p->calls; i++)
        p->call[i] = (polltime_call_t){.name = p->call[i].name};
    p->since_us = now_us;
    p->passes = 0;
    p->work_us = 0;
    p->max_pass_us = 0;
    memset(p->worst_us, 0, sizeof(p->worst_us));
    p->worst_at_us = 0;
    memset(&p->card, 0, sizeof(p->card));
    memset(&p->worst_card, 0, sizeof(p->worst_card));
    memset(&p->pass_card, 0, sizeof(p->pass_card));
    p->sleeps = 0;
    p->sleep_us = 0;
    p->sleep_max_us = 0;
    // A pass in progress goes on, but its sections from before the reset aren't counted.
    memset(p->pass_us, 0, sizeof(p->pass_us));
    p->marked = 0;
    if (p->in_pass && p->cur >= 0)
        p->marked = 1u << p->cur;
    p->pass_begin_us = now_us;
    if (p->in_pass)
        p->mark_us = now_us;
    // Between passes there is no sleep to finish measuring. In a pass (the shell's reset, the
    // usual case) the pass's end sets it again, and the sleep after it counts.
    p->prev_end_us = 0;
}

// The section called `name`: the loop names the same literals each pass, so a pointer match is
// the usual case. Past POLLTIME_SECTIONS names, the last slot takes the rest as "other".
static int section(polltime_t *p, const char *name) {
    for (unsigned i = 0; i < p->count; i++)
        if (p->sec[i].name == name)
            return (int)i;
    for (unsigned i = 0; i < p->count; i++)
        if (strcmp(p->sec[i].name, name) == 0)
            return (int)i;
    if (p->count < POLLTIME_SECTIONS - 1) {
        p->sec[p->count].name = name;
        return (int)p->count++;
    }
    if (p->count == POLLTIME_SECTIONS - 1)
        p->sec[p->count++].name = "other";
    return POLLTIME_SECTIONS - 1;
}

static uint32_t clamp32(uint64_t v) { return v > UINT32_MAX ? UINT32_MAX : (uint32_t)v; }

// The running section ends at `now_us`: its time goes to this pass's row.
static void close_section(polltime_t *p, uint64_t now_us) {
    if (p->cur < 0)
        return;
    uint64_t d = now_us > p->mark_us ? now_us - p->mark_us : 0;
    uint64_t sum = (uint64_t)p->pass_us[p->cur] + d;
    p->pass_us[p->cur] = clamp32(sum);
    p->cur = -1;
}

void polltime_pass_begin(polltime_t *p, uint64_t now_us) {
    if (p->prev_end_us && now_us >= p->prev_end_us) {
        uint32_t s = clamp32(now_us - p->prev_end_us);
        p->sleeps++;
        p->sleep_us += s;
        if (s > p->sleep_max_us)
            p->sleep_max_us = s;
    }
    memset(p->pass_us, 0, sizeof(p->pass_us));
    memset(&p->pass_card, 0, sizeof(p->pass_card));
    p->marked = 0;
    p->in_pass = true;
    p->cur = -1;
    p->pass_begin_us = now_us;
    p->mark_us = now_us;
}

void polltime_mark(polltime_t *p, const char *name, uint64_t now_us) {
    if (!p->in_pass)
        return;
    close_section(p, now_us);
    p->cur = section(p, name);
    p->marked |= 1u << p->cur;
    p->mark_us = now_us;
}

static void card_add(polltime_card_t *c, uint32_t us) {
    c->calls++;
    c->total_us += us;
    if (us > c->max_us)
        c->max_us = us;
}

void polltime_card(polltime_t *p, uint64_t us) {
    if (!p->in_pass)
        return;
    card_add(&p->card, clamp32(us));
    card_add(&p->pass_card, clamp32(us));
}

void polltime_call(polltime_t *p, const char *name, uint64_t us, bool answered) {
    unsigned i = 0;
    while (i < p->calls && strcmp(p->call[i].name, name) != 0)
        i++;
    if (i == p->calls) {
        if (i < POLLTIME_CALLS)
            p->call[p->calls++].name = i < POLLTIME_CALLS - 1 ? name : "other";
        else
            i = POLLTIME_CALLS - 1;
    }
    polltime_call_t *c = &p->call[i];
    uint32_t d = clamp32(us);
    c->looks++;
    c->answered += answered;
    c->slow += d >= POLLTIME_SLOW_US;
    c->total_us += d;
    if (d > c->max_us)
        c->max_us = d;
}

void polltime_pass_end(polltime_t *p, uint64_t now_us) {
    if (!p->in_pass)
        return;
    close_section(p, now_us);
    p->in_pass = false;
    uint32_t pass = clamp32(now_us > p->pass_begin_us ? now_us - p->pass_begin_us : 0);
    p->passes++;
    p->work_us += pass;
    for (unsigned i = 0; i < p->count; i++) {
        if (!(p->marked & (1u << i)))
            continue;
        uint32_t d = p->pass_us[i];
        polltime_section_t *s = &p->sec[i];
        s->runs++;                      // even when it took under a microsecond
        s->total_us += d;
        if (d > s->max_us)
            s->max_us = d;
        if (d >= POLLTIME_SLOW_US)
            s->slow++;
    }
    if (pass > p->max_pass_us) {
        p->max_pass_us = pass;
        memcpy(p->worst_us, p->pass_us, sizeof(p->worst_us));
        p->worst_at_us = now_us;
        p->worst_card = p->pass_card;
    }
    p->prev_end_us = now_us;
}
