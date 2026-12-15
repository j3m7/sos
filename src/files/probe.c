// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `sd probe`'s writing, reading and judging: see probe.h.

#include "files/probe.h"

#include <stdio.h>
#include <string.h>

#define MAGIC 0x45424f5250534f53ull     // "SOSPROBE", little-endian
#define WORDS (PROBE_SECTOR / 8)

// --- the pattern -------------------------------------------------------------------------------

static uint64_t mix(uint64_t x) {       // splitmix64's finalizer
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ull;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}

// The filler's words after the header: an xorshift stream seeded from the run and the sector.
static uint64_t filler_seed(uint64_t run, uint64_t lba) {
    uint64_t s = mix(run ^ mix(lba + 1));
    return s ? s : 1;
}

static uint64_t xorshift(uint64_t *s) {
    uint64_t x = *s;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    return *s = x;
}

static uint64_t word(const uint8_t *buf, unsigned i) {
    uint64_t w;
    memcpy(&w, buf + i * 8, 8);
    return w;
}

void probe_fill(uint8_t *buf, uint64_t run, uint64_t lba) {
    uint64_t head[3] = {MAGIC, run, lba};
    memcpy(buf, head, sizeof(head));
    uint64_t s = filler_seed(run, lba);
    for (unsigned i = 3; i < WORDS; i++) {
        uint64_t w = xorshift(&s);
        memcpy(buf + i * 8, &w, 8);
    }
}

probe_kind_t probe_judge(const uint8_t *buf, uint64_t run, uint64_t lba, uint64_t sectors,
                         uint64_t *from) {
    if (word(buf, 0) != MAGIC || word(buf, 1) != run)
        return PROBE_LOST;
    uint64_t whose = word(buf, 2);
    if (whose >= sectors)
        return PROBE_LOST;
    uint64_t s = filler_seed(run, whose);
    for (unsigned i = 3; i < WORDS; i++)
        if (word(buf, i) != xorshift(&s))
            return PROBE_LOST;
    if (whose == lba)
        return PROBE_GOOD;
    *from = whose;
    return PROBE_OVERWRITTEN;
}

// --- the samples -------------------------------------------------------------------------------

typedef struct {
    uint64_t step;                      // the spread's (spread_step())
    uint64_t pow;                       // the next power of two
    uint64_t idx;                       // the next of the spread: idx * step
    bool end_done;                      // the last sector given
    bool any;
    uint64_t last;
} samples_t;

// The spread's step: the least power of two s with n / s <= PROBE_SPREAD (rounded up).
static uint64_t spread_step(uint64_t n) {
    uint64_t s = 1;
    while (s < UINT64_MAX / 2 && (n + s - 1) / s > PROBE_SPREAD)
        s *= 2;
    return s;
}

// The next sample above the last one given, in ascending order: false after the last.
static samples_t samples_of(const probe_t *p) {
    return (samples_t){.step = spread_step(p->sectors), .pow = 1};
}

static bool next_sample(const probe_t *p, samples_t *it, uint64_t *out) {
    uint64_t n = p->sectors, step = it->step;
    for (;;) {
        uint64_t a = it->pow < n ? it->pow : UINT64_MAX;
        uint64_t b = it->idx * step < n ? it->idx * step : UINT64_MAX;
        uint64_t c = it->end_done ? UINT64_MAX : n - 1;
        uint64_t m = a < b ? a : b;
        m = m < c ? m : c;
        if (m == UINT64_MAX)
            return false;
        if (a == m)
            it->pow = it->pow > n ? UINT64_MAX : it->pow * 2;
        if (b == m)
            it->idx++;
        if (c == m)
            it->end_done = true;
        if (!it->any || m > it->last) {
            it->any = true;
            it->last = m;
            *out = m;
            return true;
        }
    }
}

// --- the report --------------------------------------------------------------------------------

