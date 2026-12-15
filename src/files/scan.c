// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `sd scan`'s reading and judging: see scan.h.

#include "files/scan.h"

#include <stdio.h>
#include <string.h>

void scan_start(scan_t *s) {
    size_t mine = offsetof(scan_t, failed);
    memset((char *)s + mine, 0, sizeof(*s) - mine);
}

// The histogram's bucket for a read of `us`: four to an octave, so the median is known within
// a fifth or so, plenty for "over ten times".
static unsigned bucket(uint64_t us) {
    if (us == 0)
        return 0;
    if (us > UINT32_MAX)
        us = UINT32_MAX;
    unsigned msb = 31u - (unsigned)__builtin_clz((uint32_t)us);
    unsigned quarter = msb >= 2 ? (unsigned)(us >> (msb - 2)) & 3u : 0;
    unsigned b = msb * 4 + quarter;
    return b < SCAN_BUCKETS ? b : SCAN_BUCKETS - 1;
}

// The smallest time that falls in bucket b.
static uint32_t bucket_low(unsigned b) {
    unsigned msb = b / 4, quarter = b % 4;
    if (msb < 2)
        return 1u << msb;
    return (4u + quarter) << (msb - 2);
}

uint32_t scan_median_us(const scan_t *s) {
    if (!s->timed)
        return 0;
    uint32_t seen = 0;
    for (unsigned b = 0; b < SCAN_BUCKETS; b++) {
        seen += s->hist[b];
        if (seen * 2 > s->timed)
            return bucket_low(b);
    }
    return bucket_low(SCAN_BUCKETS - 1);
}

static uint32_t ms_of(uint64_t us) {
    uint64_t ms = (us + 500) / 1000;
    return ms ? (uint32_t)(ms > UINT32_MAX ? UINT32_MAX : ms) : 1;
}

static void report(scan_t *s) {
    char where[64], text[SCAN_LINE_MAX];
    unsigned long long a = s->open_start, b = s->open_start + s->open_count - 1;
    if (s->open_count == 1)
        snprintf(where, sizeof(where), "sector %llu", a);
    else
        snprintf(where, sizeof(where), "sectors %llu-%llu (%lu)", a, b,
                 (unsigned long)s->open_count);
    switch (s->open_kind) {
    case SCAN_FAILED:
        snprintf(text, sizeof(text), "  failed: %s, unreadable after the driver's retries", where);
        break;
    case SCAN_RETRIED:
        snprintf(text, sizeof(text), "  retried: %s, read after %lu retr%s", where,
                 (unsigned long)s->open_extra, s->open_extra == 1 ? "y" : "ies");
        break;
    case SCAN_SLOW:
        snprintf(text, sizeof(text), "  slow: %s, %lu ms (median %lu ms)", where,
                 (unsigned long)s->open_extra, (unsigned long)s->open_median_ms);
        break;
    }
    s->line(s->ctx, text);
}

// Close the open range: count it, and report it while lines are still listed.
static void close_range(scan_t *s) {
    if (!s->open)
        return;
    s->open = false;
    s->ranges++;
    if (s->ranges <= SCAN_LINES_MAX)
        report(s);
    else if (s->ranges == SCAN_LINES_MAX + 1)
        s->line(s->ctx, "  (more problems are not listed; the totals count them)");
}

static void problem(scan_t *s, scan_kind_t kind, uint64_t start, uint32_t count, uint32_t extra,
                    uint32_t median_ms) {
    if (kind == SCAN_FAILED)
        s->failed += count;
    else if (kind == SCAN_RETRIED)
        s->retried += count;
    else
        s->slow += count;
    if (s->open && s->open_kind == kind && start == s->open_start + s->open_count) {
        s->open_count += count;
        if (kind == SCAN_RETRIED)
            s->open_extra += extra;
        else if (kind == SCAN_SLOW && extra > s->open_extra)
            s->open_extra = extra;
        return;
    }
    close_range(s);
    s->open = true;
    s->open_kind = kind;
    s->open_start = start;
    s->open_count = count;
    s->open_extra = extra;
    s->open_median_ms = median_ms;
}

// One read, with the driver's retries it took.
static bool read_counted(scan_t *s, uint64_t lba, uint32_t n, uint32_t *retries, uint64_t *us) {
    uint32_t r0 = s->retries(s->ctx);
    uint64_t t0 = s->now_us(s->ctx);
    bool ok = s->read(s->ctx, lba, n, s->buf);
    *us = s->now_us(s->ctx) - t0;
    *retries = s->retries(s->ctx) - r0;
    return ok;
}

static bool stop_asked(scan_t *s) {
    if (!s->stopped && s->stop && s->stop(s->ctx))
        s->stopped = true;
    return s->stopped;
}

bool scan_block(scan_t *s, uint64_t lba, uint32_t n) {
    if (s->gave_up || n == 0 || n > SCAN_BLOCK)
        return false;
    s->next = lba;
    if (stop_asked(s))
        return false;
    if (n > 1 && s->card_sectors && lba + n == s->card_sectors)   // the last sector alone (scan.h)
        return scan_block(s, lba, n - 1) && scan_block(s, lba + n - 1, 1);
    uint32_t retries;
    uint64_t us;
    if (read_counted(s, lba, n, &retries, &us)) {
        s->in_row = 0;
        s->next = lba + n;
        if (retries)
            problem(s, SCAN_RETRIED, lba, n, retries, 0);
        else if (n == SCAN_BLOCK) {                 // a retried read is slow for that reason
            uint32_t median = scan_median_us(s);
            bool slow = s->timed >= SCAN_MEDIAN_MIN && us > (uint64_t)median * SCAN_SLOW_X;
            s->hist[bucket(us)]++;
            s->timed++;
            if (slow)
                problem(s, SCAN_SLOW, lba, n, ms_of(us), ms_of(median));
        }
        return true;
    }
    if (++s->in_row >= SCAN_GIVE_UP) {
        s->gave_up = true;
        return false;
    }
    // The block failed: each sector alone, to name the bad ones.
    uint32_t block_retries = retries;
    bool named = false;
    for (uint32_t i = 0; i < n; i++) {
        if (stop_asked(s))
            return false;
        bool ok = read_counted(s, lba + i, 1, &retries, &us);
        s->next = lba + i + 1;
        if (ok) {
            s->in_row = 0;
            if (retries) {
                problem(s, SCAN_RETRIED, lba + i, 1, retries, 0);
                named = true;
            }
            continue;
        }
        problem(s, SCAN_FAILED, lba + i, 1, 0, 0);
        named = true;
        if (++s->in_row >= SCAN_GIVE_UP) {
            s->gave_up = true;
            return false;
        }
    }
    // Every sector read alone: the block's failure was the fault, a passing one. Its retries
    // are the driver's and the scan's own reading again.
    if (!named)
        problem(s, SCAN_RETRIED, lba, n, block_retries + 1, 0);
    return true;
}

void scan_finish(scan_t *s) {
    close_range(s);
}
