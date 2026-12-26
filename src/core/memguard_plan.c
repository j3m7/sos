// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The table of memguard.h, from the places to the regions. No hardware here.

#include "core/memguard.h"

bool memguard_plan(core1_regions_t *t, const memguard_places_t *p) {
    uint32_t image_end = (p->image_end + CORE1_REGION_STEP - 1) & ~(CORE1_REGION_STEP - 1);
    *t = (core1_regions_t){0};
    core1_regions_add(t, (core1_span_t){p->image_start, image_end}, CORE1_MAY_RUN);
    // The rest of the flash, PSRAM, the uncached windows and the cache's maintenance window.
    core1_regions_add(t, (core1_span_t){image_end, p->ram_start}, CORE1_MAY_WRITE);
    core1_regions_add(t, (core1_span_t){p->vectors_start, p->vectors_end}, 0);
    core1_regions_add(t, (core1_span_t){p->vectors_end, p->code_start}, CORE1_MAY_WRITE);
    core1_regions_add(t, (core1_span_t){p->code_start, p->code_end}, CORE1_MAY_RUN);
    core1_regions_add(t, (core1_span_t){p->code_end, p->ram_end}, CORE1_MAY_WRITE);
    return !t->failed && p->vectors_start == p->ram_start;      // no gap: the default map lets it run
}
