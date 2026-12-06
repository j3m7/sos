// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/core/rngmaster.c, the master DRBG's rules (#936): where each seed comes
// from (the raw TRNG for the master, the master for every other DRBG, pico_rand only as the
// fallback), the refusals (before the master is seeded, off core 0's main thread), and the
// hourly reseed on a fake clock (5 min retries, the trng check after 3 failures in a row).
// The wolfCrypt calls are stand-ins that behave as wolfCrypt does here: making and reseeding
// the master ask the seed source (rngmaster_hook) for a seed, and a draw may first reseed (the
// backstop).

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "core/log.h"
#include "core/rngmaster.h"
#include "test.h"

// --- stand-ins -----------------------------------------------------------------------------------

#define TRNG_BYTE     0x11
#define FALLBACK_BYTE 0x22
#define MASTER_BYTE   0xaa

static bool trng_works, fallback_works, on_main_thread, backstop_next;
static bool trng_fail_once;             // the next TRNG read fails, later ones as trng_works says
static bool reseed_condemns;            // a failed reseed leaves the master given up (as a
                                        // failed mandatory reseed does in wolfCrypt)
static bool condemned;                  // the master's status isn't DRBG_OK
static bool check_failing;              // the trng check's latest result is FAIL
static bool second_draw_fails;          // a child's draw made after a remake fails too
static int trng_calls, fallback_calls, generate_calls, release_calls;
static uint8_t last_seed;               // the first byte of the master's last seed
static uint64_t clock_now;

static bool fake_trng(uint8_t *out, size_t len) {
    trng_calls++;
    if (trng_fail_once) {
        trng_fail_once = false;
        return false;
    }
    if (!trng_works)
        return false;
    memset(out, TRNG_BYTE, len);
    return true;
}

static bool fake_fallback(uint8_t *out, size_t len) {
    fallback_calls++;
    if (!fallback_works)
        return false;
    memset(out, FALLBACK_BYTE, len);
    return true;
}

// wolfCrypt asks its seed source for the seed: 128 bytes (factor 4) plus the nonce and block.
static int ask_seed(void) {
    uint8_t seed[208];
    if (!rngmaster_hook(seed, sizeof(seed)))
        return -1;
    last_seed = seed[0];
    return 0;
}

// As wolfCrypt: a master that failed to instantiate, or was given up, or freed, refuses every
// reseed and draw until it is made again.
static int fake_instantiate(void) {
    int rc = ask_seed();
    condemned = rc != 0;
    return rc;
}

static int fake_reseed(void) {
    if (condemned)
        return -1;
    int rc = ask_seed();
    if (rc != 0 && reseed_condemns)
        condemned = true;
    return rc;
}

static int fake_generate(uint8_t *out, size_t len) {
    generate_calls++;
    if (condemned)
        return -1;
    if (second_draw_fails && generate_calls == 2)
        return -1;
    if (backstop_next) {                // WC_RESEED_INTERVAL reached: reseed first
        backstop_next = false;
        if (ask_seed() != 0) {
            condemned = true;           // wolfCrypt: a failed mandatory reseed: DRBG_FAILED
            return -1;
        }
    }
    memset(out, MASTER_BYTE, len);
    return 0;
}

static void fake_release(void) {
    release_calls++;
    condemned = true;                   // DRBG_NOT_INIT until made again
}

static bool fake_usable(void) { return !condemned; }
static bool fake_trng_failing(void) { return check_failing; }
static bool fake_main_thread(void) { return on_main_thread; }
static uint64_t fake_now(void) { return clock_now; }

static const rngmaster_ops_t ops = {
    fake_trng, fake_fallback, fake_instantiate, fake_reseed, fake_generate, fake_release,
    fake_usable, fake_trng_failing, fake_main_thread, fake_now,
};

static char logged[16][192];
static int logged_level[16];
static int log_count;
void log_msg(int priority, const char *fmt, ...) {
    if (log_count >= 16)
        return;
    logged_level[log_count] = priority & SOS_LOG_LEVEL_MASK;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(logged[log_count++], sizeof(logged[0]), fmt, ap);
    va_end(ap);
}

