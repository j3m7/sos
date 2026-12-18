// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Host tests for src/core/psramcheck.c: the PSRAM pool's health checks, judged (psram.md §9).

#include "core/psramcheck.h"

#include "test.h"

static health_result_t r;

static int is(const char *text) {
    if (strcmp(r.text, text)) {
        printf("  text: \"%s\"\n", r.text);
        return 0;
    }
    return 1;
}

static psramcheck_boot_t boot_ok(void) {
    return (psramcheck_boot_t){.available = true, .pool = true, .size = 8 * 1024 * 1024,
                               .pool_size = 8 * 1024 * 1024 - 16, .got_block = true,
                               .pattern_ok = true, .tlsf_ok = true};
}

TEST(boot_pass) {
    psramcheck_boot_t b = boot_ok();
    psramcheck_judge_boot(&b, true, &r);
    CHECK_EQ(r.status, HEALTH_PASS);
    CHECK(is("8192 KB, pool 8191 KB; pattern and lists ok"));
}

TEST(boot_no_psram) {
    psramcheck_boot_t b = {0};
    psramcheck_judge_boot(&b, true, &r);
    CHECK_EQ(r.status, HEALTH_WARN);            // a Plus 2 W whose chip didn't answer
    CHECK(is("no PSRAM found: large blocks use the heap"));
    b.available = true;
    psramcheck_judge_boot(&b, true, &r);
    CHECK_EQ(r.status, HEALTH_WARN);
    CHECK(is("no PSRAM pool: large blocks use the heap"));
    psramcheck_judge_boot(&b, false, &r);
    CHECK_EQ(r.status, HEALTH_SKIP);
}

TEST(boot_pattern_wrong) {
    psramcheck_boot_t b = boot_ok();
    b.pattern_ok = false;
    b.to_chip = true;
    b.fault = (psramcheck_fault_t){0x11000040u, 0x12345678u, 0x12345679u};
    psramcheck_judge_boot(&b, true, &r);
    CHECK_EQ(r.status, HEALTH_FAIL);
    CHECK(is("0x11000040 read 12345679 for 12345678 (cache to chip)"));
    CHECK(strlen(r.text) < HEALTH_TEXT_MAX - 1);
    b.to_chip = false;
    psramcheck_judge_boot(&b, true, &r);
    CHECK(is("0x11000040 read 12345679 for 12345678 (chip to cache)"));
}

TEST(boot_lists_broken_and_full) {
    psramcheck_boot_t b = boot_ok();
    b.tlsf_ok = false;
    psramcheck_judge_boot(&b, true, &r);
    CHECK_EQ(r.status, HEALTH_FAIL);
    CHECK(is("the pool's lists are inconsistent (TLSF check)"));
    b = boot_ok();
    b.got_block = false;
    b.pattern_ok = false;                       // not run: not a fault
    psramcheck_judge_boot(&b, true, &r);
    CHECK_EQ(r.status, HEALTH_SKIP);            // `health run psram`: the pool full now
    CHECK(is("8192 KB, pool 8191 KB; full: pattern not run"));
    b.at_boot = true;
    psramcheck_judge_boot(&b, true, &r);
    CHECK_EQ(r.status, HEALTH_WARN);            // at boot, full is odd
    CHECK(is("8192 KB, pool 8191 KB; full: pattern not run"));
}

TEST(march) {
    psramcheck_march_t m = {.pool = true, .free_before = 8 * 1024 * 1024 - 16,
                            .tested = 8 * 1024 * 1024 - 512 * 1024, .chunks = 16, .ms = 21437,
                            .tlsf_ok = true};
    psramcheck_judge_march(&m, &r);
    CHECK_EQ(r.status, HEALTH_PASS);
    CHECK(is("7680 KB of 8191 KB free in 21.4 s: no faults"));
    m.faulted = true;
    m.fault = (psramcheck_fault_t){0x11234560u, 0x55555555u, 0x55555554u};
    psramcheck_judge_march(&m, &r);
    CHECK_EQ(r.status, HEALTH_FAIL);
    CHECK(is("0x11234560 read 55555554 for 55555555"));
    m.faulted = false;
    m.tlsf_ok = false;
    psramcheck_judge_march(&m, &r);
    CHECK_EQ(r.status, HEALTH_FAIL);
    m = (psramcheck_march_t){.pool = true, .free_before = 1000, .tlsf_ok = true};
    psramcheck_judge_march(&m, &r);
    CHECK_EQ(r.status, HEALTH_SKIP);
    CHECK(is("pool free 0 KB: nothing to take"));
    // Every free byte kept for a running `lua -p -m` script's limit (#1137): said as such.
    m = (psramcheck_march_t){.pool = true, .free_before = 2048u * 1024u, .kept = 8192u * 1024u,
                             .tlsf_ok = true};
    psramcheck_judge_march(&m, &r);
    CHECK_EQ(r.status, HEALTH_SKIP);
    CHECK(is("2048 KB free, all kept for a Lua script's limit (8192 KB)"));
    m = (psramcheck_march_t){0};
    psramcheck_judge_march(&m, &r);
    CHECK_EQ(r.status, HEALTH_SKIP);
    CHECK(is("no PSRAM pool"));
}

// Each word and pass differs: a line written twice, to the wrong place or not at all shows.
TEST(pattern_words_differ) {
    for (size_t i = 0; i < PSRAMCHECK_LINES * 2; i++) {
        CHECK(psramcheck_word(0, i) != psramcheck_word(1, i));
        for (size_t j = 0; j < i; j++) {
            CHECK(psramcheck_word(0, i) != psramcheck_word(0, j));
            CHECK(psramcheck_word(1, i) != psramcheck_word(1, j));
        }
    }
}

TEST_MAIN(
    RUN(boot_pass);
    RUN(boot_no_psram);
    RUN(boot_pattern_wrong);
    RUN(boot_lists_broken_and_full);
    RUN(march);
    RUN(pattern_words_differ);
)
