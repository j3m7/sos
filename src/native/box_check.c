// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The checks of what a native program says: see box_check.h.

#include "native/box_check.h"

bool box_regions(core1_regions_t *t, const box_mem_t *m, core1_span_t routine) {
    *t = (core1_regions_t){0};
    if (m->code.start >= m->code.end || m->data.start >= m->data.end)
        return false;                   // an empty span would add no region without a word
    core1_regions_add(t, m->code, CORE1_MAY_USER | CORE1_MAY_RUN);
    if (m->gap.start < m->gap.end) {
        if (m->gap.start < m->data.start || m->gap.end > m->data.end)
            return false;
        core1_regions_add(t, (core1_span_t){ m->data.start, m->gap.start }, CORE1_MAY_USER | CORE1_MAY_WRITE);
        core1_regions_add(t, (core1_span_t){ m->gap.end, m->data.end }, CORE1_MAY_USER | CORE1_MAY_WRITE);
    } else {
        core1_regions_add(t, m->data, CORE1_MAY_USER | CORE1_MAY_WRITE);
    }
    core1_regions_add(t, routine, CORE1_MAY_USER | CORE1_MAY_RUN);
    for (unsigned i = 0; i < BOX_LIBS; i++)
        core1_regions_add(t, m->lib[i], CORE1_MAY_USER | CORE1_MAY_RUN);
    return !t->failed;
}

bool box_regions_loading(core1_regions_t *t, const box_mem_t *m) {
    *t = (core1_regions_t){0};
    if (m->data.start >= m->data.end)
        return false;
    core1_regions_add(t, m->data, CORE1_MAY_USER | CORE1_MAY_WRITE);
    return !t->failed;
}

static bool within(core1_span_t s, uint32_t at, uint32_t len) {
    return at >= s.start && at <= s.end && len <= s.end - at;
}

// In one of them, not across two: their permissions differ, and no object of a program's does it.
bool box_may(const box_mem_t *m, uint32_t at, uint32_t len, bool write) {
    if (!len)
        return true;
    if (within(m->data, at, len))
        return m->gap.start >= m->gap.end || at >= m->gap.end || at + len <= m->gap.start;
    bool there = within(m->code, at, len);
    for (unsigned i = 0; i < BOX_LIBS; i++)
        there = there || within(m->lib[i], at, len);
    return !write && there;
}