static void report(probe_t *p) {
    char where[80], text[PROBE_LINE_MAX];
    unsigned long long a = p->open_first, b = p->open_last;
    bool one = p->open_count == 1;
    if (one)
        snprintf(where, sizeof(where), "sector %llu", a);
    else
        snprintf(where, sizeof(where), "sectors %llu-%llu (%llu%s)", a, b,
                 (unsigned long long)p->open_count, p->full ? "" : " sampled");
    switch (p->open_kind) {
    case PROBE_OVERWRITTEN:
        if (one)
            snprintf(text, sizeof(text), "  %s: holds what was written to sector %llu", where,
                     (unsigned long long)p->open_from_first);
        else
            snprintf(text, sizeof(text), "  %s: hold what was written to sectors %llu-%llu",
                     where, (unsigned long long)p->open_from_first,
                     (unsigned long long)p->open_from_last);
        break;
    case PROBE_LOST:
        snprintf(text, sizeof(text), "  %s: lost what was written", where);
        break;
    case PROBE_FAILED:
        snprintf(text, sizeof(text), "  failed: %s, unreadable after the driver's retries", where);
        break;
    case PROBE_GOOD:
        return;
    }
    p->line(p->ctx, text);
}

static void close_range(probe_t *p) {
    if (!p->open)
        return;
    p->open = false;
    p->ranges++;
    if (p->ranges <= PROBE_LINES_MAX)
        report(p);
    else if (p->ranges == PROBE_LINES_MAX + 1)
        p->line(p->ctx, "  (more problems are not listed; the totals count them)");
}

// One sample judged. Samples come in ascending order, every one of them, so a range of one kind
// is consecutive samples.
static void judged(probe_t *p, uint64_t lba, probe_kind_t kind, uint64_t from) {
    switch (kind) {
    case PROBE_GOOD:
        p->good++;
        if (p->first_bad != UINT64_MAX)
            p->good_after_bad++;
        close_range(p);
        return;
    case PROBE_OVERWRITTEN: {
        p->overwritten++;
        uint64_t a = from > lba ? from - lba : lba - from, b = p->wrap;
        while (b) {                     // gcd: every distance is a whole number of wraps
            uint64_t t = a % b;
            a = b;
            b = t;
        }
        p->wrap = a;
        break;
    }
    case PROBE_LOST:
        p->lost++;
        break;
    case PROBE_FAILED:
        p->failed++;
        break;
    }
    if (kind != PROBE_OVERWRITTEN && p->first_bad == UINT64_MAX)
        p->first_bad = lba;
    if (p->open && p->open_kind == kind) {
        p->open_last = lba;
        p->open_count++;
        p->open_from_last = from;
        return;
    }
    close_range(p);
    p->open = true;
    p->open_kind = kind;
    p->open_first = p->open_last = lba;
    p->open_count = 1;
    p->open_from_first = p->open_from_last = from;
}

// --- the passes --------------------------------------------------------------------------------

static bool stop_asked(probe_t *p) {
    if (!p->stopped && p->stop && p->stop(p->ctx))
        p->stopped = true;
    return p->stopped;
}

// A read or write's outcome at lba, counted toward giving up: false once it has.
static bool counted(probe_t *p, bool ok, uint64_t lba) {
    if (ok) {
        p->in_row = 0;
        return true;
    }
    if (!p->in_row)
        p->fail_from = lba;
    if (++p->in_row >= PROBE_GIVE_UP)
        p->gave_up = true;
    return !p->gave_up;
}

// Sectors for one `full` read or write at lba: a block, the card's last sector alone.
static uint32_t span(const probe_t *p, uint64_t lba) {
    uint64_t left = p->sectors - lba;
    uint32_t n = left < PROBE_BLOCK ? (uint32_t)left : PROBE_BLOCK;
    return n > 1 && lba + n == p->sectors ? n - 1 : n;
}

static bool ended(probe_t *p, uint32_t pass, uint64_t done) {
    p->pass = pass;
    p->at = done;
    return false;
}

