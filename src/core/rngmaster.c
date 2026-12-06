// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The master DRBG: see rngmaster.h.

#include "core/rngmaster.h"

#include "core/log.h"

// Where a seed asked for by the master itself comes from.
typedef enum {
    FROM_TRNG,                          // the TRNG only: making it from the TRNG, reseeding
    FROM_FALLBACK,                      // pico_rand only: making it on the fallback
    FROM_TRNG_ELSE_FALLBACK,            // wolfCrypt's backstop inside a draw: the TRNG, else
                                        // pico_rand if the master is on the fallback anyway
} from_t;

static const rngmaster_ops_t *ops;
static rngmaster_source_t source;
static bool in_master;                  // an operation on the master is under way
static from_t from;
static uint64_t next_us;                // the next hourly reseed
static unsigned failed_in_row, early, off_thread;

void rngmaster_init(const rngmaster_ops_t *o) {
    ops = o;
    source = RNGMASTER_UNSEEDED;
    in_master = false;
    from = FROM_TRNG;
    next_us = 0;
    failed_in_row = early = off_thread = 0;
}

const char *rngmaster_source_name(rngmaster_source_t s) {
    switch (s) {
    case RNGMASTER_TRNG:     return "trng";
    case RNGMASTER_FALLBACK: return "pico_rand";
    case RNGMASTER_UNSEEDED: break;
    }
    return "none";
}

static int with_master(from_t f, int (*op)(void)) {
    in_master = true;
    from = f;
    int rc = op();
    in_master = false;
    return rc;
}

static void hourly_from_now(void) {
    next_us = ops->now_us() + RNGMASTER_RESEED_US;
    failed_in_row = 0;
}

rngmaster_source_t rngmaster_seed(bool trng_ok) {
    if (source != RNGMASTER_UNSEEDED)
        return source;
    uint64_t t0 = ops->now_us();
    if (trng_ok) {
        if (with_master(FROM_TRNG, ops->instantiate) == 0) {
            source = RNGMASTER_TRNG;
            hourly_from_now();
            log_msg(SOS_LOG_KERN | SOS_LOG_INFO, "rng: master seeded from the TRNG in %u us",
                    (unsigned)(ops->now_us() - t0));
            return source;
        }
        log_msg(SOS_LOG_KERN | SOS_LOG_ERR, "rng: seeding the master from the TRNG failed");
    }
    if (with_master(FROM_FALLBACK, ops->instantiate) == 0) {
        source = RNGMASTER_FALLBACK;
        hourly_from_now();
        log_msg(SOS_LOG_KERN | SOS_LOG_WARNING,
                "rng: master seeded from pico_rand, not the TRNG: key making waits for a TRNG "
                "reseed");
        return source;
    }
    log_msg(SOS_LOG_KERN | SOS_LOG_ERR, "rng: seeding the master from pico_rand failed too");
    return source;
}

bool rngmaster_reseed(void) {
    if (source == RNGMASTER_UNSEEDED)
        return false;
    uint64_t t0 = ops->now_us();
    int rc = with_master(FROM_TRNG, ops->reseed);
    if (rc != 0) {
        log_msg(SOS_LOG_KERN | SOS_LOG_WARNING, "rng: reseeding the master from the TRNG failed "
                "(%d); it keeps its %s seed", rc, rngmaster_source_name(source));
        return false;
    }
    if (source != RNGMASTER_TRNG)
        log_msg(SOS_LOG_KERN | SOS_LOG_NOTICE, "rng: master reseeded from the TRNG, off pico_rand");
    source = RNGMASTER_TRNG;
    hourly_from_now();
    log_msg(SOS_LOG_KERN | SOS_LOG_DEBUG, "rng: master reseeded in %u us",
            (unsigned)(ops->now_us() - t0));
    return true;
}

void rngmaster_force_due(void) {
    next_us = 0;
}

rngmaster_poll_t rngmaster_poll(void) {
    if (source == RNGMASTER_UNSEEDED || ops->now_us() < next_us)
        return RNGMASTER_IDLE;
    if (rngmaster_reseed())
        return RNGMASTER_RESEEDED;
    failed_in_row++;
    next_us = ops->now_us() + RNGMASTER_RETRY_US;
    return failed_in_row % RNGMASTER_FAILS_CHECK == 0 ? RNGMASTER_CHECK_TRNG
                                                     : RNGMASTER_RESEED_FAILED;
}

bool rngmaster_hook(uint8_t *out, size_t len) {
    if (!ops) {                         // before rngmaster_init(): before any seed, too
        early++;
        return false;
    }
    if (!ops->main_thread()) {
        if (!off_thread++)
            log_msg(SOS_LOG_KERN | SOS_LOG_ERR,
                    "rng: a seed asked for off core 0's main thread: refused");
        return false;
    }
    if (in_master) {
        switch (from) {
        case FROM_TRNG:
            return ops->trng(out, len);
        case FROM_FALLBACK:
            return ops->fallback(out, len);
        case FROM_TRNG_ELSE_FALLBACK:
            return ops->trng(out, len) ||
                   (source == RNGMASTER_FALLBACK && ops->fallback(out, len));
        }
        return false;
    }
    if (source == RNGMASTER_UNSEEDED) {
        if (!early++)
            log_msg(SOS_LOG_KERN | SOS_LOG_ERR,
                    "rng: a seed asked for before the master was seeded: refused");
        return false;
    }
    in_master = true;
    from = FROM_TRNG_ELSE_FALLBACK;
    int rc = ops->generate(out, len);
    in_master = false;
    return rc == 0;
}

rngmaster_source_t rngmaster_source(void) {
    return source;
}

unsigned rngmaster_failed_in_row(void) {
    return failed_in_row;
}

unsigned rngmaster_early(void) {
    return early;
}

unsigned rngmaster_off_thread(void) {
    return off_thread;
}
