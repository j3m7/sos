// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Core 1's MPU regions: see core1_regions.h.

#include "core/core1_regions.h"

#define WINDOWS_MAX 4

#define RBAR_XN      1u                 // no execute
#define RBAR_AP_USER (1u << 1)          // unprivileged code too
#define RBAR_AP_RO   (1u << 2)
#define RLAR_EN      1u

static bool sound(core1_span_t s) {
    return s.start < s.end && !(s.start % CORE1_REGION_STEP) && !(s.end % CORE1_REGION_STEP);
}

static bool overlap(core1_span_t a, core1_span_t b) {
    return a.start < b.end && b.start < a.end;
}

void core1_regions_add(core1_regions_t *t, core1_span_t span, unsigned may) {
    if (span.start == span.end)
        return;
    if (!sound(span) || t->n == CORE1_REGIONS_MAX) {
        t->failed = true;
        return;
    }
    for (unsigned i = 0; i < t->n; i++)
        if (overlap(t->at[i], span)) {
            t->failed = true;
            return;
        }
    t->at[t->n] = span;
    t->may[t->n++] = (uint8_t)may;
}

void core1_regions_except(core1_regions_t *t, core1_span_t space, unsigned may,
                          const core1_span_t *windows, unsigned n) {
    if (n > WINDOWS_MAX) {
        t->failed = true;
        return;
    }
    // Lowest first; one that is wrong, outside the space or into the one before it fails the table.
    uint32_t from = space.start;
    unsigned used = 0;
    for (unsigned k = 0; k < n; k++) {
        unsigned next = n;
        for (unsigned i = 0; i < n; i++)
            if (!(used & 1u << i) && (next == n || windows[i].start < windows[next].start))
                next = i;
        used |= 1u << next;
        core1_span_t w = windows[next];
        if (!sound(w) || w.start < from || w.end > space.end) {
            t->failed = true;
            return;
        }
        core1_regions_add(t, (core1_span_t){from, w.start}, may);
        from = w.end;
    }
    core1_regions_add(t, (core1_span_t){from, space.end}, may);
}

uint32_t core1_region_rbar(const core1_regions_t *t, unsigned i) {
    unsigned may = t->may[i];
    return t->at[i].start | (may & CORE1_MAY_WRITE ? 0 : RBAR_AP_RO) |
           (may & CORE1_MAY_USER ? RBAR_AP_USER : 0) | (may & CORE1_MAY_RUN ? 0 : RBAR_XN);
}

uint32_t core1_region_rlar(const core1_regions_t *t, unsigned i) {
    return (t->at[i].end - CORE1_REGION_STEP) | RLAR_EN;
}