static bool write_pass(probe_t *p) {
    uint64_t done = 0;
    if (p->full) {
        for (uint64_t lba = 0; lba < p->sectors;) {
            if (stop_asked(p))
                return ended(p, 1, done);
            uint32_t n = span(p, lba);
            for (uint32_t i = 0; i < n; i++)
                probe_fill(p->buf + i * PROBE_SECTOR, p->run, lba + i);
            if (!counted(p, p->write(p->ctx, lba, n, p->buf), lba))
                return ended(p, 1, done);
            lba += n;
            done += n;
            p->progress(p->ctx, 1, done);
        }
    } else {
        samples_t it = samples_of(p);
        uint64_t lba;
        while (next_sample(p, &it, &lba)) {
            if (stop_asked(p))
                return ended(p, 1, done);
            probe_fill(p->buf, p->run, lba);
            if (!counted(p, p->write(p->ctx, lba, 1, p->buf), lba))
                return ended(p, 1, done);
            done++;
            p->progress(p->ctx, 1, done);
        }
    }
    // A write the card didn't take shows in the reading: lost, or another sample's.
    if (!counted(p, p->sync(p->ctx), p->sectors))
        return ended(p, 1, done);
    return true;
}

// Sample `lba` read again alone, after its block failed, and judged.
static bool read_alone(probe_t *p, uint64_t lba) {
    uint64_t from = 0;
    if (!p->read(p->ctx, lba, 1, p->buf)) {
        judged(p, lba, PROBE_FAILED, 0);
        return counted(p, false, lba);
    }
    counted(p, true, lba);
    probe_kind_t k = probe_judge(p->buf, p->run, lba, p->sectors, &from);
    judged(p, lba, k, from);
    return true;
}

static bool read_pass(probe_t *p) {
    uint64_t done = 0;
    if (p->full) {
        for (uint64_t lba = 0; lba < p->sectors;) {
            if (stop_asked(p))
                return ended(p, 2, done);
            uint32_t n = span(p, lba);
            if (p->read(p->ctx, lba, n, p->buf)) {
                counted(p, true, lba);
                for (uint32_t i = 0; i < n; i++) {
                    uint64_t from = 0;
                    probe_kind_t k = probe_judge(p->buf + i * PROBE_SECTOR, p->run, lba + i,
                                                 p->sectors, &from);
                    judged(p, lba + i, k, from);
                }
            } else {
                if (!counted(p, false, lba))
                    return ended(p, 2, done);
                // The block failed: each sector alone, to name the bad ones.
                for (uint32_t i = 0; i < n; i++) {
                    if (stop_asked(p))
                        return ended(p, 2, done + i);
                    if (!read_alone(p, lba + i))
                        return ended(p, 2, done + i + 1);
                }
            }
            lba += n;
            done += n;
            p->progress(p->ctx, 2, done);
        }
    } else {
        samples_t it = samples_of(p);
        uint64_t lba;
        while (next_sample(p, &it, &lba)) {
            if (stop_asked(p))
                return ended(p, 2, done);
            bool on = read_alone(p, lba);
            done++;
            p->progress(p->ctx, 2, done);
            if (!on)
                return ended(p, 2, done);
        }
    }
    return true;
}

void probe_start(probe_t *p) {
    size_t mine = offsetof(probe_t, samples);
    memset((char *)p + mine, 0, sizeof(*p) - mine);
    p->first_bad = UINT64_MAX;
    if (p->full) {
        p->samples = p->sectors;
        return;
    }
    samples_t it = samples_of(p);
    uint64_t lba;
    while (next_sample(p, &it, &lba))
        p->samples++;
}

bool probe_run(probe_t *p) {
    bool done = write_pass(p) && read_pass(p);
    close_range(p);
    return done;
}

bool probe_rough(const probe_t *p) {
    uint64_t size = probe_smaller(p);
    return size && size == p->wrap && (size & (size - 1));
}

uint64_t probe_smaller(const probe_t *p) {
    uint64_t size = 0;
    if (p->overwritten)
        size = p->wrap;
    // Every sample from the first bad one on is bad: writes past the real end went nowhere. One
    // bad sample alone (the last sector, say) is a fault, not a size.
    if (p->first_bad != UINT64_MAX && p->first_bad > 0 && !p->good_after_bad &&
        p->lost + p->failed >= 2 && (!size || p->first_bad < size))
        size = p->first_bad;
    return size;
}
