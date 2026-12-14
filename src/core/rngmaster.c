// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The master DRBG: see rngmaster.h.

#include "core/rngmaster.h"

#include "core/log.h"
#include "core/loopwake.h"

// Where a seed asked for by the master itself comes from.
typedef enum {
    FROM_TRNG,                          // the TRNG only: making it from the TRNG, reseeding
    FROM_FALLBACK,                      // pico_rand only: making it on the fallback
    FROM_TRNG_ELSE_FALLBACK,            // wolfCrypt's backstop inside a draw: the TRNG, else
                                        // pico_rand if the master is on the fallback anyway
} from_t;

static const rngmaster_ops_t *ops;
static rngmaster_source_t source;
static rngmaster_why_t why;
static bool in_master;                  // an operation on the master is under way
static bool lost;                       // given up by wolfCrypt, and making it again failed
static from_t from;
static uint64_t next_us;                // the next hourly reseed (or, lost, the next try)
static unsigned failed_in_row, early, off_thread, remade;

void rngmaster_init(const rngmaster_ops_t *o) {
    ops = o;
    source = RNGMASTER_UNSEEDED;
    why = RNGMASTER_WHY_NONE;
    in_master = lost = false;
    from = FROM_TRNG;
    next_us = 0;
    failed_in_row = early = off_thread = remade = 0;
}

const char *rngmaster_source_name(rngmaster_source_t s) {
    switch (s) {
    case RNGMASTER_TRNG:     return "trng";
    case RNGMASTER_FALLBACK: return "fallback";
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

// Make the master (again) from one source: anything left of an earlier one is freed first, so a
// failed attempt doesn't keep what it allocated.
static bool make(from_t f) {
    ops->release();
    return with_master(f, ops->instantiate) == 0;
}

static void hourly_from_now(void) {
    next_us = ops->now_us() + RNGMASTER_RESEED_US;
    failed_in_row = 0;
}

static void on_fallback(rngmaster_why_t w) {
    source = RNGMASTER_FALLBACK;
    why = w;
}

static void on_trng(void) {
    source = RNGMASTER_TRNG;
    why = RNGMASTER_WHY_NONE;
}

rngmaster_source_t rngmaster_seed(bool trng_ok) {
    if (source != RNGMASTER_UNSEEDED || lost)
        return source;
    uint64_t t0 = ops->now_us();
    if (trng_ok) {
        if (make(FROM_TRNG)) {
            on_trng();
            hourly_from_now();
            log_msg(SOS_LOG_KERN | SOS_LOG_INFO, "rng: master seeded from the TRNG in %u us",
                    (unsigned)(ops->now_us() - t0));
            return source;
        }
        log_msg(SOS_LOG_KERN | SOS_LOG_ERR, "rng: seeding the master from the TRNG failed");
    }
    if (make(FROM_FALLBACK)) {
        on_fallback(trng_ok ? RNGMASTER_WHY_READ : RNGMASTER_WHY_CHECK);
        hourly_from_now();
        log_msg(SOS_LOG_KERN | SOS_LOG_WARNING,
                "rng: master seeded from pico_rand, not the TRNG (%s): key making waits for a "
                "TRNG reseed", trng_ok ? "reading the TRNG failed" : "the trng check failed");
        return source;
    }
    ops->release();
    log_msg(SOS_LOG_KERN | SOS_LOG_ERR, "rng: seeding the master from pico_rand failed too");
    return source;
}

// wolfCrypt has given the master up (a failed reseed, inside a draw or not, left its status off
// DRBG_OK), or it is lost and this is a retry: free it and make it again, from the TRNG (on the
// fallback while the trng check is FAIL, unless `trusted`: the check has just passed, though its
// record doesn't say so yet), else from pico_rand. If both fail it is lost: every seed is
// refused, and rngmaster_poll() tries again every RNGMASTER_RETRY_US. A retry while lost logs
// at debug only: the first failure was logged as an error.
static bool remake(bool trusted) {
    int level = lost ? SOS_LOG_DEBUG : SOS_LOG_ERR;
    remade++;
    log_msg(SOS_LOG_KERN | level, lost ? "rng: making the lost master DRBG again"
                                       : "rng: wolfCrypt gave the master DRBG up after a failed "
                                         "reseed: making it again");
    if (make(FROM_TRNG)) {
        if (!trusted && ops->trng_failing())
            on_fallback(RNGMASTER_WHY_CHECK);
        else
            on_trng();
    } else if (make(FROM_FALLBACK)) {
        on_fallback(RNGMASTER_WHY_READ);
    } else {
        ops->release();
        source = RNGMASTER_UNSEEDED;
        why = RNGMASTER_WHY_NONE;
        lost = true;
        next_us = ops->now_us() + RNGMASTER_RETRY_US;
        log_msg(SOS_LOG_KERN | level, "rng: making the master DRBG again failed: no random "
                "numbers until it is made (tried every 5 min)");
        return false;
    }
    lost = false;
    hourly_from_now();
    log_msg(SOS_LOG_KERN | SOS_LOG_WARNING, "rng: master DRBG made again, on %s",
            rngmaster_source_name(source));
    return true;
}

// `trusted`: the trng check has just passed, so TRNG bits put the master on the TRNG even from
// the fallback.
static bool reseed(bool trusted) {
    if (source == RNGMASTER_UNSEEDED)
        return false;
    uint64_t t0 = ops->now_us();
    int rc = with_master(FROM_TRNG, ops->reseed);
    if (rc != 0) {
        log_msg(SOS_LOG_KERN | SOS_LOG_WARNING, "rng: reseeding the master from the TRNG failed "
                "(%d); it keeps its %s seed", rc, rngmaster_source_name(source));
        if (!ops->usable())
            remake(trusted);
        return false;
    }
    if (source == RNGMASTER_FALLBACK && !trusted && ops->trng_failing()) {
        why = RNGMASTER_WHY_CHECK;      // TRNG bits, but not ones the check stands behind
    } else {
        if (source != RNGMASTER_TRNG)
            log_msg(SOS_LOG_KERN | SOS_LOG_NOTICE, "rng: master reseeded from the TRNG, off the "
                    "fallback");
        on_trng();
    }
    hourly_from_now();
    log_msg(SOS_LOG_KERN | SOS_LOG_DEBUG, "rng: master reseeded in %u us",
            (unsigned)(ops->now_us() - t0));
    return true;
}

bool rngmaster_reseed(void) {
    return reseed(false);
}

bool rngmaster_trng_passed(void) {
    if (source == RNGMASTER_FALLBACK)
        reseed(true);
    return source == RNGMASTER_TRNG;
}

void rngmaster_force_due(void) {
    next_us = 0;
}

rngmaster_poll_t rngmaster_poll(void) {
    if (source == RNGMASTER_UNSEEDED && !lost)
        return RNGMASTER_IDLE;
    if (ops->now_us() < next_us) {
        loop_due(next_us);              // ops->now_us() is the loop's clock (time_us_64())
        return RNGMASTER_IDLE;
    }
    if (lost ? remake(false) : rngmaster_reseed())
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
    if (lost)                           // logged when it was lost
        return false;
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
    // A draw whose backstop reseed failed leaves the master given up: make it again, and draw
    // once more from the new one.
    if (rc != 0 && !ops->usable() && remake(false)) {
        in_master = true;
        from = FROM_TRNG_ELSE_FALLBACK;
        rc = ops->generate(out, len);
        in_master = false;
    }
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

rngmaster_why_t rngmaster_fallback_why(void) {
    return why;
}

bool rngmaster_lost(void) {
    return lost;
}

unsigned rngmaster_remade(void) {
    return remade;
}
