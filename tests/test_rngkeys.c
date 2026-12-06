// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/core/rngkeys.c (#936): health_keys_ready(), the reseed before every key,
// and rngkeys_poll(), the hourly reseed's step in the main loop, over the real health framework
// (core/health.c) and master DRBG rules (core/rngmaster.c). The trng check is a stand-in whose
// verdict the test sets, as are the master's wolfCrypt calls and the TRNG (which, like the
// board's, run the master's seed requests through rngmaster_hook()).

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "core/health.h"
#include "core/log.h"
#include "core/rngkeys.h"
#include "test.h"

// --- stand-ins -----------------------------------------------------------------------------------

static uint64_t clock_now;
static uint64_t fake_clock(void) { return clock_now; }
static void advance_s(uint32_t s) { clock_now += (uint64_t)s * 1000000u; }

void log_msg(int priority, const char *fmt, ...) {
    (void)priority;
    (void)fmt;
}

// The TRNG reads and the trng check's verdict.
static bool trng_reads;                 // the raw TRNG gives bits
static int trng_fail_reads;             // ...but not the next this many
static bool fallback_reads;             // pico_rand gives bits
static bool reseed_condemns;            // a failed reseed gives the master up (DRBG_FAILED)
static bool condemned;
static bool trng_check_passes;
static int trng_runs, reseeds;

static health_step_t check_trng(void **state, bool cancel, health_result_t *out) {
    (void)state;
    if (cancel)
        return HEALTH_DONE;
    trng_runs++;
    out->status = trng_check_passes ? HEALTH_PASS : HEALTH_FAIL;
    snprintf(out->text, sizeof(out->text), "%s", trng_check_passes ? "fine" : "bad statistics");
    if (out->status == HEALTH_PASS)     // as health_board.c's check_trng
        rngmaster_trng_passed();
    return HEALTH_DONE;
}

static health_step_t check_other(void **state, bool cancel, health_result_t *out) {
    (void)state;
    (void)cancel;
    out->status = HEALTH_PASS;
    snprintf(out->text, sizeof(out->text), "fine");
    return HEALTH_DONE;
}

static const health_check_t checks[] = {
    {"trng", HEALTH_BOOT, 0, 0, HEALTH_GATE_KEYS, check_trng},
    {"crypto", HEALTH_BOOT, 0, 0, HEALTH_GATE_KEYS | HEALTH_GATE_CRYPTO, check_other},
};

// The master: making and reseeding it ask rngmaster_hook() for a seed, as wolfCrypt does.
static bool ask_seed(void) {
    uint8_t seed[64];
    return rngmaster_hook(seed, sizeof(seed));
}
static bool fake_trng(uint8_t *out, size_t len) {
    if (trng_fail_reads > 0) {
        trng_fail_reads--;
        return false;
    }
    if (!trng_reads)
        return false;
    memset(out, 0x11, len);
    return true;
}
static bool fake_fallback(uint8_t *out, size_t len) {
    if (!fallback_reads)
        return false;
    memset(out, 0x22, len);
    return true;
}
// As wolfCrypt: a master given up, freed, or not made refuses until made again.
static int fake_instantiate(void) {
    condemned = !ask_seed();
    return condemned ? -1 : 0;
}
static int fake_reseed(void) {
    reseeds++;
    if (condemned)
        return -1;
    if (ask_seed())
        return 0;
    if (reseed_condemns)
        condemned = true;
    return -1;
}
static int fake_generate(uint8_t *out, size_t len) {
    if (condemned)
        return -1;
    memset(out, 0xaa, len);
    return 0;
}
static void fake_release(void) { condemned = true; }
static bool fake_usable(void) { return !condemned; }
static bool fake_trng_failing(void) { return health_failing("trng"); }     // as the board's
static bool fake_main_thread(void) { return true; }

static const rngmaster_ops_t ops = {
    fake_trng, fake_fallback, fake_instantiate, fake_reseed, fake_generate, fake_release,
    fake_usable, fake_trng_failing, fake_main_thread, fake_clock,
};

static const char *trng_text(void) {
    return health_entry((unsigned)health_find("trng"))->result.text;
}

// A boot as main() runs it: the boot tier, in which a real trng check seeds the master.
static void boot(bool trng_ok) {
    clock_now = 1000000;
    trng_reads = fallback_reads = true;
    trng_fail_reads = 0;
    reseed_condemns = false;
    condemned = true;
    trng_check_passes = trng_ok;
    rngmaster_init(&ops);
    health_init(checks, sizeof(checks) / sizeof(checks[0]), fake_clock);
    health_run_boot();
    rngmaster_seed(trng_ok);
    trng_runs = reseeds = 0;
}

