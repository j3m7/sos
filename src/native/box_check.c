// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The checks of what a native program says: see box_check.h.

#include "native/box_check.h"

// EXC_RETURN of a Secure program on the process stack in thread mode; bit 4 alone may differ: clear when
// the frame holds floating point registers.
#define EXC_PROGRAM  0xfffffffdu
#define EXC_NO_FP    (1u << 4)

bool box_regions(core1_regions_t *t, const box_mem_t *m) {
    *t = (core1_regions_t){0};
    if (m->code.start >= m->code.end || m->data.start >= m->data.end)
        return false;                   // an empty span would add no region without a word
    core1_regions_add(t, m->code, CORE1_MAY_USER | CORE1_MAY_RUN);
    core1_regions_add(t, m->data, CORE1_MAY_USER | CORE1_MAY_WRITE);
    return !t->failed;
}

static bool within(core1_span_t s, uint32_t at, uint32_t len) {
    return at >= s.start && at <= s.end && len <= s.end - at;
}

// In one of the two, not across them: their permissions differ, and no object of a program's does it.
bool box_may(const box_mem_t *m, uint32_t at, uint32_t len, bool write) {
    return !len || within(m->data, at, len) || (!write && within(m->code, at, len));
}

uint32_t box_frame(const box_mem_t *m, uint32_t psp, uint32_t exc_return) {
    if ((exc_return | EXC_NO_FP) != EXC_PROGRAM || psp % 8)
        return 0;
    uint32_t size = exc_return & EXC_NO_FP ? BOX_FRAME_BASIC : BOX_FRAME_FP;
    return within(m->data, psp, size) ? size : 0;
}