// The level of the last message containing `s`, or -1.
static int logged_level_of(const char *s) {
    for (int i = log_count - 1; i >= 0; i--)
        if (strstr(logged[i], s))
            return logged_level[i];
    return -1;
}

static bool logged_has(const char *s) {
    for (int i = 0; i < log_count; i++)
        if (strstr(logged[i], s))
            return true;
    return false;
}

static void setup(void) {
    trng_works = fallback_works = on_main_thread = true;
    backstop_next = trng_fail_once = reseed_condemns = check_failing = second_draw_fails = false;
    condemned = true;                   // not made yet
    trng_calls = fallback_calls = generate_calls = release_calls = 0;
    last_seed = 0;
    clock_now = 2000000;
    log_count = 0;
    rngmaster_init(&ops);
}

static void advance_s(uint32_t s) { clock_now += (uint64_t)s * 1000000u; }

// A child DRBG (any wc_InitRng but the master's) asks for its seed.
static bool child_seed(uint8_t *out, size_t len) {
    return rngmaster_hook(out, len);
}

// --- seeding -------------------------------------------------------------------------------------

TEST(refused_before_seeded) {
    setup();
    uint8_t b[32];
    CHECK(!child_seed(b, sizeof(b)));
    CHECK(!child_seed(b, sizeof(b)));
    CHECK_EQ(rngmaster_early(), 2u);
    CHECK_EQ(log_count, 1);                     // logged once
    CHECK(logged_has("before the master was seeded"));
    CHECK_EQ(trng_calls + fallback_calls + generate_calls, 0);
    CHECK_EQ(rngmaster_source(), RNGMASTER_UNSEEDED);
    CHECK(!rngmaster_reseed());                 // nothing to reseed
}

TEST(seeded_from_the_trng) {
    setup();
    CHECK_EQ(rngmaster_seed(true), RNGMASTER_TRNG);
    CHECK_EQ(last_seed, TRNG_BYTE);
    CHECK_EQ(fallback_calls, 0);
    CHECK(logged_has("seeded from the TRNG"));
    CHECK_EQ(rngmaster_seed(false), RNGMASTER_TRNG);    // once only
    CHECK_EQ(trng_calls, 1);
    CHECK_EQ(fallback_calls, 0);
}

TEST(trng_failing_falls_back_to_pico_rand) {
    setup();
    trng_works = false;
    CHECK_EQ(rngmaster_seed(true), RNGMASTER_FALLBACK);
    CHECK_EQ(trng_calls, 1);
    CHECK_EQ(last_seed, FALLBACK_BYTE);
    CHECK(logged_has("from the TRNG failed"));
    CHECK(logged_has("from pico_rand, not the TRNG (reading the TRNG failed)"));
    CHECK_EQ(rngmaster_fallback_why(), RNGMASTER_WHY_READ);
}

TEST(failed_check_seeds_from_pico_rand_without_the_trng) {
    setup();
    CHECK_EQ(rngmaster_seed(false), RNGMASTER_FALLBACK);
    CHECK_EQ(trng_calls, 0);
    CHECK_EQ(last_seed, FALLBACK_BYTE);
    CHECK_EQ(rngmaster_fallback_why(), RNGMASTER_WHY_CHECK);
    CHECK(logged_has("(the trng check failed)"));
}

TEST(both_failing_leaves_it_unseeded) {
    setup();
    trng_works = fallback_works = false;
    CHECK_EQ(rngmaster_seed(true), RNGMASTER_UNSEEDED);
    CHECK(logged_has("from pico_rand failed too"));
    uint8_t b[16];
    CHECK(!child_seed(b, sizeof(b)));
}

// --- children and the backstop -------------------------------------------------------------------

TEST(children_draw_from_the_master) {
    setup();
    rngmaster_seed(true);
    int trng_before = trng_calls;
    uint8_t b[200];
    CHECK(child_seed(b, sizeof(b)));
    CHECK_EQ(b[0], MASTER_BYTE);
    CHECK_EQ(b[199], MASTER_BYTE);
    CHECK_EQ(generate_calls, 1);
    CHECK_EQ(trng_calls, trng_before);          // not the TRNG
    CHECK_EQ(fallback_calls, 0);
}