// --- health_keys_ready() -------------------------------------------------------------------------

TEST(keys_ready_reseeds_first) {
    boot(true);
    CHECK(health_keys_ready(HEALTH_GATE_KEYS) == NULL);
    CHECK_EQ(reseeds, 1);
    CHECK_EQ(trng_runs, 0);
}

TEST(keys_ready_refuses_on_a_shut_gate_without_reseeding) {
    boot(false);
    const char *held = health_keys_ready(HEALTH_GATE_KEYS);
    CHECK(held && !strcmp(held, "trng"));
    CHECK_EQ(reseeds, 0);
    CHECK_EQ(rngmaster_source(), RNGMASTER_FALLBACK);
}

// A reseed fails once: trng runs, passes, and the second reseed works.
TEST(keys_ready_after_one_failed_reseed) {
    boot(true);
    trng_fail_reads = 1;
    CHECK(health_keys_ready(HEALTH_GATE_KEYS) == NULL);
    CHECK_EQ(trng_runs, 1);
    CHECK_EQ(reseeds, 2);
    CHECK(health_gate(HEALTH_GATE_KEYS) == NULL);
}

// Both reseeds fail though the check passes: trng is set to FAIL, saying so.
TEST(keys_ready_when_both_reseeds_fail) {
    boot(true);
    trng_reads = false;
    CHECK(health_keys_ready(HEALTH_GATE_KEYS) != NULL);
    CHECK_EQ(trng_runs, 1);
    CHECK_EQ(reseeds, 2);
    CHECK(!strcmp(trng_text(), "passed; reseeding the master DRBG from it failed"));
    CHECK(health_gate(HEALTH_GATE_KEYS) != NULL);           // shut: no spin in hostkey.c
}

// The check itself fails: its own FAIL text stays (no "passed").
TEST(keys_ready_when_the_check_fails) {
    boot(true);
    trng_reads = false;
    trng_check_passes = false;
    const char *held = health_keys_ready(HEALTH_GATE_KEYS);
    CHECK(held && !strcmp(held, "trng"));
    CHECK_EQ(reseeds, 1);                       // no second reseed
    CHECK(!strcmp(trng_text(), "bad statistics"));
}

// A job holds the checks: trng can't run now. No "passed" claim, the gate shut all the same.
TEST(keys_ready_while_a_job_runs) {
    boot(true);
    trng_reads = false;
    CHECK(health_job_start(HEALTH_JOB_RUN, "crypto", NULL, NULL) == NULL);
    const char *held = health_keys_ready(HEALTH_GATE_KEYS);
    CHECK(held && !strcmp(held, "trng"));
    CHECK_EQ(trng_runs, 0);
    CHECK(strstr(trng_text(), "passed") == NULL);
    CHECK(!strcmp(trng_text(), "reseeding the master DRBG failed; not run (busy)"));
    while (health_job_step(0, false))
        ;
}

// The key's reseed gives the master up and neither source can make it again: lost. trng shows it
// as FAIL (health and smoke see it, the gate shuts), kept while lost; once the hourly step makes
// the master again, trng runs again and KEYS opens.
TEST(lost_shows_as_a_trng_fail_until_made_again) {
    boot(true);
    trng_reads = fallback_reads = false;
    reseed_condemns = true;
    const char *held = health_keys_ready(HEALTH_GATE_KEYS);
    CHECK(held && !strcmp(held, "trng"));
    CHECK(rngmaster_lost());
    CHECK(!strcmp(trng_text(), "master DRBG lost: no random numbers (see dmesg)"));
    CHECK(health_gate(HEALTH_GATE_KEYS) != NULL);
    CHECK_EQ(trng_runs, 0);                     // nothing to test: no DRBG at all
    uint8_t b[16];
    CHECK(!rngmaster_hook(b, sizeof(b)));       // every seed refused
    advance_s(300);
    CHECK_EQ(rngkeys_poll(), RNGMASTER_RESEED_FAILED);
    advance_s(300);
    CHECK_EQ(rngkeys_poll(), RNGMASTER_RESEED_FAILED);
    advance_s(300);
    CHECK_EQ(rngkeys_poll(), RNGMASTER_CHECK_TRNG);     // the third: but lost, so no trng run
    CHECK_EQ(trng_runs, 0);
    CHECK(!strcmp(trng_text(), "master DRBG lost: no random numbers (see dmesg)"));
    trng_reads = fallback_reads = true;
    advance_s(300);
    CHECK_EQ(rngkeys_poll(), RNGMASTER_RESEEDED);
    CHECK(!rngmaster_lost());
    CHECK_EQ(trng_runs, 1);
    CHECK(health_gate(HEALTH_GATE_KEYS) == NULL);
    CHECK(health_keys_ready(HEALTH_GATE_KEYS) == NULL);
}

