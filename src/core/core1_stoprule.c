// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// When a task that ignores a stop is cut off: see core1_stoprule.h.

#include "core/core1_stoprule.h"

#include "core/core1.h"

core1_stop_verdict_t core1_stop_judge(core1_stop_t *s, const core1_stop_look_t *seen,
                                      unsigned patience_s) {
    core1_stop_look_t was = s->last, now = *seen;
    now.waiting = core1_wait_seen(now.waiting, now.prompt);
    const core1_stop_look_t *look = &now;
    s->last = now;
    if (!look->asked || !was.asked || look->waiting == CORE1_WAIT_LINE) {
        s->still_us = s->total_us = 0;
        return CORE1_STOP_GOES_ON;
    }
    uint64_t us = look->now_us - was.now_us;
    if (us > CORE1_STOP_LOOK_US)
        us = CORE1_STOP_LOOK_US;
    s->total_us += us;
    bool same_wait = look->waiting != CORE1_WAIT_NONE && look->waiting == was.waiting &&
                     look->waits == was.waits;
    if (look->beats != was.beats)
        s->still_us = 0;
    else if (!same_wait)
        s->still_us += us;
    if (s->still_us >= patience_s * 1000000ull)
        return CORE1_STOP_IGNORED;
    return s->total_us >= CORE1_STOP_TOTAL_S * 1000000ull ? CORE1_STOP_TOO_LONG : CORE1_STOP_GOES_ON;
}

bool core1_ring_late(core1_ring_t *r, uint64_t now_us) {
    if (r->last_us) {
        uint64_t us = now_us - r->last_us;
        r->waited_us += us > CORE1_RING_LOOK_US ? CORE1_RING_LOOK_US : (uint32_t)us;
    }
    r->last_us = now_us;
    return r->waited_us >= CORE1_RING_US;
}
