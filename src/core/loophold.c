// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Which part of the main loop holds it: see loophold.h.
#include "core/loophold.h"

#include <stdio.h>

loophold_t sos_loophold;

_Static_assert(LOOP_PARTS <= 64, "a bit a part in `told`");

const char *loophold_name(unsigned part) {
    static const char *const names[] = {
#define LOOPHOLD_NAME(id, name) [LOOP_##id] = (name),
        LOOPHOLD_PARTS(LOOPHOLD_NAME)
#undef LOOPHOLD_NAME
    };
    return part < LOOP_PARTS ? names[part] : "?";
}

void loophold_begin(loophold_t *h, uint32_t now_us) {
    h->part = h->most_part = LOOP_START;
    h->expected = h->fault = false;
    h->since_us = now_us;
    h->most_us = h->held_us = 0;
    h->part_card = h->card = (loophold_card_t){0};
}

// Runs some thirty times a pass: a few additions and compares, no more.
void loophold_mark(loophold_t *h, loop_part_t part, uint32_t now_us) {
    uint32_t took = now_us - h->since_us;
    if (!h->expected || h->fault) {
        h->held_us += took;
        if (took > h->most_us) {
            h->most_us = took;
            h->most_part = h->part;
        }
        if (h->part_card.calls) {
            h->card.calls += h->part_card.calls;
            h->card.us += h->part_card.us;
            if (h->part_card.max_us > h->card.max_us)
                h->card.max_us = h->part_card.max_us;
        }
    }
    h->part_card = (loophold_card_t){0};
    h->expected = h->fault = false;
    h->part = (uint8_t)part;
    h->since_us = now_us;
}

void loophold_expected(loophold_t *h) {
    h->expected = true;
}

void loophold_fault(loophold_t *h) {
    h->fault = true;
}

void loophold_card(loophold_t *h, uint32_t us) {
    h->part_card.calls++;
    h->part_card.us += us;
    if (us > h->part_card.max_us)
        h->part_card.max_us = us;
}

bool loophold_end(loophold_t *h, uint32_t now_us) {
    loophold_mark(h, LOOP_SLEEP, now_us);
    return h->held_us > LOOPHOLD_US;
}

bool loophold_line(loophold_t *h, uint32_t now_min, char line[LOOPHOLD_LINE]) {
    unsigned p = h->most_part < LOOP_PARTS ? h->most_part : LOOP_START;
    h->last_part = (uint8_t)p;
    h->last_ms = h->held_us / 1000;
    h->last_min = now_min;
    h->count++;
    if ((h->told >> p & 1) && (uint16_t)(now_min - h->told_min[p]) < LOOPHOLD_QUIET_MIN) {
        if (h->untold[p] < UINT16_MAX)
            h->untold[p]++;
        return false;
    }
    int n = snprintf(line, LOOPHOLD_LINE, "main loop held for %lu.%lu s, %lu.%lu s of it by %s",
                     (unsigned long)(h->last_ms / 1000), (unsigned long)(h->last_ms % 1000 / 100),
                     (unsigned long)(h->most_us / 1000000), (unsigned long)(h->most_us % 1000000 / 100000),
                     loophold_name(p));
    if (h->card.calls)
        n += snprintf(line + n, LOOPHOLD_LINE - (size_t)n, "; card: %lu.%lu s in %lu call%s, longest %lu.%lu s",
                      (unsigned long)(h->card.us / 1000000), (unsigned long)(h->card.us % 1000000 / 100000),
                      (unsigned long)h->card.calls, h->card.calls == 1 ? "" : "s",
                      (unsigned long)(h->card.max_us / 1000000), (unsigned long)(h->card.max_us % 1000000 / 100000));
    if (h->untold[p])
        snprintf(line + n, LOOPHOLD_LINE - (size_t)n, " (and %u times since its last line)", h->untold[p]);
    h->told |= 1ull << p;
    h->told_min[p] = (uint16_t)now_min;
    h->untold[p] = 0;
    return true;
}

bool loophold_recent(const loophold_t *h, uint32_t now_min, uint32_t *ago) {
    *ago = now_min - h->last_min;
    return h->count && *ago < LOOPHOLD_WARN_MIN;
}

const char *loophold_kept(uint32_t word) {
    return (word & 0xffff0000u) == LOOPHOLD_MAGIC ? loophold_name(word & 0xffffu) : NULL;
}
