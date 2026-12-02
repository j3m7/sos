// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// fetch's progress and status texts (see fetchline.h).

#include "net/fetchline.h"

#include <stdio.h>

#include "shell/progline.h"

void fetchline_rate_start(fetchline_rate_t *r, uint64_t now_us) {
    r->mark_us = r->prev_us = now_us;
    r->mark_bytes = r->prev_bytes = 0;
}

uint64_t fetchline_rate_bps(fetchline_rate_t *r, uint64_t now_us, uint64_t received) {
    if (now_us - r->mark_us >= FETCHLINE_RECENT_US) {
        r->prev_us = r->mark_us;
        r->prev_bytes = r->mark_bytes;
        r->mark_us = now_us;
        r->mark_bytes = received;
    }
    uint64_t us = now_us - r->prev_us;
    return us ? (received - r->prev_bytes) * 1000000 / us : 0;
}

const char *fetchline_size_text(char *out, size_t size, bool has_length, uint64_t length) {
    char s[PROGLINE_FMT];
    if (!has_length)
        snprintf(out, size, "size not announced");
    else if (length < 1024)
        snprintf(out, size, "%s", progline_size(s, length));
    else
        snprintf(out, size, "%llu bytes (%s)", (unsigned long long)length, progline_size(s, length));
    return out;
}

const char *fetchline_text(char *out, size_t size, uint64_t received, bool has_length,
                           uint64_t length, uint64_t elapsed_us, uint64_t bps) {
    char got[PROGLINE_FMT], total[PROGLINE_FMT], took[PROGLINE_FMT], left[PROGLINE_FMT];
    unsigned kbs = (unsigned)(bps / 1024);
    progline_size(got, received);
    progline_time(took, elapsed_us);
    if (!has_length || !length) {
        snprintf(out, size, "%s, %u KB/s, %s elapsed", got, kbs, took);
        return out;
    }
    unsigned pct = received >= length ? 100 : (unsigned)(received * 100 / length);
    progline_size(total, length);
    int n = snprintf(out, size, "%s of %s (%u%%), %u KB/s, %s elapsed", got, total, pct, kbs,
                     took);
    if (bps && received < length && n > 0 && (size_t)n < size) {
        // Whole seconds: a tenth of a second means nothing in an estimate.
        uint64_t secs = ((length - received) + bps - 1) / bps;
        snprintf(out + n, size - (size_t)n, ", about %s left",
                 progline_time(left, secs * 1000000));
    }
    return out;
}
