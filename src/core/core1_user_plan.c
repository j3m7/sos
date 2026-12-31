// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The MPU table of a task that runs without privilege: see core1_user.h. Pure, tested on the host.

#include "core/core1_user.h"

static bool overlap(core1_span_t a, core1_span_t b) {
    return a.start < a.end && b.start < b.end && a.start < b.end && b.start < a.end;
}

// A list of what is allowed: an address in no region faults. Nothing is both writable and executable.
bool core1_user_plan(core1_regions_t *t, const core1_user_mem_t *m) {
    *t = (core1_regions_t){0};
    // Each of these must be there: without one the task can't run, and a table with fewer regions
    // would only fault later. The arena may be missing, the code in RAM, what core 0 tells it, and the statics it writes if it says so.
    const core1_span_t *must[] = {&m->image, &m->reads, &m->stack, &m->block};
    for (unsigned i = 0; i < sizeof must / sizeof *must; i++)
        if (must[i]->start >= must[i]->end)
            return false;
    if (m->no_statics != (m->statics.start >= m->statics.end))
        return false;
    core1_regions_add(t, m->image, CORE1_MAY_USER | CORE1_MAY_RUN);
    core1_regions_add(t, m->code, CORE1_MAY_USER | CORE1_MAY_RUN);
    core1_regions_add(t, m->reads, CORE1_MAY_USER);
    core1_regions_add(t, m->told, CORE1_MAY_USER);
    core1_regions_add(t, m->statics, CORE1_MAY_USER | CORE1_MAY_WRITE);
    core1_regions_add(t, m->stack, CORE1_MAY_USER | CORE1_MAY_WRITE);
    core1_regions_add(t, m->block, CORE1_MAY_USER | CORE1_MAY_WRITE);
    core1_regions_add(t, m->arena, CORE1_MAY_USER | CORE1_MAY_WRITE);
    for (unsigned i = 0; i < t->n; i++)
        if (overlap(t->at[i], m->priv) || overlap(t->at[i], m->stack_priv) || overlap(t->at[i], m->mem_priv))
            t->failed = true;
    return !t->failed;
}

uint32_t core1_user_tick_at(core1_span_t stack, uint32_t psp, uint32_t exc_return) {
    // The interrupted frame is read and put back by privileged code: only in the task's stack part.
    if (!box_frame(stack, psp, exc_return))
        return 0;
    return psp - stack.start >= BOX_FRAME_BASIC ? psp - BOX_FRAME_BASIC : 0;
}