TEST(backstop_reseeds_the_master_from_the_trng) {
    setup();
    rngmaster_seed(true);
    last_seed = 0;
    backstop_next = true;
    uint8_t b[32];
    CHECK(child_seed(b, sizeof(b)));
    CHECK_EQ(last_seed, TRNG_BYTE);
    CHECK_EQ(b[0], MASTER_BYTE);
}

TEST(backstop_without_the_trng) {
    // On the TRNG: a backstop the TRNG can't serve never takes pico_rand for the master's
    // reseed. wolfCrypt gives the master up; it is made again, from pico_rand as the TRNG still
    // fails (logged, and on the fallback: no key until a TRNG reseed), and the draw is served.
    setup();
    rngmaster_seed(true);
    trng_works = false;
    backstop_next = true;
    uint8_t b[32];
    CHECK(child_seed(b, sizeof(b)));
    CHECK_EQ(rngmaster_remade(), 1u);
    CHECK_EQ(rngmaster_source(), RNGMASTER_FALLBACK);
    CHECK_EQ(rngmaster_fallback_why(), RNGMASTER_WHY_READ);
    CHECK_EQ(fallback_calls, 1);                // the new master's seed, not the reseed
    CHECK(logged_has("gave the master DRBG up"));
    // On the fallback already: pico_rand serves it.
    setup();
    trng_works = false;
    rngmaster_seed(true);
    last_seed = 0;
    backstop_next = true;
    CHECK(child_seed(b, sizeof(b)));
    CHECK_EQ(last_seed, FALLBACK_BYTE);
}

TEST(refused_off_the_main_thread) {
    setup();
    rngmaster_seed(true);
    on_main_thread = false;
    uint8_t b[32];
    CHECK(!child_seed(b, sizeof(b)));
    CHECK(!child_seed(b, sizeof(b)));
    CHECK_EQ(rngmaster_off_thread(), 2u);
    CHECK_EQ(generate_calls, 0);
    CHECK(logged_has("off core 0's main thread"));
    on_main_thread = true;
    CHECK(child_seed(b, sizeof(b)));
}

// --- reseeds -------------------------------------------------------------------------------------

TEST(reseed_moves_off_the_fallback) {
    setup();
    rngmaster_seed(false);
    CHECK(rngmaster_reseed());
    CHECK_EQ(rngmaster_source(), RNGMASTER_TRNG);
    CHECK_EQ(last_seed, TRNG_BYTE);
    CHECK(logged_has("off the fallback"));
}

TEST(failed_reseed_keeps_the_state) {
    setup();
    rngmaster_seed(false);
    trng_works = false;
    last_seed = 0;
    CHECK(!rngmaster_reseed());
    CHECK_EQ(rngmaster_source(), RNGMASTER_FALLBACK);
    CHECK_EQ(fallback_calls, 1);                // the reseed didn't fall back
    CHECK_EQ(last_seed, 0);
    CHECK(logged_has("keeps its fallback seed"));
    CHECK_EQ(rngmaster_remade(), 0u);           // a failed reseed that leaves it usable
}

TEST(hourly_reseed) {
    setup();
    rngmaster_seed(true);
    int before = trng_calls;
    advance_s(3599);
    CHECK_EQ(rngmaster_poll(), RNGMASTER_IDLE);
    CHECK_EQ(trng_calls, before);
    advance_s(1);
    CHECK_EQ(rngmaster_poll(), RNGMASTER_RESEEDED);
    CHECK_EQ(trng_calls, before + 1);
    CHECK_EQ(rngmaster_poll(), RNGMASTER_IDLE); // the next an hour away
    advance_s(3600);
    CHECK_EQ(rngmaster_poll(), RNGMASTER_RESEEDED);
}

