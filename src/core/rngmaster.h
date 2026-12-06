// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The master DRBG (#936): one wolfCrypt Hash-DRBG on core 0, seeded from the RP2350's raw TRNG
// (core/trng_raw.h), from which every other DRBG takes its seed. wolfCrypt asks its seed source
// (CUSTOM_RAND_GENERATE_SEED, config/user_settings.h) for a seed whenever a WC_RNG is made or
// reseeded; that source is rngmaster_hook(), which answers
//   - for the master itself (making, reseeding, wolfCrypt's own reseed backstop inside one of
//     its draws): from the raw TRNG, or from pico_rand when the master runs on the fallback;
//   - for any other DRBG (SOS's own, wolfSSL's per connection, wolfSSH's): with a draw from the
//     master.
// It refuses off core 0's main thread (the master is not shared: no lock, no IRQ use) and
// before the master is seeded (a boot-order mistake fails, rather than seeding a key from
// something weaker). docs/design/health.md, "The master DRBG", has the reasons and the figures.
//
// This half is pure: the TRNG, pico_rand, the master's wolfCrypt calls, the core check and the
// clock come in through rngmaster_ops_t (core/rngmaster_board.c on the board, stand-ins in
// tests/test_rngmaster.c).

#ifndef SOS_RNGMASTER_H
#define SOS_RNGMASTER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RNGMASTER_RESEED_US       (3600ull * 1000000u)    // the hourly reseed
#define RNGMASTER_RETRY_US        (300ull * 1000000u)     // after a failed one: 5 min
#define RNGMASTER_FAILS_CHECK     3u    // failed hourly reseeds in a row that run the trng check

typedef struct {
    bool (*trng)(uint8_t *out, size_t len);         // raw TRNG bits; false if it gave too few
    bool (*fallback)(uint8_t *out, size_t len);     // pico_rand
    int (*instantiate)(void);           // wc_InitRng on the master: 0 on success
    int (*reseed)(void);                // wc_RNG_DRBG_Reseed_Now on the master
    int (*generate)(uint8_t *out, size_t len);      // wc_RNG_GenerateBlock from the master
    void (*release)(void);              // wc_FreeRng on the master (harmless if not made)
    bool (*usable)(void);               // the master's status is DRBG_OK: wolfCrypt refuses
                                        // every reseed and draw of one that isn't, until it
                                        // is freed and made again
    bool (*trng_failing)(void);         // the trng check's latest result is FAIL
    bool (*main_thread)(void);          // core 0, not in an interrupt
    uint64_t (*now_us)(void);
} rngmaster_ops_t;

typedef enum {
    RNGMASTER_UNSEEDED,                 // not yet, or lost (see rngmaster_lost())
    RNGMASTER_FALLBACK,                 // not on a seed the trng check stands behind: made
                                        // from pico_rand, or made or moved off the fallback
                                        // while the check is FAIL (why: below)
    RNGMASTER_TRNG,                     // made from the raw TRNG while the check wasn't FAIL;
                                        // a later FAIL doesn't change it (the KEYS gate shuts
                                        // key making then)
} rngmaster_source_t;

// Why the master is on the fallback (RNGMASTER_FALLBACK).
typedef enum {
    RNGMASTER_WHY_NONE,
    RNGMASTER_WHY_CHECK,                // the trng check failed
    RNGMASTER_WHY_READ,                 // the check passed, but reading the TRNG for the seed failed
} rngmaster_why_t;

// Set the operations and forget any state (a second call: the tests).
void rngmaster_init(const rngmaster_ops_t *ops);

// The board's operations (core/rngmaster_board.c): before wolfCrypt is asked for any seed.
void rngmaster_board_init(void);

// Seed the master: from the TRNG when `trng_ok` (the trng check didn't fail), and from pico_rand
// if that fails or `trng_ok` is false. Nothing if it is already seeded. Logs which, with the
// time taken. Returns the source; RNGMASTER_UNSEEDED only if both failed.
rngmaster_source_t rngmaster_seed(bool trng_ok);

// Reseed the master from the TRNG now. True on success: the next hourly reseed is then an hour
// away, and the master is on the TRNG, unless it was on the fallback and the trng check is FAIL
// (the bits came from a TRNG the check doesn't stand behind). On failure the master keeps its
// state and its source, and the failure is logged; if wolfCrypt has given the master up (its
// status isn't DRBG_OK, so it would refuse every later reseed and draw), it is freed and made
// again: from the TRNG, else from pico_rand, else it is lost (rngmaster_lost()).
bool rngmaster_reseed(void);

// The trng check just passed: if the master is on the fallback, reseed it from the TRNG and
// move it onto the TRNG. True if it is on the TRNG afterwards.
bool rngmaster_trng_passed(void);

typedef enum {
    RNGMASTER_IDLE,                     // not due
    RNGMASTER_RESEEDED,
    RNGMASTER_RESEED_FAILED,            // retried in RNGMASTER_RETRY_US
    RNGMASTER_CHECK_TRNG,               // failed too, the RNGMASTER_FAILS_CHECK-th in a row:
                                        // the caller runs the trng check
} rngmaster_poll_t;

// The hourly reseed, from the main loop.
rngmaster_poll_t rngmaster_poll(void);

// Make the hourly reseed due now: the next rngmaster_poll() runs it (`health reseed`, a test
// command, to time it on a board).
void rngmaster_force_due(void);

// wolfCrypt's seed source (see above). True with `len` bytes in `out`.
bool rngmaster_hook(uint8_t *out, size_t len);

rngmaster_source_t rngmaster_source(void);
const char *rngmaster_source_name(rngmaster_source_t s);  // "trng", "fallback", "none"
rngmaster_why_t rngmaster_fallback_why(void);
bool rngmaster_lost(void);              // given up by wolfCrypt and not made again: every seed
                                        // refused until rngmaster_poll() makes it again
unsigned rngmaster_remade(void);        // times the master was freed and made again
unsigned rngmaster_failed_in_row(void); // failed hourly reseeds since the last success
unsigned rngmaster_early(void);         // seeds asked for before the master was seeded
unsigned rngmaster_off_thread(void);    // seeds asked for off core 0's main thread

#endif
