// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `health trng-dump`'s text and accounting (core/trng_dump.h).

#include "core/trng_dump.h"

#include <stdio.h>
#include <string.h>

bool trng_dump_start(trng_dump_t *d, uint32_t samples) {
    if (d->running || !samples || samples > TRNG_DUMP_MAX)
        return false;
    memset(d, 0, sizeof(*d));
    d->lines = (samples + TRNG_DUMP_LINE_SAMPLES - 1) / TRNG_DUMP_LINE_SAMPLES;
    d->running = true;
    return true;
}

bool trng_dump_running(const trng_dump_t *d) {
    return d->running;
}

void trng_dump_end(trng_dump_t *d) {
    d->running = false;
}

unsigned trng_dump_next_blocks(const trng_dump_t *d) {
    uint32_t left = d->lines - d->done;
    uint32_t max_lines = TRNG_DUMP_READ_BLOCKS / TRNG_DUMP_LINE_BLOCKS;
    return (unsigned)((left < max_lines ? left : max_lines) * TRNG_DUMP_LINE_BLOCKS);
}

void trng_dump_count(trng_dump_t *d, unsigned crngt, unsigned vn, uint32_t us) {
    d->crngt += crngt;
    d->vn += vn;
    d->us += us;
}

void trng_dump_line(char *buf, size_t cap, uint32_t index, const uint8_t *bytes) {
    static const char hex[] = "0123456789abcdef";
    int n = snprintf(buf, cap, "trng %06u ", (unsigned)index);
    if (n < 0 || (size_t)n >= cap)
        return;
    size_t at = (size_t)n;
    for (size_t i = 0; i < TRNG_DUMP_LINE_BYTES && at + 2 < cap; i++) {
        buf[at++] = hex[bytes[i] >> 4];
        buf[at++] = hex[bytes[i] & 15];
    }
    buf[at] = '\0';
}

void trng_dump_header(char *buf, size_t cap, const trng_dump_t *d) {
    snprintf(buf, cap, "trng dump: %u samples in %u lines of %u (the seed's setup); fresh raw "
             "samples to measure, never used for a key",
             (unsigned)(d->lines * TRNG_DUMP_LINE_SAMPLES), (unsigned)d->lines,
             TRNG_DUMP_LINE_SAMPLES);
}

void trng_dump_summary(char *buf, size_t cap, const trng_dump_t *d) {
    snprintf(buf, cap, "trng dump: done: %u samples in %u lines; blocks thrown away: %u by the "
             "CRNGT, %u by the corrector; %u ms sampling",
             (unsigned)(d->done * TRNG_DUMP_LINE_SAMPLES), (unsigned)d->done, (unsigned)d->crngt,
             (unsigned)d->vn, (unsigned)((d->us + 500) / 1000));
}