TEST(failed_hourly_reseeds_retry_then_check_the_trng) {
    setup();
    rngmaster_seed(true);
    trng_works = false;
    advance_s(3600);
    CHECK_EQ(rngmaster_poll(), RNGMASTER_RESEED_FAILED);
    CHECK_EQ(rngmaster_failed_in_row(), 1u);
    advance_s(299);
    CHECK_EQ(rngmaster_poll(), RNGMASTER_IDLE); // retried after 5 min
    advance_s(1);
    CHECK_EQ(rngmaster_poll(), RNGMASTER_RESEED_FAILED);
    advance_s(300);
    CHECK_EQ(rngmaster_poll(), RNGMASTER_CHECK_TRNG);   // the third in a row
    CHECK_EQ(rngmaster_failed_in_row(), 3u);
    CHECK_EQ(rngmaster_source(), RNGMASTER_TRNG);       // keeps its state
    advance_s(300);
    CHECK_EQ(rngmaster_poll(), RNGMASTER_RESEED_FAILED);
    advance_s(300);
    CHECK_EQ(rngmaster_poll(), RNGMASTER_RESEED_FAILED);
    advance_s(300);
    CHECK_EQ(rngmaster_poll(), RNGMASTER_CHECK_TRNG);   // and every third after
    trng_works = true;
    advance_s(300);
    CHECK_EQ(rngmaster_poll(), RNGMASTER_RESEEDED);
    CHECK_EQ(rngmaster_failed_in_row(), 0u);
    advance_s(300);
    CHECK_EQ(rngmaster_poll(), RNGMASTER_IDLE); // back to hourly
}

// The count is of failures in a row: a success between them starts it again, so two failures,
// a success and two more failures run no trng check (#936, Reviewer's case).
TEST(a_success_between_failed_reseeds_starts_the_count_again) {
    setup();
    rngmaster_seed(true);
    trng_works = false;
    advance_s(3600);
    CHECK_EQ(rngmaster_poll(), RNGMASTER_RESEED_FAILED);
    advance_s(300);
    CHECK_EQ(rngmaster_poll(), RNGMASTER_RESEED_FAILED);           // two: no check
    CHECK_EQ(rngmaster_failed_in_row(), 2u);
    trng_works = true;
    advance_s(300);
    CHECK_EQ(rngmaster_poll(), RNGMASTER_RESEEDED);
    CHECK_EQ(rngmaster_failed_in_row(), 0u);
    trng_works = false;
    advance_s(3600);
    CHECK_EQ(rngmaster_poll(), RNGMASTER_RESEED_FAILED);
    advance_s(300);
    CHECK_EQ(rngmaster_poll(), RNGMASTER_RESEED_FAILED);           // two again: still no check
    CHECK_EQ(rngmaster_failed_in_row(), 2u);
    advance_s(300);
    CHECK_EQ(rngmaster_poll(), RNGMASTER_CHECK_TRNG);              // the third in this row
}

// `health reseed` (a test command): the hourly reseed made due at once, then hourly again.
TEST(forced_due_runs_the_hourly_reseed) {
    setup();
    rngmaster_seed(true);
    advance_s(10);
    CHECK_EQ(rngmaster_poll(), RNGMASTER_IDLE);
    int before = trng_calls;
    rngmaster_force_due();
    CHECK_EQ(rngmaster_poll(), RNGMASTER_RESEEDED);
    CHECK(trng_calls > before);
    advance_s(3599);
    CHECK_EQ(rngmaster_poll(), RNGMASTER_IDLE);
    advance_s(1);
    CHECK_EQ(rngmaster_poll(), RNGMASTER_RESEEDED);
}

TEST(a_key_reseed_puts_off_the_hourly_one) {
    setup();
    rngmaster_seed(true);
    advance_s(3000);
    CHECK(rngmaster_reseed());                  // before a key (health_keys_ready)
    advance_s(600);
    CHECK_EQ(rngmaster_poll(), RNGMASTER_IDLE);
    advance_s(3000);
    CHECK_EQ(rngmaster_poll(), RNGMASTER_RESEEDED);
}

TEST(unseeded_never_polls) {
    setup();
    advance_s(7200);
    CHECK_EQ(rngmaster_poll(), RNGMASTER_IDLE);
    CHECK_EQ(trng_calls, 0);
}

// --- a master wolfCrypt gave up (#1072 review) ---------------------------------------------------

