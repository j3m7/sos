// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// CPU load accounting: see load.h.
#include "core/load.h"
#include <string.h>

load_t sos_load;

// Per-second weights, Q16: 1 - e^(-1/60), 1 - e^(-1/300), 1 - e^(-1/900).
static const uint32_t alpha_q16[LOAD_AVERAGES] = {1083, 218, 73};

#define Q16_ONE 65536u
#define SECOND_US 1000000u
#define MINUTE_US 60000000u

void load_init(load_t *l, uint64_t now_us) {
    memset(l, 0, sizeof(*l));
    l->second_start_us = l->minute_start_us = l->prev_end_us = now_us;
}

static void ema_step(uint32_t *avg, uint32_t frac_q16) {
    for (unsigned i = 0; i < LOAD_AVERAGES; i++) {
        int64_t d = (int64_t)frac_q16 - (int64_t)avg[i];
        avg[i] = (uint32_t)((int64_t)avg[i] + ((d * (int64_t)alpha_q16[i]) >> 16));
    }
}

// Fold the time since second_start into the averages: once per whole second elapsed, with this
// span's fractions (a pass longer than a second counts for each second it covered).
static void fold_seconds(load_t *l, uint64_t now_us) {
    uint64_t span = now_us - l->second_start_us;
    if (span < SECOND_US)
        return;
    uint64_t busy = l->busy_us < span ? l->busy_us : span;
    uint64_t c1 = l->core1_us < span ? l->core1_us : span;
    uint32_t f0 = (uint32_t)((busy * Q16_ONE) / span);
    uint32_t f1 = (uint32_t)((c1 * Q16_ONE) / span);
    for (uint64_t s = span; s >= SECOND_US; s -= SECOND_US) {
        ema_step(l->core0, f0);
        ema_step(l->core1, f1);
        l->seconds++;
    }
    l->second_start_us = now_us;
    l->busy_us = l->core1_us = 0;
}

static void roll_minute(load_t *l, uint64_t now_us) {
    if (now_us - l->minute_start_us < MINUTE_US)
        return;
    l->last = l->cur;
    memset(&l->cur, 0, sizeof(l->cur));
    l->minute_start_us = now_us;
}

void load_pass_begin(load_t *l, uint64_t now_us) {
    l->pass_begin_us = now_us;
    l->in_pass = true;
}

void load_pass_end(load_t *l, uint64_t now_us, bool core1_busy) {
    if (l->in_pass && now_us >= l->pass_begin_us) {
        uint64_t work = now_us - l->pass_begin_us;
        l->busy_us += work;
        l->cur.passes++;
        l->cur.work_us += work;
        if (work > l->cur.max_us)
            l->cur.max_us = work > UINT32_MAX ? UINT32_MAX : (uint32_t)work;
    }
    l->in_pass = false;
    if (core1_busy && now_us > l->prev_end_us)
        l->core1_us += now_us - l->prev_end_us;
    l->prev_end_us = now_us;
    fold_seconds(l, now_us);
    roll_minute(l, now_us);
}

void load_core1_add(load_t *l, uint32_t us) {
    l->core1_us += us;
}

void load_pass_peer(load_t *l) {
    l->cur.peer_passes++;
}

unsigned load_percent(uint32_t q16) {
    return (unsigned)(((uint64_t)q16 * 100u + Q16_ONE / 2) / Q16_ONE);
}

uint32_t load_minute_avg_us(const load_minute_t *m) {
    return m->passes ? (uint32_t)(m->work_us / m->passes) : 0;
}
