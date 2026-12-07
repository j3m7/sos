// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/psramtest.c: `psram test`'s pure half (docs/design/psram.md §8): the patterns, the
// check of core 1's writer, the statistics, the figures' arithmetic and the chase ring.

#include <stdlib.h>
#include <string.h>

#include "core/psramtest.h"
#include "test.h"

TEST(seeds_differ_at_every_index) {
    for (uint32_t i = 0; i < 4096; i++) {
        CHECK(psramtest_word(1, i) != psramtest_word(2, i));
        CHECK(psramtest_word(7, i) != psramtest_word(8, i));
        CHECK(psramtest_word(1, i) != 0 || psramtest_word(1, i + 1) != 0);
    }
    CHECK(psramtest_word(1, 0) != psramtest_word(1, 1));     // not a constant
}

TEST(fill_then_check_finds_the_first_bad_word) {
    uint32_t buf[256];
    psramtest_fill(buf, 256, 5);
    CHECK_EQ(psramtest_check(buf, 256, 5), 256u);
    CHECK_EQ(psramtest_check(buf, 256, 6), 0u);
    buf[100] ^= 1u << 7;                                  // one bit flipped
    CHECK_EQ(psramtest_check(buf, 256, 5), 100u);
}

TEST(writer_check_takes_any_stopping_point) {
    enum { N = 64 };
    uint32_t buf[N];
    memset(buf, 0, sizeof(buf));
    CHECK_EQ(psramtest_check_writer(buf, N, 0), (uint32_t)N);   // not started
    for (uint32_t i = 0; i < 10; i++)                           // pass 1, 10 words in
        buf[i] = psramtest_word(1, i);
    CHECK_EQ(psramtest_check_writer(buf, N, 0), (uint32_t)N);
    psramtest_fill(buf, N, 1);                                  // pass 1 done, not yet published
    CHECK_EQ(psramtest_check_writer(buf, N, 0), (uint32_t)N);
    CHECK_EQ(psramtest_check_writer(buf, N, 1), (uint32_t)N);   // ...and published
    for (uint32_t i = 0; i < 30; i++)                           // pass 2, 30 words in
        buf[i] = psramtest_word(2, i);
    CHECK_EQ(psramtest_check_writer(buf, N, 1), (uint32_t)N);
}

TEST(writer_check_finds_a_lost_or_stale_word) {
    enum { N = 64 };
    uint32_t buf[N];
    psramtest_fill(buf, N, 3);                                  // pass 3 done
    for (uint32_t i = 0; i < 20; i++)
        buf[i] = psramtest_word(4, i);                          // pass 4 under way
    buf[10] = psramtest_word(3, 10);                            // a write lost in the prefix
    CHECK_EQ(psramtest_check_writer(buf, N, 3), 11u);           // pass 4 after a pass 3 word
    psramtest_fill(buf, N, 3);
    buf[40] = 0xdeadbeefu;                                      // corrupted in the old part
    CHECK_EQ(psramtest_check_writer(buf, N, 3), 40u);
    psramtest_fill(buf, N, 2);                                  // a whole pass lost
    CHECK_EQ(psramtest_check_writer(buf, N, 3), 0u);
}

TEST(stats_keep_min_max_and_average) {
    psramtest_stat_t s = {0};
    CHECK_EQ(psramtest_stat_avg(&s), 0u);
    psramtest_stat_add(&s, 10);
    psramtest_stat_add(&s, 30);
    psramtest_stat_add(&s, 21);
    CHECK_EQ(s.n, 3u);
    CHECK_EQ(s.min, 10u);
    CHECK_EQ(s.max, 30u);
    CHECK_EQ(psramtest_stat_avg(&s), 20u);                      // 61 / 3, rounded
}

TEST(rates_and_times) {
    CHECK_EQ(psramtest_kbps(1024 * 1024, 1000000), 1024u);      // 1 MB in 1 s
    CHECK_EQ(psramtest_kbps(32768, 1000), 32000u);              // 32 KB in 1 ms
    CHECK_EQ(psramtest_kbps(100, 0), 0u);
    CHECK_EQ(psramtest_ns10(150, 1, 150000000), 10000u);        // 150 cycles at 150 MHz: 1 us
    CHECK_EQ(psramtest_ns10(3, 2, 150000000), 100u);            // 1.5 cycles: 10.0 ns
    CHECK_EQ(psramtest_ns10(10, 0, 150000000), 0u);
    CHECK_EQ(psramtest_ns10(10, 1, 0), 0u);
    CHECK_EQ(psramtest_kbps(UINT64_C(1) << 40, 1), UINT32_MAX); // clamped, not wrapped
    CHECK_EQ(psramtest_ns10(1000000, 1, 1), UINT32_MAX);
}

TEST(sequence_never_sticks_at_zero) {
    uint32_t st = 0;
    for (int i = 0; i < 1000; i++)
        CHECK(psramtest_next(&st) != 0);
}

// Follow the ring as core 1 does (node indices, masked when n is a power of two): every node once,
// then back to the start.
static void check_ring(uint32_t n, uint32_t stride, uint32_t seed) {
    uint32_t *ring = calloc((size_t)n * stride, sizeof(uint32_t));
    uint32_t *order = calloc(n, sizeof(uint32_t));
    unsigned char *seen = calloc(n, 1);
    CHECK(ring && order && seen);
    psramtest_chase_ring(ring, n, stride, order, seed);
    uint32_t at = 0;
    for (uint32_t k = 0; k < n; k++) {
        CHECK(at < n);
        CHECK(!seen[at]);
        seen[at] = 1;
        at = ring[at * stride];
    }
    CHECK_EQ(at, 0u);                                           // back to the start after n steps
    free(ring);
    free(order);
    free(seen);
}

TEST(chase_ring_is_one_cycle_through_every_node) {
    check_ring(1000, 4, 12345);
    check_ring(16384, 16, 0x5eed);                              // the tool's: 1 MB, 64-byte stride
}

TEST_MAIN(
    RUN(seeds_differ_at_every_index);
    RUN(fill_then_check_finds_the_first_bad_word);
    RUN(writer_check_takes_any_stopping_point);
    RUN(writer_check_finds_a_lost_or_stale_word);
    RUN(stats_keep_min_max_and_average);
    RUN(rates_and_times);
    RUN(sequence_never_sticks_at_zero);
    RUN(chase_ring_is_one_cycle_through_every_node);
)