// A backstop reseed that fails once, inside a child's draw: the master (DRBG_FAILED in wolfCrypt,
// refusing every later reseed and draw) is freed and made again from the TRNG, and the draw is
// served; without this every DRBG made afterwards would fail until a reboot.
TEST(backstop_failure_makes_the_master_again) {
    setup();
    rngmaster_seed(true);
    int releases = release_calls;
    trng_fail_once = true;
    backstop_next = true;
    uint8_t b[32];
    CHECK(child_seed(b, sizeof(b)));
    CHECK_EQ(b[0], MASTER_BYTE);
    CHECK_EQ(rngmaster_remade(), 1u);
    CHECK_EQ(release_calls, releases + 1);
    CHECK_EQ(rngmaster_source(), RNGMASTER_TRNG);
    CHECK_EQ(last_seed, TRNG_BYTE);
    CHECK(child_seed(b, sizeof(b)));            // and after
    CHECK(rngmaster_reseed());
}

TEST(a_reseed_that_condemns_makes_the_master_again) {
    setup();
    rngmaster_seed(true);
    reseed_condemns = true;
    trng_fail_once = true;
    CHECK(!rngmaster_reseed());                 // this reseed failed...
    CHECK_EQ(rngmaster_remade(), 1u);           // ...but the master was made again
    CHECK_EQ(rngmaster_source(), RNGMASTER_TRNG);
    uint8_t b[16];
    CHECK(child_seed(b, sizeof(b)));
    CHECK(rngmaster_reseed());
}

// Making it again on the TRNG while the trng check is FAIL: on the fallback all the same.
TEST(made_again_while_the_check_fails_is_on_the_fallback) {
    setup();
    rngmaster_seed(true);
    check_failing = true;
    trng_fail_once = true;
    backstop_next = true;
    uint8_t b[16];
    CHECK(child_seed(b, sizeof(b)));
    CHECK_EQ(last_seed, TRNG_BYTE);
    CHECK_EQ(rngmaster_source(), RNGMASTER_FALLBACK);
    CHECK_EQ(rngmaster_fallback_why(), RNGMASTER_WHY_CHECK);
}

// Neither source can make it again: lost. Every seed is refused (not counted as early: that
// stops the boot), and the poll tries again every 5 minutes.
TEST(lost_then_made_again_by_the_poll) {
    setup();
    rngmaster_seed(true);
    trng_works = fallback_works = false;
    backstop_next = true;
    uint8_t b[16];
    CHECK(!child_seed(b, sizeof(b)));
    CHECK(rngmaster_lost());
    CHECK_EQ(rngmaster_source(), RNGMASTER_UNSEEDED);
    CHECK(logged_has("making the master DRBG again failed"));
    CHECK_EQ(logged_level_of("making the master DRBG again failed"), SOS_LOG_ERR);
    CHECK(!child_seed(b, sizeof(b)));
    CHECK_EQ(rngmaster_early(), 0u);
    CHECK_EQ(rngmaster_seed(true), RNGMASTER_UNSEEDED);  // the boot's seed doesn't run again
    advance_s(299);
    CHECK_EQ(rngmaster_poll(), RNGMASTER_IDLE);
    advance_s(1);
    log_count = 0;
    CHECK_EQ(rngmaster_poll(), RNGMASTER_RESEED_FAILED); // still failing: at debug only
    CHECK_EQ(logged_level_of("making the lost master DRBG again"), SOS_LOG_DEBUG);
    CHECK_EQ(logged_level_of("making the master DRBG again failed"), SOS_LOG_DEBUG);
    trng_works = true;
    advance_s(300);
    CHECK_EQ(rngmaster_poll(), RNGMASTER_RESEEDED);
    CHECK(!rngmaster_lost());
    CHECK_EQ(rngmaster_source(), RNGMASTER_TRNG);
    CHECK(child_seed(b, sizeof(b)));
}

// The hook draws once more from a remade master; if that draw fails too, the seed is refused
// (no third try, no loop).
TEST(the_hooks_single_retry_failing_refuses) {
    setup();
    rngmaster_seed(true);
    trng_works = false;                         // the remake lands on the fallback
    second_draw_fails = true;
    backstop_next = true;
    uint8_t b[16];
    CHECK(!child_seed(b, sizeof(b)));
    CHECK_EQ(generate_calls, 2);
    CHECK_EQ(rngmaster_remade(), 1u);
    CHECK_EQ(rngmaster_source(), RNGMASTER_FALLBACK);
    CHECK(!rngmaster_lost());
    CHECK(child_seed(b, sizeof(b)));            // the next draw works
}