// Lost inside a draw (not through a key): the next main-loop step shows it.
TEST(lost_in_a_draw_shows_at_the_next_step) {
    boot(true);
    trng_reads = fallback_reads = false;
    reseed_condemns = true;
    CHECK(!rngmaster_reseed());                 // as a backstop inside a draw would
    CHECK(rngmaster_lost());
    CHECK(!health_failing("trng"));
    CHECK_EQ(rngkeys_poll(), RNGMASTER_IDLE);
    CHECK(health_failing("trng"));
    CHECK(!strcmp(trng_text(), "master DRBG lost: no random numbers (see dmesg)"));
}

// --- rngkeys_poll() ------------------------------------------------------------------------------

TEST(poll_runs_trng_on_the_third_failure_in_a_row) {
    boot(true);
    trng_reads = false;
    advance_s(3600);
    CHECK_EQ(rngkeys_poll(), RNGMASTER_RESEED_FAILED);
    advance_s(300);
    CHECK_EQ(rngkeys_poll(), RNGMASTER_RESEED_FAILED);
    CHECK_EQ(trng_runs, 0);
    trng_check_passes = false;
    advance_s(300);
    CHECK_EQ(rngkeys_poll(), RNGMASTER_CHECK_TRNG);
    CHECK_EQ(trng_runs, 1);
    CHECK(health_gate(HEALTH_GATE_KEYS) != NULL);   // the check's FAIL shuts KEYS
}

// A transient failure set trng to FAIL through health_keys_ready(); a later hourly reseed that
// works runs trng again, which passes and opens KEYS (a board missing its host key gets sshd).
TEST(a_working_reseed_judges_an_injected_fail_again) {
    boot(true);
    trng_reads = false;
    CHECK(health_keys_ready(HEALTH_GATE_KEYS) != NULL);
    CHECK(health_gate(HEALTH_GATE_KEYS) != NULL);
    trng_reads = true;
    int runs = trng_runs;
    advance_s(3600);
    CHECK_EQ(rngkeys_poll(), RNGMASTER_RESEEDED);
    CHECK_EQ(trng_runs, runs + 1);
    CHECK(health_gate(HEALTH_GATE_KEYS) == NULL);
    CHECK(health_keys_ready(HEALTH_GATE_KEYS) == NULL);
}

// A TRNG the check fails on its statistics: hourly reseeds work but the master stays on the
// fallback, and each one runs trng again, which fails again: KEYS stays shut.
TEST(a_failing_check_stays_failing_after_reseeds) {
    boot(false);
    advance_s(3600);
    CHECK_EQ(rngkeys_poll(), RNGMASTER_RESEEDED);
    CHECK_EQ(trng_runs, 1);
    CHECK_EQ(rngmaster_source(), RNGMASTER_FALLBACK);
    CHECK(health_gate(HEALTH_GATE_KEYS) != NULL);
    trng_check_passes = true;                   // it recovers
    advance_s(3600);
    CHECK_EQ(rngkeys_poll(), RNGMASTER_RESEEDED);
    CHECK_EQ(rngmaster_source(), RNGMASTER_TRNG);
    CHECK(health_gate(HEALTH_GATE_KEYS) == NULL);
}

// A passing check: a working reseed runs nothing more.
TEST(a_working_reseed_with_a_passing_check_runs_nothing) {
    boot(true);
    advance_s(3600);
    CHECK_EQ(rngkeys_poll(), RNGMASTER_RESEEDED);
    CHECK_EQ(trng_runs, 0);
}

TEST_MAIN(
    RUN(keys_ready_reseeds_first);
    RUN(keys_ready_refuses_on_a_shut_gate_without_reseeding);
    RUN(keys_ready_after_one_failed_reseed);
    RUN(keys_ready_when_both_reseeds_fail);
    RUN(keys_ready_when_the_check_fails);
    RUN(keys_ready_while_a_job_runs);
    RUN(lost_shows_as_a_trng_fail_until_made_again);
    RUN(lost_in_a_draw_shows_at_the_next_step);
    RUN(poll_runs_trng_on_the_third_failure_in_a_row);
    RUN(a_working_reseed_judges_an_injected_fail_again);
    RUN(a_failing_check_stays_failing_after_reseeds);
    RUN(a_working_reseed_with_a_passing_check_runs_nothing);
)