// The trng check passes, but its record still reads FAIL while its step runs: a reseed there
// that condemns the master remakes it on the TRNG, trusted, not on the fallback "check failed".
TEST(a_remake_inside_a_trng_pass_is_trusted) {
    setup();
    rngmaster_seed(false);
    check_failing = true;                       // the stale record
    reseed_condemns = true;
    trng_fail_once = true;
    CHECK(rngmaster_trng_passed());
    CHECK_EQ(rngmaster_remade(), 1u);
    CHECK_EQ(rngmaster_source(), RNGMASTER_TRNG);
    CHECK_EQ(rngmaster_fallback_why(), RNGMASTER_WHY_NONE);
}

// --- the fallback and the trng check (#1072 review) ----------------------------------------------

// A reseed from the TRNG while the check is FAIL (bad statistics, not a stall) doesn't move the
// master off the fallback: those are bits the check doesn't stand behind. A pass does.
TEST(the_fallback_stays_while_the_check_fails) {
    setup();
    rngmaster_seed(false);
    check_failing = true;
    CHECK(rngmaster_reseed());
    CHECK_EQ(last_seed, TRNG_BYTE);
    CHECK_EQ(rngmaster_source(), RNGMASTER_FALLBACK);
    CHECK_EQ(rngmaster_fallback_why(), RNGMASTER_WHY_CHECK);
    advance_s(3600);
    CHECK_EQ(rngmaster_poll(), RNGMASTER_RESEEDED);
    CHECK_EQ(rngmaster_source(), RNGMASTER_FALLBACK);
    CHECK(rngmaster_trng_passed());             // the check passed (still FAIL in its record
    CHECK_EQ(rngmaster_source(), RNGMASTER_TRNG);  // until the step returns): trusted
    CHECK_EQ(rngmaster_fallback_why(), RNGMASTER_WHY_NONE);
}

// On the TRNG already, a check FAIL doesn't move it to the fallback: the gate shuts keys.
TEST(on_the_trng_a_failing_check_keeps_the_label) {
    setup();
    rngmaster_seed(true);
    check_failing = true;
    CHECK(rngmaster_reseed());
    CHECK_EQ(rngmaster_source(), RNGMASTER_TRNG);
    CHECK(rngmaster_trng_passed());             // and a pass on the TRNG reseeds nothing
}

TEST(source_names) {
    CHECK(!strcmp(rngmaster_source_name(RNGMASTER_TRNG), "trng"));
    CHECK(!strcmp(rngmaster_source_name(RNGMASTER_FALLBACK), "fallback"));
    CHECK(!strcmp(rngmaster_source_name(RNGMASTER_UNSEEDED), "none"));
}

TEST_MAIN(
    RUN(refused_before_seeded);
    RUN(seeded_from_the_trng);
    RUN(trng_failing_falls_back_to_pico_rand);
    RUN(failed_check_seeds_from_pico_rand_without_the_trng);
    RUN(both_failing_leaves_it_unseeded);
    RUN(children_draw_from_the_master);
    RUN(backstop_reseeds_the_master_from_the_trng);
    RUN(backstop_without_the_trng);
    RUN(refused_off_the_main_thread);
    RUN(reseed_moves_off_the_fallback);
    RUN(failed_reseed_keeps_the_state);
    RUN(hourly_reseed);
    RUN(failed_hourly_reseeds_retry_then_check_the_trng);
    RUN(a_success_between_failed_reseeds_starts_the_count_again);
    RUN(forced_due_runs_the_hourly_reseed);
    RUN(a_key_reseed_puts_off_the_hourly_one);
    RUN(unseeded_never_polls);
    RUN(backstop_failure_makes_the_master_again);
    RUN(a_reseed_that_condemns_makes_the_master_again);
    RUN(made_again_while_the_check_fails_is_on_the_fallback);
    RUN(lost_then_made_again_by_the_poll);
    RUN(the_hooks_single_retry_failing_refuses);
    RUN(a_remake_inside_a_trng_pass_is_trusted);
    RUN(the_fallback_stays_while_the_check_fails);
    RUN(on_the_trng_a_failing_check_keeps_the_label);
    RUN(source_names);
)
